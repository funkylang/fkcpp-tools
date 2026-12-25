// text_viewer — a simple TEDI-shaped text viewer for the fkcpp-tools
// project: Terminal + WindowManager from fkcpp, app-owned io, NO editing.
//
// The shape follows TEDI (new_tedi/main.fky) minus every editing feature:
// terminal init with mouse reporting on CLICKS (TEDI's MOUSE_REPORTING =
// CLICKS — the title-bar buttons and click routing need it), key wiring
// through the library-exported create_key_events handler, one window per
// file argument titled with its path, cursor-less windows so the WM's
// navigation keys SCROLL the band, a File>Reread / File>Quit / View>Line
// numbers / Help>About menu bar, load errors as message-line reports (TEDI's
// show_error_message shape), and the content painted into each window's
// band from the current colour scheme every pass. Ctrl-Q requests exit; the
// loop is never left.
//
// Layout: declarations first, main in the middle, all function definitions
// after it — read main for the whole story, drop down for the details.
//
// Usage: text_viewer FILE...

#include <fkcpp/downcast.hpp>
#include <fkcpp/file_operations.hpp>
#include <fkcpp/io_object.hpp>
#include <fkcpp/key_scan.hpp>
#include <fkcpp/terminal.hpp>
#include <fkcpp/wm/window_manager.hpp>

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

// The canonical template's namespace style (examples/minimal_editor.cpp):
// one using-directive, then io::/term::/wm:: resolve directly.
using namespace fkcpp;

namespace {

// TEDI's line-number grey verbatim (basic/io/colours.fky: GREY 0x808080) —
// fkcpp's palette carries light/dark greys but not this mid one, so the
// viewer owns the gutter colour app-side. TEDI hard-codes it across all
// colour sets (no scheme adaptation), and so do we.
constexpr uint32_t LINE_NUMBER_GREY = 0x808080;

// One viewed file: the path as given, its lines, the toggle state (TEDI's
// per-page info flag — each file remembers its own choice), and the WM
// window showing it (the WM owns windows — the pointer is an observation,
// not ownership).
struct viewed_file {
  std::string path;
  std::vector<std::string> lines;
  bool show_line_numbers = false;
  fkcpp::wm::Window *window = nullptr;
};

// ---------------------------------------------------------------------------
// Declarations — every function main (and the definitions below) use.
// ---------------------------------------------------------------------------

int line_number_gutter_width(const viewed_file &file);

std::string pad_left(int number, int width);

std::vector<std::string> split_into_lines(const std::string &text);

void paint_all_bands(fkcpp::term::Terminal &terminal,
                     const fkcpp::wm::WindowManager &wm,
                     const std::vector<viewed_file> &files);

// Terminal bring-up: mouse reporting mode, initialize (the protocol's
// failure shape — on error this posts the exit request and pumps until
// attempt_exit terminates; it NEVER returns), cursor hidden, keys wired.
void bring_up_terminal(fkcpp::io::IoObject &io,
                       fkcpp::term::Terminal &terminal);

// One window per file argument: load (failures report through the message
// line and leave an empty window), create, wire the close notification,
// set the owner-data extents. `files` is filled in place — the on_close
// captures reference its elements, so it must never reallocate after.
void load_viewed_files(fkcpp::io::IoObject &io, fkcpp::wm::WindowManager &wm,
                       std::vector<viewed_file> &files, int argument_count,
                       char **arguments);

// TEDI's toggle_line_numbers: flips the FOCUSED file's per-file flag.
void toggle_line_numbers(fkcpp::wm::WindowManager &wm,
                         std::vector<viewed_file> &files);

// TEDI's $reload: re-reads the FOCUSED file from disk, refreshes the
// extents, clamps the scroll; a failed re-read keeps the old content.
void reload_focused_file(fkcpp::io::IoObject &io, fkcpp::wm::WindowManager &wm,
                         std::vector<viewed_file> &files);

// The menu bar in TEDI's order — File, View, Help.
void add_viewer_menus(fkcpp::io::IoObject &io, fkcpp::wm::WindowManager &wm,
                      std::vector<viewed_file> &files);

// Paint + emit one pass: the app's band paints, then the WM's update (the
// paint pass AND the diff emitter) writes its escape diff through io.
void update_screen(fkcpp::io::IoObject &io, fkcpp::term::Terminal &terminal,
                   fkcpp::wm::WindowManager &wm,
                   const std::vector<viewed_file> &files);

// The event loop: get_events → WM routing → app keys (ctrl-q, F6, ctrl-r)
// → repaint. Never left; errors request termination and keep pumping.
void run_event_loop(fkcpp::io::IoObject &io, fkcpp::term::Terminal &terminal,
                    fkcpp::wm::WindowManager &wm,
                    std::vector<viewed_file> &files);

}  // namespace

