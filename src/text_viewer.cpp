// text_viewer — a simple TEDI-shaped text viewer for the fkcpp-tools
// project: Terminal + WindowManager from fkcpp, app-owned io, NO editing.
//
// The shape follows TEDI (new_tedi/main.fky) minus every editing feature:
// terminal init with mouse reporting on CLICKS (TEDI's MOUSE_REPORTING =
// CLICKS — the title-bar buttons and click routing need it), key wiring
// through the library-exported create_key_events handler, one window per
// file argument titled with its path, cursor-less windows so the WM's
// navigation keys SCROLL the band, a File>Quit / Help>About menu bar, load
// errors as message-line reports (TEDI's show_error_message shape), and
// the content painted into each window's band from the current colour
// scheme every pass. Ctrl-Q requests exit; the loop is never left (§13).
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
    const int band_rows = window.height - 1;  // the title bar is row zero
    if (band_rows <= 0) {
      continue;  // minimized: the band collapsed to its title line
    }
    terminal.clear_region(window.x, window.y + 1, window.width, band_rows);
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
      terminal.draw_text(
          window.x + gutter, window.y + 1 + row_in_band,
          line.substr(std::min(column_offset, line.size()),
                      static_cast<std::size_t>(window.width - gutter)));
    }
  }
}

}  // namespace

int main(int argument_count, char **arguments) {
  if (argument_count < 2) {
    std::cerr << "usage: text_viewer FILE...\n";
    return EXIT_FAILURE;
  }

  fkcpp::io::IoObject io;

  // Mouse reporting on CLICKS before initialize (TEDI parity): the title-
  // bar buttons paint only when reporting is enabled (do_show_mouse_ui),
  // and the click routing needs reported events to act on.
  fkcpp::term::Terminal terminal;
  terminal.mouse_reporting = fkcpp::term::mouse_reporting_mode::CLICKS;
  try {
    terminal.initialize(io);
  } catch (const std::exception &error) {
    // §13 shape: post the request WITH the error — attempt_exit announces
    // "ERROR: <what> - exiting" at FIRE time through the protocol's own
    // channel (no separate log line), finalizes whatever initialize
    // registered, and terminates from inside get_events. Nothing returns
    // from main here; this is the same loop shape as everywhere else —
    // the application never leaves it on its own.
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

  fkcpp::wm::WindowManager wm(terminal);

  // One window per file argument; load failures report through the message
  // line and leave an empty window (TEDI's show_error_message + empty-page
  // shape). Cursor-less windows: navigation SCROLLS the band.
  std::vector<viewed_file> files;
  // Reserve first: the on_close lambdas below capture references to the
  // vector's elements, and a reallocation would dangle them.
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
    file.window->content_height = static_cast<int>(file.lines.size());
    // The extent lets the WM's move operations scroll the band — vertical
    // via first_visible_row, horizontal via first_visible_column (the
    // painter honours both). Byte-measured like fkcpp's other v1 text
    // geometry: non-ASCII lines over-measure slightly, the known limit.
    file.window->content_width = longest_line;
  }

  // TEDI's toggle_line_numbers flips the CURRENT page's per-file flag; the
  // viewer's command context is the focused window — mapped back to its
  // file. No focus, nothing happens (TEDI: no page, no toggle). Both the
  // View menu item and F6 arrive here. (TEDI refuses the toggle in plain-
  // text mode; the viewer has no such mode.)
  auto toggle_line_numbers = [&wm, &files] {
    fkcpp::wm::Window *focused_window = wm.focused_window();
    if (focused_window == nullptr) {
      return;
    }
    for (viewed_file &file : files) {
      if (file.window == focused_window) {
        file.show_line_numbers = !file.show_line_numbers;
        return;
      }
    }
  };

  // TEDI's $reload (new_tedi/editor.fky:3102, "reloads the current
  // document") re-runs the focused page's filename through the load path.
  // This viewer loads synchronously, so the same shape is: re-read the
  // focused file, swap in the new lines, and refresh the owner-data extents
  // (content_height/width — the WM never assigns those). The scroll stays
  // where it is, clamped into the new valid range — an adaptation: TEDI
  // re-enters its async job path; flagged. A failed re-read keeps the old
  // content and reports through the message line + log, the startup
  // load-failure shape. File menu item AND ctrl-r arrive here; no focus,
  // nothing happens (TEDI: no page, no reload).
  auto reload_focused_file = [&io, &wm, &files] {
    fkcpp::wm::Window *focused_window = wm.focused_window();
    if (focused_window == nullptr) {
      return;
    }
    for (viewed_file &file : files) {
      if (file.window != focused_window) {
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
        // end (blank until the user scrolls back).
        const int band_rows = file.window->height - 1;
        const int max_first_row =
            std::max(1, static_cast<int>(file.lines.size()) - band_rows + 1);
        if (file.window->first_visible_row > max_first_row) {
          file.window->first_visible_row = max_first_row;
        }
        const int max_first_column =
            std::max(1, longest_line - file.window->width + 1);
        if (file.window->first_visible_column > max_first_column) {
          file.window->first_visible_column = max_first_column;
        }
      } catch (const std::exception &error) {
        wm.show_message(0, 5, "could not re-read " + file.path);
        io.log("text_viewer: " + file.path + ": " + error.what());
      }
      return;
    }
  };

  // The menu bar in TEDI's order — File, View, Help — minus the editing
  // entries: Quit requests exit from anywhere in the loop; View carries
  // the line-numbers toggle (TEDI's "Line numbers (F6)" label convention);
  // About shows TEDI's okay_dialog shape. Callbacks fire through the WM's
  // menu routing — keyboard shortcuts AND mouse clicks both arrive here.
  wm.add_menu("File", {{"Reread (ctrl-r)", reload_focused_file},
                       {"Quit application (ctrl-q)",
                        [&io] { io.exit(EXIT_SUCCESS); }}});
  wm.add_menu("View", {{"Line numbers (F6)", toggle_line_numbers}});
  wm.add_menu("Help", {{"About", [&wm] {
                          wm.open_dialog(fkcpp::wm::Dialog{
                              "About",
                              {"text_viewer 0.1", "a simple text viewer",
                               "the fkcpp-tools project",
                               std::vector<fkcpp::wm::dialog_push_button>{
                                   {"Ok", '\0', nullptr}}}});
                        }}});

  auto flush = [&]() {
    // The WM's update IS the paint pass AND the diff emitter (§12 ruling
    // 2): it paints title bars, menu bar, buttons, messages and dialogs
    // into the Canvas over the app's band paints, then returns the
    // Terminal's escape diff of everything. One call, one write.
    std::string output = wm.update();
    if (!output.empty()) {
      io.write(output);
    }
  };

  // The first pass: paint the bands, then let the WM lay out and emit.
  paint_all_bands(terminal, wm, files);
  flush();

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
          toggle_line_numbers();  // TEDI's F6 binding for the View toggle
        } else if (key_event->code == term::KC::CTRL_R) {
          reload_focused_file();  // TEDI's reload of the current document
        }
      }

      // Repaint every band from the (possibly scrolled/resized) state, then
      // emit whatever changed (TEDI's update_terminal shape).
      paint_all_bands(terminal, wm, files);
      flush();
    } catch (const std::exception &e) {
      // Funky exit_on_error pattern: the loop is NOT left — request orderly
      // termination with the error text and keep pumping.
      io.exit(EXIT_FAILURE, e.what());
    }
  }
}