int main(int argument_count, char **arguments) {
  if (argument_count < 2) {
    std::cerr << "usage: text_viewer FILE...\n";
    return EXIT_FAILURE;
  }

  fkcpp::io::IoObject io;
  // Log levels are application-specific (settled 2026-12-25): the viewer
  // owns their meanings — today 1 = load/reload failure reports (the only
  // messages), and logging is silent until a level is enabled, so the
  // opt-in comes first (before bring-up: an initialize failure must still
  // announce).
  io.enable_logging(1);

  fkcpp::term::Terminal terminal;
  bring_up_terminal(io, terminal);

  fkcpp::wm::WindowManager wm(terminal);

  std::vector<viewed_file> files;
  load_viewed_files(io, wm, files, argument_count, arguments);
  add_viewer_menus(io, wm, files);

  update_screen(io, terminal, wm, files);
  run_event_loop(io, terminal, wm, files);
}

namespace {

// ---------------------------------------------------------------------------
// Definitions — after their use in main, per the house layout.
// ---------------------------------------------------------------------------

// TEDI's gutter geometry (get_decoration_width + add_line_number): the
// line count's digit width for the right-aligned number, plus one space
// separator. Zero when the toggle is off — the text owns the full band.
int line_number_gutter_width(const viewed_file &file) {
  if (!file.show_line_numbers) {
    return 0;
  }
  return static_cast<int>(std::to_string(file.lines.size()).size()) + 1;
}

// The number right-aligned in `width` columns — Funky's
// pad_left(line_no decoration_width-1) from add_line_number.
std::string pad_left(int number, int width) {
  const std::string digits = std::to_string(number);
  const int padding = std::max(0, width - static_cast<int>(digits.size()));
  return std::string(static_cast<std::size_t>(padding), ' ') + digits;
}

// Split loaded text into display lines: LF-separated, a trailing CR per
// line stripped (CRLF files render clean), an empty file yields NO lines
// (the band then clears to blank — TEDI shows an empty page the same way).
std::vector<std::string> split_into_lines(const std::string &text) {
  if (text.empty()) {
    return {};  // no content, no lines — not one phantom empty row
  }
  std::vector<std::string> lines;
  std::size_t line_start = 0;
  while (line_start <= text.size()) {
    const std::size_t line_feed = text.find('\n', line_start);
    std::size_t line_end =
        line_feed == std::string::npos ? text.size() : line_feed;
    std::string line = text.substr(line_start, line_end - line_start);
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    lines.push_back(line);
    if (line_feed == std::string::npos) {
      break;
    }
    line_start = line_feed + 1;
  }
  if (!lines.empty() && lines.back().empty() && text.back() == '\n') {
    lines.pop_back();  // the final LF ends the last line, it adds no blank
  }
  return lines;
}

// Paint every viewed file's visible band from the current scheme: clear
// the band (rows below the title bar), then draw the lines starting at the
// window's first_visible_row — the WM's move operations keep that scroll
// state current, and re-clearing every pass is what leaves no residue when
// the view scrolls or the terminal resizes. The Canvas diff turns identical
// repaints into silence. Lines clip to the band's width; horizontal scroll
// (first_visible_column) applies the same way vertical does.
//
// The geometry is the RESERVED viewport (window.viewport_width/height):
// what the scrollbars leave for content (Funky's content_width_of /
// content_height_of). Painting the full band instead would waste draws
// under the bars and, once the horizontal bar shows, paint one row too
// many — the WM's move bounds already stop at the reserved viewport, so
// the painter must agree with it.
void paint_all_bands(fkcpp::term::Terminal &terminal,
                     const fkcpp::wm::WindowManager &wm,
                     const std::vector<viewed_file> &files) {
  const fkcpp::wm::colour_scheme &scheme = wm.current_colour_scheme();
  terminal.set_bg_color(scheme.background_colour);
  terminal.set_fg_color(scheme.text_colour);
  terminal.clear_text_attributes();
  for (const viewed_file &file : files) {
    if (file.window == nullptr) {
      continue;  // closed by its button: the observation was nulled
    }
    const fkcpp::wm::Window &window = *file.window;
    const int band_rows = window.viewport_height();
    if (band_rows <= 0) {
      continue;  // minimized: the band collapsed to its title line
    }
    terminal.clear_region(window.x, window.y + 1, window.viewport_width(),
                          band_rows);
    // The horizontal scroll offset is constant across the band's rows;
    // clamped PER LINE below — a short line ends before the offset of a
    // long one, and substr past its size throws (the review caught the
    // crash: scrolling right on mixed-length files killed the app).
    const std::size_t column_offset =
        static_cast<std::size_t>(window.first_visible_column - 1);
    const int gutter = line_number_gutter_width(file);
    for (int row_in_band = 0; row_in_band < band_rows; ++row_in_band) {
      const int logical_row = window.first_visible_row + row_in_band;
      if (logical_row > static_cast<int>(file.lines.size())) {
        break;  // past the end: the clear already blanked the rest
      }
      const std::string &line =
          file.lines[static_cast<std::size_t>(logical_row - 1)];
      if (gutter > 0) {
        // TEDI's add_line_number: GREY number right-aligned in the digit
        // columns, then the space separator; the text colour returns for
        // the line itself.
        terminal.set_fg_color(LINE_NUMBER_GREY);
        terminal.draw_text(window.x, window.y + 1 + row_in_band,
                           pad_left(logical_row, gutter - 1) + " ");
        terminal.set_fg_color(scheme.text_colour);
      }
      terminal.draw_text(window.x + gutter, window.y + 1 + row_in_band,
                         line.substr(std::min(column_offset, line.size()),
                                     static_cast<std::size_t>(
                                         window.viewport_width() - gutter)));
    }
  }
}

void bring_up_terminal(fkcpp::io::IoObject &io,
                       fkcpp::term::Terminal &terminal) {
  // Mouse reporting on CLICKS before initialize (TEDI parity): the title-
  // bar buttons paint only when reporting is enabled (do_show_mouse_ui),
  // and the click routing needs reported events to act on.
  terminal.mouse_reporting = fkcpp::term::mouse_reporting_mode::CLICKS;
  try {
    terminal.initialize(io);
  } catch (const std::exception &error) {
    // The protocol's failure shape: post the request WITH the error —
    // attempt_exit announces "ERROR: <what> - exiting" at fire time
    // (the error rides the protocol's own channel), finalizes whatever
    // initialize registered, and terminates from inside get_events.
    // Nothing returns from here — the loop is never left from app code.
    io.exit(EXIT_FAILURE, std::string("text_viewer: ") + error.what());
    for (;;) {
      auto events = io.get_events();  // attempt_exit fires on the first pass
      (void)events;
    }
  }
  // A full-screen viewer owns the surface — the hardware cursor blinks at
  // (0,0) otherwise (TEDI switches it off every pass; fkcpp's desired-state
  // model needs the request once, update() emits the change).
  terminal.hide_cursor();

  // Key wiring: one visible registration of the library-exported complete
  // handler (the canonical template's shape).
  io.start_reading(terminal.input_fd);
  io.register_handler(terminal.input_fd, io::read_event_type,
                      &term::create_key_events);
}

void load_viewed_files(fkcpp::io::IoObject &io, fkcpp::wm::WindowManager &wm,
                       std::vector<viewed_file> &files, int argument_count,
                       char **arguments) {
  // Reserve first: the on_close captures below reference the vector's
  // elements, and a reallocation would dangle them.
  files.reserve(static_cast<std::size_t>(argument_count - 1));
  for (int i = 1; i < argument_count; ++i) {
    files.push_back(viewed_file{});
    viewed_file &file = files.back();  // stable: the capacity is reserved
    file.path = arguments[i];
    try {
      const std::string loaded = fkcpp::posix::load_file(file.path);
      file.lines = split_into_lines(loaded);
    } catch (const std::exception &error) {
      wm.show_message(0, 5, "could not load " + file.path);
      io.log("text_viewer: " + file.path + ": " + error.what());
    }
    file.window = &wm.create_window(file.path);
    // The WM owns the windows: a CLOSE-button press destroys one under the
    // app's feet, so the notification nulls the observation instead of
    // leaving a dangling pointer for the paint pass.
    file.window->on_close = [&file] { file.window = nullptr; };
    int longest_line = 0;
    for (const std::string &line : file.lines) {
      longest_line = std::max(longest_line, static_cast<int>(line.size()));
    }
    // The extents are owner data (the WM never assigns them): they let the
    // move operations scroll the band — vertical via first_visible_row,
    // horizontal via first_visible_column (the painter honours both).
    // Byte-measured like fkcpp's other v1 text geometry: non-ASCII lines
    // over-measure slightly, the known limit.
    file.window->content_height = static_cast<int>(file.lines.size());
    file.window->content_width = longest_line;
  }
}

void toggle_line_numbers(fkcpp::wm::WindowManager &wm,
                         std::vector<viewed_file> &files) {
  // TEDI's toggle flips the CURRENT page's per-file flag; the viewer's
  // command context is the focused window. No focus, nothing happens
  // (TEDI: no page, no toggle). Both the View menu item and F6 arrive
  // here. (TEDI refuses the toggle in plain-text mode; the viewer has no
  // such mode.)
  fkcpp::wm::Window *focused = wm.focused_window();
  if (focused == nullptr) {
    return;
  }
  for (viewed_file &file : files) {
    if (file.window == focused) {
      file.show_line_numbers = !file.show_line_numbers;
      return;
    }
  }
}

void reload_focused_file(fkcpp::io::IoObject &io, fkcpp::wm::WindowManager &wm,
                         std::vector<viewed_file> &files) {
  // TEDI's $reload (new_tedi/editor.fky:3102, "reloads the current
  // document") re-runs the focused page's filename through the load path.
  // This viewer loads synchronously, so the same shape is: re-read the
  // focused file, swap in the new lines, and refresh the owner-data extents.
  // The scroll stays where it is, clamped into the new valid range — an
  // adaptation: TEDI re-enters its async job path; flagged. A failed
  // re-read keeps the old content and reports through the message line +
  // log, the startup load-failure shape. File menu item AND ctrl-r arrive
  // here; no focus, nothing happens (TEDI: no page, no reload).
  fkcpp::wm::Window *focused = wm.focused_window();
  if (focused == nullptr) {
    return;
  }
  for (viewed_file &file : files) {
    if (file.window != focused) {
      continue;
    }
    try {
      const std::string loaded = fkcpp::posix::load_file(file.path);
      file.lines = split_into_lines(loaded);
      int longest_line = 0;
      for (const std::string &line : file.lines) {
        longest_line = std::max(longest_line, static_cast<int>(line.size()));
      }
      file.window->content_height = static_cast<int>(file.lines.size());
      file.window->content_width = longest_line;
      // Clamp the scroll into the range the new content supports: a
      // reloaded file that shrank would otherwise leave the band past its
      // end (blank until the user scrolls back). The bounds are the
      // RESERVED viewport — the same numbers the WM's clamps and move
      // bounds enforce, so the reload never parks the offset somewhere
      // the next pass pulls back.
      const int band_rows = file.window->viewport_height();
      const int max_first_row =
          std::max(1, static_cast<int>(file.lines.size()) - band_rows + 1);
      if (file.window->first_visible_row > max_first_row) {
        file.window->first_visible_row = max_first_row;
      }
      const int max_first_column =
          std::max(1, longest_line - file.window->viewport_width() + 1);
      if (file.window->first_visible_column > max_first_column) {
        file.window->first_visible_column = max_first_column;
      }
    } catch (const std::exception &error) {
      wm.show_message(0, 5, "could not re-read " + file.path);
      io.log("text_viewer: " + file.path + ": " + error.what());
    }
    return;
  }
}

void add_viewer_menus(fkcpp::io::IoObject &io, fkcpp::wm::WindowManager &wm,
                      std::vector<viewed_file> &files) {
  // The menu bar in TEDI's order — File, View, Help — minus the editing
  // entries: Reread reloads the focused document; Quit requests exit from
  // anywhere in the loop; View carries the line-numbers toggle (TEDI's
  // "Line numbers (F6)" label convention); About shows TEDI's okay_dialog
  // shape. Callbacks fire through the WM's menu routing — keyboard
  // shortcuts AND mouse clicks both arrive here.
  wm.add_menu(
      "File",
      {{"Reread (ctrl-r)",
        [&io, &wm, &files] { reload_focused_file(io, wm, files); }},
       {"Quit application (ctrl-q)", [&io] { io.exit(EXIT_SUCCESS); }}});
  wm.add_menu("View", {{"Line numbers (F6)",
                        [&wm, &files] { toggle_line_numbers(wm, files); }}});
  wm.add_menu("Help", {{"About", [&wm] {
                          wm.open_dialog(fkcpp::wm::Dialog{
                              "About",
                              {"text_viewer 0.1", "a simple text viewer",
                               "the fkcpp-tools project",
                               std::vector<fkcpp::wm::dialog_push_button>{
                                   {"Ok", '\0', nullptr}}}});
                        }}});
}

void update_screen(fkcpp::io::IoObject &io, fkcpp::term::Terminal &terminal,
                   fkcpp::wm::WindowManager &wm,
                   const std::vector<viewed_file> &files) {
  // Paint the bands from the current state, then let the WM's update —
  // the paint pass AND the diff emitter: it paints title bars, menu bar,
  // buttons, messages and dialogs into the Canvas over the app's band
  // paints, then returns the Terminal's escape diff of everything. One
  // call, one write; an empty diff means nothing changed (TEDI's
  // update_terminal shape).
  paint_all_bands(terminal, wm, files);
  std::string output = wm.update();
  if (!output.empty()) {
    io.write(output);
  }
}

void run_event_loop(fkcpp::io::IoObject &io, fkcpp::term::Terminal &terminal,
                    fkcpp::wm::WindowManager &wm,
                    std::vector<viewed_file> &files) {
  for (;;) {
    try {
      auto events = io.get_events();  // may terminate the process from inside
      io.handle_events(events);       // runs the read->key transform in place

      for (auto &event : events) {
        if (wm.handle_event(*event)) {
          continue;  // WM business: dialog grab, menus, buttons, navigation
        }
        if (event->type != io::key_event_type) {
          continue;
        }
        const term::KeyEvent *key_event = downcast<term::KeyEvent>(event);
        if (key_event->code == term::KC::CTRL_Q) {
          io.exit(EXIT_SUCCESS);  // request only: the loop keeps pumping
        } else if (key_event->code == term::KC::F6) {
          toggle_line_numbers(wm, files);  // TEDI's F6 binding
        } else if (key_event->code == term::KC::CTRL_R) {
          reload_focused_file(io, wm, files);  // TEDI's reload
        }
      }

      update_screen(io, terminal, wm, files);
    } catch (const std::exception &e) {
      // Funky exit_on_error pattern: the loop is NOT left — request orderly
      // termination with the error text and keep pumping.
      io.exit(EXIT_FAILURE, e.what());
    }
  }
}

}  // namespace