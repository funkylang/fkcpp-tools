// dview — the review application on the fkcpp libraries.
//
// The review unit is a CHANGE SET (Michael's ruling 2026-12-25): the
// commit list carries HEAD's ancestry plus — when the tree has changes
// since the last commit — a virtual "worktree" entry at its top; the
// file list shows the selected target's files and the main pane reviews
// one of them with changed lines marked. At startup the worktree entry
// is selected when the tree is dirty, else HEAD (Michael's default rule).
// The tool is read-only — reviewed files are never touched, editing stays
// out of its scope entirely.
//
// Usage: dview [PATH]   (PATH = repository root; default is the cwd)

#include <fkcpp/downcast.hpp>
#include <fkcpp/file_operations.hpp>
#include <fkcpp/io_object.hpp>
#include <fkcpp/key_scan.hpp>
#include <fkcpp/lsp/client.hpp>
#include <fkcpp/terminal.hpp>
#include <fkcpp/unicode.hpp>         // decode_next / char_width (the find's cell spans)
#include <fkcpp/wm/text_editor.hpp>  // the shared editor widget — the find field
#include <fkcpp/wm/window_manager.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

// The canonical template's namespace style (examples/minimal_editor.cpp):
// one using-directive, then io::/term::/wm:: resolve directly.
using namespace fkcpp;

namespace {

// TEDI's line-number grey verbatim (basic/io/colours.fky: GREY 0x808080) —
// fkcpp's palette carries light/dark greys but not this mid one, so the
// tool owns the gutter colour app-side. TEDI hard-codes it across all
// colour sets (no scheme adaptation), and so do we.
constexpr uint32_t LINE_NUMBER_GREY = 0x808080;

// The change-overview bar (tkdiff-style): a thin strip at the right edge
// of the main pane where changed regions show as coloured blocks — one
// block per change location across the WHOLE file, so density and position
// of changes are visible at a glance even when scrolled away. Context
// stays invisible (the track is the changes, not the file). Two columns:
// a block reads as a mark rather than a tick. The blocks are GLYPHS in
// the diff tints (foreground colour — like the WM slider's glyph rows),
// drawn from the half-block family settled 2026-12-26: full blocks for
// solid regions, upper/lower halves where a region enters or leaves a
// cell, so change boundaries taper instead of stepping.
constexpr int OVERVIEW_BAR_WIDTH = 2;
constexpr char32_t BAR_FULL_BLOCK = U'\u2588';  // █
constexpr char32_t BAR_UPPER_HALF = U'\u2580';  // ▀
constexpr char32_t BAR_LOWER_HALF = U'\u2584';  // ▄

// The main pane's minimum text width (settled 2026-12-31 — Michael: at
// terminal width >= 116 an 80-character line must display without a
// horizontal scrollbar). The main pane's chrome beyond the text: the
// vertical scrollbar reserves 2 columns, the change-overview bar covers
// OVERVIEW_BAR_WIDTH more, and the line-number gutter takes
// digits(lines)+1 — reserved here at MAX_LINE_NUMBER_GUTTER so the
// guarantee holds for any file up to six-digit line counts.
constexpr int MAIN_PANE_MIN_TEXT_WIDTH = 80;
constexpr int MAX_LINE_NUMBER_GUTTER = 7;
constexpr int VSCROLLBAR_RESERVED_WIDTH = 2;

// The file-list pane's width: computed from the terminal width.
// A small fraction (1/4) keeps it a navigation aid while giving the main
// pane the space. Clamped to [15, 30] so it stays usable on narrow screens
// and doesn't dominate wide ones. On terminals too narrow for the full
// fraction AND the main pane's minimum text width, the fraction yields:
// the list shrinks (floor 15) so an 80-column line still fits without a
// horizontal scrollbar — the ruling that settles narrow-screen priority.
int compute_list_pane_width(int terminal_width) {
  int quarter = terminal_width / 4;
  int main_pane_need = MAIN_PANE_MIN_TEXT_WIDTH + VSCROLLBAR_RESERVED_WIDTH +
                       OVERVIEW_BAR_WIDTH + MAX_LINE_NUMBER_GUTTER +
                       1;  // the WM's pane gutter between the columns
  int cap = terminal_width - main_pane_need;
  if (cap >= 15) {
    // The guarantee is reachable with a usable list: the fraction yields
    // to the cap, still inside the settled [15, 30] band.
    return std::clamp(std::min(quarter, cap), 15, 30);
  }
  // Too narrow for the guarantee at any usable list width: the ruling's
  // territory ends — keep the settled [15, 30] distribution unchanged.
  return std::clamp(quarter, 15, 30);
}

// The selection's 0-based index into the review set, derived from the list
// window's cursor (1-based logical content coordinates, Funky parity). The
// single read path every consumer uses — the main pane never trusts a
// stale copy of it. Declared after review_set (below); defined near the
// paint functions.
struct review_set;
int selected_file_index(const wm::Window &list_window);

// Color theme for semantic tokens. Maps LEGEND NAMES (the server's type
// vocabulary — indices are server-specific) to terminal colors; names not
// listed here stay the scheme's text colour.
struct semantic_color_theme {
  uint32_t keyword = 0x0000FF;   // blue
  uint32_t string = 0x00AA00;    // green
  uint32_t comment = 0x808080;   // grey
  uint32_t number = 0xFF8000;    // orange
  uint32_t type = 0x800080;      // purple
  uint32_t function = 0x008080;  // teal
};

// App-side lexical highlighting: keywords BOLD, comments ITALIC (settled
// 2026-12-26 — Michael: "use bold and italics ... keywords are not
// highlighted"). WHY an app-side pass at all: clangd's semantic tokens
// carry no keyword or standalone-comment tokens (verified against its
// legend AND a live token dump of a file containing `int`, `for`, `if`,
// `return` and a `//` comment — none emitted), so the server channel
// cannot colour them; a small lexical scan is the minimum necessary.
// The pass is lexical only (word lists + comment openers) — no syntax
// trees, honouring the no-parsing rule. LSP tokens WIN what they cover:
// a lexical span overlapping any semantic token is suppressed at draw.
struct lexical_span {
  int start;        // 0-based column in the line
  int length;       // characters
  bool is_comment;  // false = keyword
};

// Keyword lists per language (v1: C++ and Python — the family's working
// languages; markdown/html get no lexical pass). Plain sorted-free
// vectors; matching is word-boundary exact.
const std::vector<std::string> &lexical_keywords(const std::string &language);

// Scan ONE file line for keyword/comment spans, carrying the block-comment
// state across lines (/* ... */ in C++). `in_block_comment` is updated in
// place; spans come back in column order. Removed ('-') display rows are
// never scanned (before-content stays plain — the red tint carries it).
void scan_lexical_line(const std::string &language, const std::string &line,
                       bool &in_block_comment,
                       std::vector<lexical_span> &spans_out);

// True when [start, start+length) overlaps any semantic token of `token_line`.
bool lexical_overlaps_token(const lsp::SemanticToken *tokens,
                            std::size_t token_count, int token_line, int start,
                            int length);

// Diff line colors: removed lines get a red background, added/changed
// lines green. Pale tints for the light scheme (black text stays readable),
// muted darks for dark/blue (light text stays readable) — the WM scheme
// carries only text/background, so the diff palette is app-owned.
struct diff_colors {
  uint32_t removed_bg;
  uint32_t added_bg;
};

diff_colors diff_colors_for(const wm::colour_scheme &scheme) {
  if (scheme.name == "light") {
    return {0xFFC0C0, 0xC0FFC0};
  }
  return {0x5F1010, 0x105F10};
}

// ---------------------------------------------------------------------------
// Commands and bindings — the golden rule (settled 2027-01-01): NEVER force
// a key-binding on a human; every keyboard operation is a NAMED command and
// the key→command map is DATA. TEDI's split — the command table in
// editor.fky vs the binding maps (otedi.fky:401-405 global, :498-507 the
// search bar's own) — so redefining keys never means hunting code. Increment
// D adds the per-user binding file; these tables are its built-in fallback
// and its load target.
// ---------------------------------------------------------------------------
enum class app_command {
  NONE,
  QUIT,
  NEXT_CHANGE,
  PREV_CHANGE,
  FIND_OPEN,
  FIND_NEXT,
  FIND_PREVIOUS,
  FIND_START_FORWARDS,   // find bar: RETURN or CTRL_N
  FIND_START_BACKWARDS,  // find bar: CTRL_P
  FIND_COMPLETE,         // find bar: TAB extends to a corpus candidate
  FIND_UNCOMPLETE,       // find bar: SHIFT-TAB steps back through them
  CANCEL_INPUT_BAR,      // either bar: ESC cancels; the string lives on
  GO_TO_LINE_OPEN,       // normal mode: CTRL_G opens the bar
  GO_TO_LINE_JUMP,       // go-to bar: RETURN fires the jump
  WINDOW_NEXT,           // normal mode: TAB cycles to the next window
  WINDOW_PREVIOUS,       // normal mode: SHIFT-TAB cycles backwards
};

// Normal mode — TEDI/otedi's control bindings plus dview's existing keys.
// Printable 'n'/'p' are code points; KC symbols live above UNICODE_MAX, so
// the two never collide in one map. TAB/SHIFT-TAB switch windows (Michael's
// proposal 2027-01-01, overriding otedi's CTRL_PAGE_DOWN/UP at :409-410 —
// the tables are data, so keys can return later); the WM's complete circle
// carries the order (focus_next_window/focus_previous_window).
const std::map<term::Key, app_command> NORMAL_MODE_BINDINGS = {
    {term::KC::CTRL_Q, app_command::QUIT},
    {'n', app_command::NEXT_CHANGE},
    {'p', app_command::PREV_CHANGE},
    {term::KC::CTRL_F, app_command::FIND_OPEN},
    {term::KC::CTRL_N, app_command::FIND_NEXT},
    {term::KC::CTRL_P, app_command::FIND_PREVIOUS},
    {term::KC::CTRL_G, app_command::GO_TO_LINE_OPEN},
    {term::KC::TABULATOR, app_command::WINDOW_NEXT},
    {term::KC::SHIFT_TABULATOR, app_command::WINDOW_PREVIOUS},
};

// Field mode — otedi's search-bar table (otedi.fky:498-507): RETURN and
// CTRL_N start the search forwards, CTRL_P backwards, ESC cancels. TAB and
// SHIFT-TAB complete/uncomplete from the reviewed text (increment B; TEDI's
// smart_completion shape). The go-to bar's table stays untouched — line
// numbers do not complete.
const std::map<term::Key, app_command> FIELD_MODE_BINDINGS = {
    {term::KC::RETURN, app_command::FIND_START_FORWARDS},
    {term::KC::CTRL_N, app_command::FIND_START_FORWARDS},
    {term::KC::CTRL_P, app_command::FIND_START_BACKWARDS},
    {term::KC::TABULATOR, app_command::FIND_COMPLETE},
    {term::KC::SHIFT_TABULATOR, app_command::FIND_UNCOMPLETE},
    {term::KC::ESCAPE, app_command::CANCEL_INPUT_BAR},
};

// Go-to-line bar — TEDI's GO_TO_BAR table (new_tedi editor.fky:2556-2557):
// RETURN fires the jump, ESCAPE cancels. The same one-line shape as the
// find bar; the two bars never open at once (each owns the keyboard while
// open, so the other's opener is unreachable).
const std::map<term::Key, app_command> GO_TO_LINE_FIELD_BINDINGS = {
    {term::KC::RETURN, app_command::GO_TO_LINE_JUMP},
    {term::KC::ESCAPE, app_command::CANCEL_INPUT_BAR},
};

app_command command_for_key(const std::map<term::Key, app_command> &bindings,
                            term::Key code) {
  const auto binding = bindings.find(code);
  return binding == bindings.end() ? app_command::NONE : binding->second;
}

// One file of the review set. `lines` is the AFTER content (working tree
// for pending changes, HEAD's commit for a committed change set);
// `before_lines` is empty for added files and filled for modified ones —
// the LCS diff interleaves them into display rows at paint time.
struct review_file {
  std::string path;                       // repo-relative, as git reports it
  std::vector<std::string> lines;         // after content
  std::vector<std::string> before_lines;  // empty = added file
  bool is_added = false;                  // not in the before tree
  bool is_deleted = false;                // removed: shown from before content
  wm::Window *window = nullptr;  // WM observation, may be nulled
};

// One entry of the commit list (Michael's design, 2027-01-01): the
// virtual "worktree" entry — present when the tree has changes since the
// last commit — or one commit of HEAD's ancestry. The selector keys the
// per-session state: the same path denotes different contents and diffs
// across commits, so view memory and walk state never live under a bare
// path.
struct review_target {
  std::string selector;  // "worktree" or the commit's short hash
  std::string display;   // list row text: "worktree" / "<hash> <subject>"
  bool is_worktree = false;
};

// The per-session state key of one file: the selected target's selector
// plus the path. Both memory maps (view position, n/p walk) key by it —
// switching commits switches the content behind a path.
using session_state_key = std::pair<std::string, std::string>;

session_state_key state_key_for(const review_set &set,
                                const std::string &path);

// The find state (TEDI's shape, WITHOUT history — Michael's ruling: "We
// need no search history"). The field is a regular one-text-line window
// (Funky's create_window SIZE = 1, editor.fky:2157) hosting the shared
// text_editor widget; it CLOSES when the search fires (TEDI's
// close_window), so cycling never covers the document. The search string
// survives the closure — CTRL_N/CTRL_P then repeat with zero UI.
struct find_state {
  bool field_open = false;
  wm::text_editor field;          // the edit line itself (widget A2)
  bool has_search_string = false; // a search has run at least once
  std::string search_text;        // the last executed string
  int match_row = -1;             // display row of the current match
  int match_column = -1;          // byte offset within that row's text
  int match_length = 0;
  // The completion session (TEDI's info fields, editor.fky:1689-1693):
  // active while a prefix is set; the candidates are an insert-ordered
  // set over the corpus (first-seen order, deduped). Cycling is BOUNDED —
  // out of range at either end the field reverts to the bare prefix and
  // the index stays (change_completion's unchanged-info return,
  // editor.fky:1852-1861). The index is 0-based here (TEDI's is 1-based).
  bool completion_active = false;
  std::string completion_prefix;
  std::vector<std::string> completion_candidates;
  int completion_index = 0;
};

// The resolved review set for one run: where the repo lives, the commit
// list, and the files of the selected target.
struct review_set {
  std::string repo_path;  // absolute path of the repository root
  std::vector<review_file> files;
  // The commit list (Michael's design, 2027-01-01): the virtual worktree
  // entry when the tree is dirty, then HEAD's ancestry via git log. The
  // file list shows the SELECTED target's files; moving the commit cursor
  // loads that target's files (the update_screen hook owns the transition).
  std::vector<review_target> targets;
  int selected_target = -1;  // index into targets; syncs with the cursor
  wm::Window *commit_window = nullptr;  // WM observation, may be nulled
  wm::Window *list_window = nullptr;  // WM observation, may be nulled
  wm::Window *main_window = nullptr;  // WM observation, may be nulled
  // The main pane hosts the find bar window (open_find_field stacks it
  // below the document); dview never removes panes, so the pointer stays
  // valid for the run (the pane-invalidation rule: until remove_pane).
  wm::Pane *main_pane = nullptr;
  find_state find;                        // the search state (above)
  wm::Window *find_bar_window = nullptr;  // WM observation, may be nulled
  // The go-to-line bar (TEDI's GO_TO_BAR): the same one-line shape as the
  // find bar with its own field widget and window — the two bars never
  // open at once (each owns the keyboard while open). No history: Michael's
  // "no search history" ruling covers TEDI's go_to_history lines too.
  bool goto_field_open = false;
  wm::text_editor goto_field;
  wm::Window *goto_bar_window = nullptr;  // WM observation, may be nulled
  std::unique_ptr<lsp::Client>
      lsp_client;  // LSP client for semantic tokens
  // Both caches key by (target selector, path) — the same lesson as the
  // view memory and walk state: the same path under different commits is
  // different CONTENT, and a bare-path key would paint the first
  // commit's semantic colours / lexical spans over another commit's
  // lines (self-review 2027-01-01).
  std::map<session_state_key, std::vector<lsp::SemanticToken>> token_cache;
  // App-side lexical spans per file line (keywords/comments) — computed
  // once per file in a single ordered scan (block-comment state carries),
  // cached like the token cache. Indexed by 0-based FILE line; display
  // rows map through after_number ('+'/' ' rows only).
  std::map<session_state_key,
           std::vector<std::vector<lexical_span>>> lexical_cache;
  // The n/p walk state: the display row of the last change block jumped
  // to, per (target selector, file path) — the same path under different
  // commits is different content, so a bare path would cross wires. View-
  // top alone loses track when a jump clamps at max scroll (the landed
  // block sits BELOW the view top), so retracing needs memory of where
  // the walk actually is.
  std::map<session_state_key, int> diff_walk_state;
  // The per-session view memory (Michael, settled 2027-01-01: "only per
  // session" — never persisted, the pure-reader rule stands): the
  // AFTER-file gutter line number each file was last left at, keyed by
  // (target selector, path). A first visit opens at the top instead of
  // inheriting the previous file's scroll offset.
  std::map<session_state_key, int> file_view_memory;
  // Canvas redraw tracking (window-canvas concept Step 2): the canvases
  // are drawn on CONTENT change only; these observe what changed around
  // them. The selection index the main canvas was last drawn for, the
  // commit-list index that is loaded, and the list band's width when the
  // list canvas was last drawn (the ellipsis clip width derives from the
  // geometry — a resize redraws the list).
  int drawn_selection_index = -1;
  int drawn_commit_index = -1;
  int drawn_list_band_width = -1;
  int drawn_commit_band_width = -1;
};

// ---------------------------------------------------------------------------
// Declarations — every function main (and the definitions below) use.
// ---------------------------------------------------------------------------

// Run git with arguments in `repository`, capturing stdout; throws on a
// non-zero exit or a spawn failure. The single git bridge of the tool.
std::string run_git(const std::string &repository,
                    const std::vector<std::string> &arguments);

// Resolve the review set: the repo root, the commit list (the virtual
// worktree entry when git status shows real file changes, then HEAD's
// ancestry), and the selected target's files loaded. Throws when the path
// is not a git repository, git fails, or there is nothing to review.
review_set resolve_review_set(const std::string &path_argument);

// Fill set.files with the SELECTED target's content: the worktree target
// re-reads git status (fresh on every entry — the tree may have changed
// under the session), a commit target reads its diff against the parent.
void load_files_for_target(review_set &set);
void load_worktree_files(review_set &set);
void load_commit_files(review_set &set, const std::string &selector);

// The commit list's 0-based selection, derived from the commit window's
// cursor exactly like selected_file_index derives the file's — one read
// path, no stale copy.
int selected_target_index(const wm::Window &commit_window);

// One row of the interleaved diff display: ' ' context, '-' removed
// (before content), '+' added/changed (after content). after_number is
// the 1-based line number in the AFTER file for context/added rows,
// 0 for removed rows (they have no position in the after file).
struct diff_row {
  char kind;
  std::string text;
  int after_number = 0;
};

// The aligned display sequence (context/removed/added interleaved),
// built from an LCS walk. This is what the main pane paints.
std::vector<diff_row> compute_display_rows(
    const std::vector<std::string> &before,
    const std::vector<std::string> &after);

// Start rows (0-based display-row indices) of the change blocks: runs of
// consecutive non-context rows. One block per contiguous group — a mixed
// -/+ replace is ONE location (the patch convention), which is what n/p
// walk through.
std::vector<int> diff_block_starts(const std::vector<diff_row> &rows);

// Scroll the main window so the change block after/before `from_row`
// (0-based display row) sits at the top of the view, clamped into the
// valid range. direction +1 = next block, -1 = previous block; no blocks
// or nothing to move = unchanged. Returns the landed block's start row
// (-1 when nothing moved) so the caller can remember it for retracing.
int jump_to_diff(wm::Window *main_window,
                 const std::vector<diff_row> &rows, int from_row,
                 int direction);

// The event-loop/menu entry point: recompute the SELECTED file's display
// rows and jump +1 (next) / -1 (previous) change block. The walk state
// (review_set::diff_walk_state) makes repeated keys retrace the blocks
// actually visited, even when clamping hid them below the view top. No
// selection or no main window = no-op.
void jump_selected_file_to_diff(review_set &set, int direction);

int line_number_gutter_width(const review_file &file);

std::string pad_left(int number, int width);

std::vector<std::string> split_into_lines(const std::string &text);

// Terminal bring-up: mouse reporting mode, initialize (the protocol's
// failure shape — on error this posts the exit request and pumps until
// attempt_exit terminates; it NEVER returns), cursor hidden, keys wired.
void bring_up_terminal(io::IoObject &io,
                       term::Terminal &terminal);

// Resolve the review set BEFORE the WM comes up — a bad path or git
// failure reports through the message line + log and exits cleanly.
review_set resolve_review_set_or_fail(const std::string &path_argument,
                                      io::IoObject &io);

// Build the two-pane layout: split the root vertically (list left, main
// right), create both windows, wire close notifications. The list window
// holds the file pane; the main window shows the selected file.
void build_review_layout(wm::WindowManager &wm, review_set &set,
                         const term::Terminal &terminal);

// Draw the file list into the list window's canvas — one row per
// review-set entry at its content row, with selection highlight (the
// WM's blit places the visible slice; scrolling needs no app work).
// Called on content change (load) and when the band geometry changed
// underneath (resize hook in update_screen).
void draw_file_list_into_canvas(wm::WindowManager &wm, review_set &set);

// Draw the commit list into its window's canvas — one row per target
// (the virtual worktree entry / "<hash> <subject>"), the same cursor-
// window shape as the file list. Called on target switch and resize.
void draw_commit_list_into_canvas(wm::WindowManager &wm, review_set &set);

// One list window's canvas rows: the texts at their content rows, the
// selected row reversed across the clip width, long rows ellipsis-
// clipped — both lists share the shape; the windows and row sources
// differ. The canvas is content-sized to the row count.
void draw_string_list_rows(wm::Window &list_window,
                           const wm::colour_scheme &scheme,
                           const std::vector<std::string> &row_texts,
                           int selected_index);

// Draw the selected file's diff into the main window's canvas — the
// interleaved display rows at their content rows: context plain, removed
// on red, added/changed on green; gutter numbers, LSP semantic tokens and
// lexical accents ride along. Called on selection change and load.
void draw_main_content_into_canvas(wm::WindowManager &wm,
                                   review_set &set);

// The per-session view memory at a selection change: remember_file_view_
// position stores the LEAVING file's place (the gutter's AFTER-file line
// number at the view top); restore_file_view_position puts the ENTERED
// file back where it was left — or at the top on a first visit, replacing
// the scroll offset the previous file would otherwise leak into it.
void remember_file_view_position(review_set &set);
void restore_file_view_position(review_set &set);

// The find actions (TEDI's flow without history): open_field creates the
// one-line bar window and focuses it; close_field destroys it again;
// run_find_command searches the selected file's display rows from the view
// edge (first search) or past the last match (repeats), lands the match
// highlighted + scrolled into view, and reports "no match" through the
// message line at the ends (TEDI-faithful: no wrap, the string persists).
void open_find_field(wm::WindowManager &wm, review_set &set);
void close_find_field(wm::WindowManager &wm, review_set &set);
void run_find_command(wm::WindowManager &wm, review_set &set, bool forwards);

// Completion in the find field (TEDI's smart_completion shape — see the
// definition for the anchors and adaptations): direction +1 = TAB
// (forwards), -1 = SHIFT-TAB (backwards). No session yet: collect the
// corpus, one candidate inserts directly, many open a session; session
// live: cycle the index, bounded at both ends. The field's canvas
// redraws after every call (the dispatch owns that — completion itself
// touches no WM state).
void run_field_completion(review_set &set, int direction);

// Paint the current match as a reversed-colour span over its display row
// — the cell-level overlay after all text layers (the list highlight's
// swap pattern). A no-op when no match is live.
void paint_find_match_highlight(review_set &set);

// The field's canvas: the widget's line at the bar's content origin in
// the scheme's colours, redrawn on every keystroke (the canvas IS the
// window's content — the WM blits it).
void draw_find_field_canvas(wm::WindowManager &wm, review_set &set);

// The go-to-line bar (TEDI's go_to_line, new_tedi editor.fky:2580): the
// same one-line lifecycle as the find bar. run_goto_line_command takes the
// field's number as the GUTTER's after-file line number, clamps out-of-
// range requests to the first/last numbered row, reports "Invalid line
// no.!" for non-numeric input (new_tedi's message), and lands band-top
// exactly like a find match.
void open_goto_line_field(wm::WindowManager &wm, review_set &set);
void close_goto_line_field(wm::WindowManager &wm, review_set &set);
void run_goto_line_command(wm::WindowManager &wm, review_set &set);
void draw_goto_field_canvas(wm::WindowManager &wm, review_set &set);

// The viewport-pinned chrome the canvases cannot carry: the list pane's
// separator rule and the main pane's change-overview bar. Painted
// app-side AFTER the WM's blit (the blit would overwrite canvas cells at
// those columns), then diffed through a second Terminal::update() in the
// same frame — update_screen owns that pair.
void paint_pane_chrome(term::Terminal &terminal,
                       const wm::WindowManager &wm, review_set &set);

// The menu bar: File > Quit, Review > change navigation (n/p), Help > About.
void add_dview_menus(io::IoObject &io, wm::WindowManager &wm,
                     review_set &set);

// Paint + emit one pass: the app's band paints, then the WM's update (the
// paint pass AND the diff emitter) writes its escape diff through io.
void update_screen(io::IoObject &io, term::Terminal &terminal,
                   wm::WindowManager &wm, review_set &set);

// The event loop: get_events → WM routing → app keys (ctrl-q,
// navigation) → repaint. Never left; errors request termination and keep
// pumping.
void run_event_loop(io::IoObject &io, term::Terminal &terminal,
                    wm::WindowManager &wm, review_set &set);

}  // namespace

int main(int argument_count, char **arguments) {
  if (argument_count > 2) {
    std::cerr << "usage: dview [PATH]\n";
    return EXIT_FAILURE;
  }

  io::IoObject io;
  // Log levels are application-specific (settled 2026-12-25): dview owns
  // their meanings — today 1 = git/review failures, and logging is silent
  // until a level is enabled, so the opt-in comes first (before bring-up:
  // an initialize failure must still announce).
  io.enable_logging(1);

  term::Terminal terminal;
  bring_up_terminal(io, terminal);

  // Resolve the review set BEFORE the WM comes up — a bad path or git
  // failure reports through the message line + log and exits cleanly.
  std::string path_argument = (argument_count == 2) ? arguments[1] : ".";
  review_set set;
  try {
    set = resolve_review_set_or_fail(path_argument, io);
  } catch (const std::exception &error) {
    io.log(std::string("dview: ") + error.what());
    std::cerr << "dview: " << error.what() << "\n";
    return EXIT_FAILURE;
  }

  if (set.files.empty()) {
    io.log("dview: no files to review (clean tree, no HEAD changes)");
    std::cerr << "dview: nothing to review\n";
    return EXIT_SUCCESS;
  }

  wm::WindowManager wm(terminal);

  build_review_layout(wm, set, terminal);

  add_dview_menus(io, wm, set);

  update_screen(io, terminal, wm, set);
  run_event_loop(io, terminal, wm, set);
}

namespace {

// ---------------------------------------------------------------------------
// Definitions — after their use in main, per the house layout.
// ---------------------------------------------------------------------------

// Wrap one argument for POSIX sh: single quotes around the whole, each
// embedded quote replaced by the close-escape-reopen triple ('\'' ). The
// naive '<arg>' quoting this replaces broke on any path containing a
// single quote — the shell saw an unterminated string, git never ran, and
// the review set came back silently empty (self-review 2027-01-01).
std::string quote_sh_argument(const std::string &argument) {
  std::string quoted = "'";
  for (const char character : argument) {
    if (character == '\'') {
      quoted += "'\\''";
    } else {
      quoted += character;
    }
  }
  quoted += "'";
  return quoted;
}

std::string run_git(const std::string &repository,
                    const std::vector<std::string> &arguments) {
  // Build the command line: git -C <repo> <args...>. Popen is not in the
  // standard library; fork+exec with pipes is the portable shape. For v1
  // we shell out through /bin/sh (the tool is local-only, no untrusted
  // input) — a real process-spawn layer arrives when fkcpp's io grows it.
  // Every argument rides quote_sh_argument: repository paths and file
  // paths alike carry shell metacharacters in real repositories.
  std::string command = "git -C " + quote_sh_argument(repository);
  for (const std::string &argument : arguments) {
    command += " " + quote_sh_argument(argument);
  }
  command += " 2>/dev/null";

  FILE *pipe = popen(command.c_str(), "r");
  if (pipe == nullptr) {
    throw std::runtime_error("cannot spawn git");
  }
  std::string output;
  char buffer[4096];
  while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
    output += buffer;
  }
  int exit_status = pclose(pipe);
  if (exit_status != 0) {
    // The failure names its command: stderr stays suppressed (popen gives
    // one stream and corrupting parsed output with diagnostics is worse
    // than silence), but the log line must say WHAT ran and failed.
    std::string failed = "git command failed: git -C " + repository;
    for (const std::string &argument : arguments) {
      failed += " " + argument;
    }
    throw std::runtime_error(failed);
  }
  return output;
}

review_set resolve_review_set_or_fail(const std::string &path_argument,
                                      io::IoObject &io) {
  // Wrap resolve_review_set with io-logged failure reporting. The raw
  // resolver throws on git failures; this variant logs and rethrows so
  // main can exit cleanly.
  try {
    return resolve_review_set(path_argument);
  } catch (const std::exception &error) {
    io.log(std::string("dview: review set resolution failed: ") + error.what());
    throw;  // let main handle the exit
  }
}

review_set resolve_review_set(const std::string &path_argument) {
  review_set set;
  // Resolve the repo root (git -C <path> rev-parse --show-toplevel throws
  // when the path is not a repository — the guard we want).
  set.repo_path = run_git(path_argument, {"rev-parse", "--show-toplevel"});
  while (!set.repo_path.empty() && set.repo_path.back() == '\n') {
    set.repo_path.pop_back();
  }

  // Michael's design (2027-01-01): the commit list carries HEAD's
  // ancestry, plus — when git status shows changes since the last commit
  // — a virtual "worktree" entry at its top. The decision is made on the
  // PARSED status, not the raw string: only real files count (directories
  // and empty paths never do).
  std::string status = run_git(set.repo_path, {"status", "--porcelain"});
  bool tree_dirty = false;
  {
    std::size_t line_start = 0;
    while (line_start <= status.size()) {
      const std::size_t line_feed = status.find('\n', line_start);
      if (line_feed == std::string::npos && line_start >= status.size()) {
        break;
      }
      const std::size_t line_end =
          line_feed == std::string::npos ? status.size() : line_feed;
      const std::string line = status.substr(line_start, line_end - line_start);
      if (line.size() >= 4) {
        const std::string path = line.substr(3);
        if (!path.empty() && path.back() != '/') {
          tree_dirty = true;
        }
      }
      if (line_feed == std::string::npos) {
        break;
      }
      line_start = line_feed + 1;
    }
  }
  if (tree_dirty) {
    set.targets.push_back(review_target{"worktree", "worktree", true});
  }

  // HEAD's ancestry: one "<short hash> <subject>" line per commit. The
  // selector keys the per-session state; the display is the list row.
  const std::string log =
      run_git(set.repo_path, {"log", "--format=%h %s"});
  std::size_t line_start = 0;
  while (line_start <= log.size()) {
    const std::size_t line_feed = log.find('\n', line_start);
    if (line_feed == std::string::npos && line_start >= log.size()) {
      break;
    }
    const std::size_t line_end =
        line_feed == std::string::npos ? log.size() : line_feed;
    const std::string line = log.substr(line_start, line_end - line_start);
    if (!line.empty()) {
      const std::size_t space = line.find(' ');
      const std::string selector =
          space == std::string::npos ? line : line.substr(0, space);
      set.targets.push_back(review_target{selector, line, false});
    }
    if (line_feed == std::string::npos) {
      break;
    }
    line_start = line_feed + 1;
  }

  if (set.targets.empty()) {
    throw std::runtime_error("nothing to review — no commits and no "
                             "pending changes");
  }

  // The startup target: the worktree entry when the tree is dirty (the
  // default rule — pending changes first), else HEAD. Its files load now;
  // the commit window's cursor starts on the same row in the layout.
  set.selected_target = 0;
  load_files_for_target(set);
  return set;
}

// The per-session state key of one file under the SELECTED target.
session_state_key state_key_for(const review_set &set,
                                const std::string &path) {
  const std::string selector =
      (set.selected_target >= 0 &&
       set.selected_target < static_cast<int>(set.targets.size()))
          ? set.targets[static_cast<std::size_t>(set.selected_target)].selector
          : std::string();
  return {selector, path};
}

void load_files_for_target(review_set &set) {
  set.files.clear();
  if (set.selected_target < 0 ||
      set.selected_target >= static_cast<int>(set.targets.size())) {
    return;
  }
  const review_target &target =
      set.targets[static_cast<std::size_t>(set.selected_target)];
  if (target.is_worktree) {
    load_worktree_files(set);
  } else {
    load_commit_files(set, target.selector);
  }
}

// The worktree target's files: git status's pending changes, before =
// HEAD's version, after = the working tree (or the reverse for added /
// deleted files). Re-read on every entry — the tree may have changed
// under the session. A failed per-file load leaves it empty: the paint
// pass shows a blank band and the log carries the failure; the review
// set survives and the user can still walk through it.
void load_worktree_files(review_set &set) {
  const std::string status = run_git(set.repo_path, {"status", "--porcelain"});
  std::size_t line_start = 0;
  while (line_start <= status.size()) {
    const std::size_t line_feed = status.find('\n', line_start);
    if (line_feed == std::string::npos && line_start >= status.size()) {
      break;
    }
    const std::size_t line_end =
        line_feed == std::string::npos ? status.size() : line_feed;
    const std::string line = status.substr(line_start, line_end - line_start);
    if (line.size() >= 4) {
      const char index_x = line[0];
      const char index_y = line[1];
      const std::string path = line.substr(3);
      // Skip directories — only real files to review.
      if (!path.empty() && path.back() != '/') {
        review_file file;
        file.path = path;
        file.is_added = (index_x == '?' && index_y == '?');
        file.is_deleted = (index_x == 'D' || index_y == 'D');
        try {
          if (file.is_deleted) {
            // Deleted: show the BEFORE content (from HEAD), marked removed.
            const std::string before =
                run_git(set.repo_path, {"show", "HEAD:" + file.path});
            file.before_lines = split_into_lines(before);
            file.lines = {};  // no after content
          } else if (index_x == 'A' || index_y == 'A') {
            // Added — STAGED (index A) or untracked (??): the file has NO
            // HEAD version, so there is no before side; the working tree
            // holds the whole content. (The pre-fix shape tested only ??
            // and fell through to the modified branch's `show HEAD:<path>`,
            // which fails for a staged add — the file then loaded empty.)
            const std::string loaded =
                posix::load_file(set.repo_path + "/" + file.path);
            file.lines = split_into_lines(loaded);
            file.before_lines = {};  // empty = added
            file.is_added = true;
          } else {
            // Modified: before from HEAD, after from the working tree.
            const std::string before =
                run_git(set.repo_path, {"show", "HEAD:" + file.path});
            file.before_lines = split_into_lines(before);
            const std::string after =
                posix::load_file(set.repo_path + "/" + file.path);
            file.lines = split_into_lines(after);
          }
        } catch (const std::exception &error) {
          io::IoObject temp_io;  // local logging for this scope
          temp_io.enable_logging(1);
          temp_io.log("dview: cannot load " + file.path + ": " + error.what());
        }
        set.files.push_back(std::move(file));
      }
    }
    if (line_feed == std::string::npos) {
      break;
    }
    line_start = line_feed + 1;
  }
}

// A commit target's files: the paths it touched (git show's name-only
// listing), each with after = the commit's version and before = its
// parent's. A failing `show` names the edge: no parent version = added
// by the commit (or a root commit — every line new); no commit version =
// deleted by it. MERGE COMMIT LIMIT (v1, documented): git show lists
// nothing for a merge without -m/--cc, so a merge entry reviews as an
// empty file list — combined-diff review is a later call if Michael
// wants it.
void load_commit_files(review_set &set, const std::string &selector) {
  const std::string names =
      run_git(set.repo_path, {"show", "--name-only", "--format=", selector});
  std::size_t line_start = 0;
  while (line_start <= names.size()) {
    const std::size_t line_feed = names.find('\n', line_start);
    if (line_feed == std::string::npos && line_start >= names.size()) {
      break;
    }
    const std::size_t line_end =
        line_feed == std::string::npos ? names.size() : line_feed;
    const std::string path = names.substr(line_start, line_end - line_start);
    if (!path.empty()) {
      review_file file;
      file.path = path;
      try {
        const std::string after =
            run_git(set.repo_path, {"show", selector + ":" + path});
        file.lines = split_into_lines(after);
      } catch (const std::exception &) {
        file.is_deleted = true;  // no version in the commit — removed by it
      }
      try {
        const std::string before = run_git(
            set.repo_path, {"show", selector + "^:" + path});
        file.before_lines = split_into_lines(before);
      } catch (const std::exception &) {
        file.is_added = true;  // no parent version — added (or root commit)
      }
      set.files.push_back(std::move(file));
    }
    if (line_feed == std::string::npos) {
      break;
    }
    line_start = line_feed + 1;
  }
}

int selected_target_index(const wm::Window &commit_window) {
  // The commit selection's single read path — selected_file_index's shape
  // on the commit window: 1-based cursor to 0-based index, no cursor = -1.
  if (!commit_window.cursor_row.has_value()) {
    return -1;
  }
  return *commit_window.cursor_row - 1;
}

// The diff-table cell cap (self-review 2027-01-01, finding 3): the LCS
// DP table is (n+1)×(m+1) ints — measured 1.6 GB peak RSS on a 20k×20k
// line pair, unbounded beyond. The cap admits files up to ~5k×5k lines
// (~100 MB); past it the walk degrades to the prefix/suffix trim below.
// Git itself diffs the same 20k pair in milliseconds — the full-table
// engine is a later increment (a concept is staged for it); this guard
// keeps the tool usable on lock files and vendor code today.
constexpr std::size_t DIFF_TABLE_CELL_CAP = 25000000;

std::vector<diff_row> compute_display_rows(
    const std::vector<std::string> &before,
    const std::vector<std::string> &after) {
  // The aligned display sequence from the same LCS walk: context rows
  // (matched lines), '-' rows (removed before content), '+' rows
  // (added/changed after content). Backtracking emits in reverse display
  // order; ties prefer the INS side so that after the reversal a replace
  // block reads '-' lines first, then '+' lines (the patch convention).
  const std::size_t n = before.size();
  const std::size_t m = after.size();

  std::vector<diff_row> rows;
  if (n == 0 && m == 0) {
    return rows;
  }

  // Past the cap: the common prefix/suffix trim — O(n+m), no table. The
  // unchanged head and tail stay context; the middle renders as one
  // removed block then one added block (the patch convention's shape).
  // That is exactly what a human skimming a huge diff wants, and it
  // degrades to the plain shape when nothing trims (a full rewrite).
  if ((n + 1) * (m + 1) > DIFF_TABLE_CELL_CAP) {
    std::size_t prefix = 0;
    while (prefix < n && prefix < m && before[prefix] == after[prefix]) {
      ++prefix;
    }
    std::size_t suffix = 0;
    while (suffix < n - prefix && suffix < m - prefix &&
           before[n - 1 - suffix] == after[m - 1 - suffix]) {
      ++suffix;
    }
    for (std::size_t i = 0; i < prefix; ++i) {
      rows.push_back(diff_row{' ', before[i], static_cast<int>(i + 1)});
    }
    for (std::size_t i = prefix; i + suffix < n; ++i) {
      rows.push_back(diff_row{'-', before[i], 0});
    }
    for (std::size_t j = prefix; j + suffix < m; ++j) {
      rows.push_back(diff_row{'+', after[j], static_cast<int>(j + 1)});
    }
    for (std::size_t s = 0; s < suffix; ++s) {
      const std::size_t j = m - suffix + s;
      rows.push_back(diff_row{' ', after[j], static_cast<int>(j + 1)});
    }
    return rows;
  }

  // The DP table: lcs[i][j] = length of the LCS of before[0..i) and
  // after[0..j). Standard textbook shape.
  std::vector<std::vector<int>> lcs(n + 1, std::vector<int>(m + 1, 0));
  for (std::size_t i = 1; i <= n; ++i) {
    for (std::size_t j = 1; j <= m; ++j) {
      if (before[i - 1] == after[j - 1]) {
        lcs[i][j] = lcs[i - 1][j - 1] + 1;
      } else {
        lcs[i][j] = std::max(lcs[i - 1][j], lcs[i][j - 1]);
      }
    }
  }

  std::size_t i = n, j = m;
  while (i > 0 || j > 0) {
    if (i > 0 && j > 0 && before[i - 1] == after[j - 1]) {
      // Matched context line.
      rows.push_back(diff_row{' ', before[i - 1], static_cast<int>(j)});
      --i;
      --j;
    } else if (j > 0 && (i == 0 || lcs[i][j - 1] >= lcs[i - 1][j])) {
      // Added/changed line (tie prefers ins, so dels precede ins after
      // the reversal below).
      rows.push_back(diff_row{'+', after[j - 1], static_cast<int>(j)});
      --j;
    } else {
      // Removed line.
      rows.push_back(diff_row{'-', before[i - 1], 0});
      --i;
    }
  }
  std::reverse(rows.begin(), rows.end());
  return rows;
}

std::vector<int> diff_block_starts(const std::vector<diff_row> &rows) {
  // A block starts at every non-context row whose predecessor is context
  // (or the file start): contiguous '-'/'+' runs collapse into ONE entry.
  std::vector<int> starts;
  for (std::size_t i = 0; i < rows.size(); ++i) {
    if (rows[i].kind == ' ') {
      continue;
    }
    if (i == 0 || rows[i - 1].kind == ' ') {
      starts.push_back(static_cast<int>(i));
    }
  }
  return starts;
}

int jump_to_diff(wm::Window *main_window,
                 const std::vector<diff_row> &rows, int from_row,
                 int direction) {
  // from_row is the CURRENT anchor as a 0-based display-row index.
  // next: the first block start strictly after it; previous: the last
  // block start strictly before it — so sitting on a block's top and
  // pressing the same key again always moves to a DIFFERENT block.
  const std::vector<int> starts = diff_block_starts(rows);
  if (starts.empty() || main_window == nullptr) {
    return -1;
  }
  int target = -1;
  if (direction > 0) {
    for (const int start : starts) {
      if (start > from_row) {
        target = start;
        break;
      }
    }
  } else {
    for (int i = static_cast<int>(starts.size()) - 1; i >= 0; --i) {
      if (starts[static_cast<std::size_t>(i)] < from_row) {
        target = starts[static_cast<std::size_t>(i)];
        break;
      }
    }
  }
  if (target < 0) {
    return -1;  // no block in that direction: stay put
  }

  // Block top at the view top, clamped into the valid scroll range (a
  // block near the file end keeps the viewport full).
  const int band_rows = main_window->viewport_height();
  const int max_first_row =
      std::max(1, static_cast<int>(rows.size()) - std::max(1, band_rows) + 1);
  main_window->first_visible_row = std::clamp(target + 1, 1, max_first_row);
  return target;
}

void jump_selected_file_to_diff(review_set &set, int direction) {
  const int selected_index = selected_file_index(*set.list_window);
  if (selected_index < 0 ||
      selected_index >= static_cast<int>(set.files.size()) ||
      set.main_window == nullptr) {
    return;
  }
  const review_file &file = set.files[static_cast<std::size_t>(selected_index)];
  // The same rows the paint pass computes — deterministic, cheap at
  // review-set sizes, and free of cache-invalidation concerns.
  const std::vector<diff_row> rows =
      compute_display_rows(file.before_lines, file.lines);

  // Walk anchor: the block we last landed on WHEN it is still on screen —
  // a clamped jump leaves the landed block BELOW the view top, and
  // retracing from the view top alone would overshoot backwards. Scrolled
  // away from the walked block? The anchor falls back to the view top:
  // n/p then mean "next/previous from what I am looking at".
  const int view_top = set.main_window->first_visible_row - 1;
  int anchor = view_top;
  const session_state_key walk_key = state_key_for(set, file.path);
  const auto walk_it = set.diff_walk_state.find(walk_key);
  if (walk_it != set.diff_walk_state.end()) {
    const int walked = walk_it->second;
    const int band_rows = set.main_window->viewport_height();
    if (walked >= view_top && walked < view_top + std::max(1, band_rows)) {
      anchor = walked;
    }
  }

  const int landed = jump_to_diff(set.main_window, rows, anchor, direction);
  if (landed >= 0) {
    set.diff_walk_state[walk_key] = landed;
  }
}

int line_number_gutter_width(const review_file &file) {
  // The same geometry as text_viewer: digit width for the line count + one
  // space. Zero when line numbers are disabled (v1: always on for review).
  return static_cast<int>(std::to_string(file.lines.size()).size()) + 1;
}

std::string pad_left(int number, int width) {
  const std::string digits = std::to_string(number);
  const int padding = std::max(0, width - static_cast<int>(digits.size()));
  return std::string(static_cast<std::size_t>(padding), ' ') + digits;
}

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

const std::vector<std::string> &lexical_keywords(const std::string &language) {
  // v1 lists: C++ core keywords and Python keywords — the family's working
  // languages. Everything else gets NO lexical pass (an empty list means
  // the scan is a no-op): markdown/html wait for their own treatment or
  // LSP coverage rather than a guessed list.
  static const std::vector<std::string> CPP_KEYWORDS = {
      "alignas",       "alignof",     "and",
      "and_eq",        "asm",         "auto",
      "bitand",        "bitor",       "bool",
      "break",         "case",        "catch",
      "char",          "char8_t",     "char16_t",
      "char32_t",      "class",       "compl",
      "concept",       "const",       "consteval",
      "constexpr",     "constinit",   "const_cast",
      "continue",      "co_await",    "co_return",
      "co_yield",      "decltype",    "default",
      "delete",        "do",          "double",
      "dynamic_cast",  "else",        "enum",
      "explicit",      "export",      "extern",
      "false",         "float",       "for",
      "friend",        "goto",        "if",
      "inline",        "int",         "long",
      "mutable",       "namespace",   "new",
      "noexcept",      "not",         "not_eq",
      "nullptr",       "operator",    "or",
      "or_eq",         "private",     "protected",
      "public",        "register",    "reinterpret_cast",
      "requires",      "return",      "short",
      "signed",        "sizeof",      "static",
      "static_assert", "static_cast", "struct",
      "switch",        "template",    "this",
      "throw",         "true",        "try",
      "typedef",       "typeid",      "typename",
      "union",         "unsigned",    "using",
      "virtual",       "void",        "volatile",
      "wchar_t",       "while",       "xor",
      "xor_eq",
  };
  static const std::vector<std::string> PYTHON_KEYWORDS = {
      "False",  "None",   "True",    "and",      "as",       "assert", "async",
      "await",  "break",  "class",   "continue", "def",      "del",    "elif",
      "else",   "except", "finally", "for",      "from",     "global", "if",
      "import", "in",     "is",      "lambda",   "nonlocal", "not",    "or",
      "pass",   "raise",  "return",  "try",      "while",    "with",   "yield",
  };
  if (language == "cpp" || language == "c") {
    return CPP_KEYWORDS;
  }
  if (language == "python") {
    return PYTHON_KEYWORDS;
  }
  static const std::vector<std::string> EMPTY;
  return EMPTY;
}

void scan_lexical_line(const std::string &language, const std::string &line,
                       bool &in_block_comment,
                       std::vector<lexical_span> &spans_out) {
  // Known v1 limitation: string-literal contents are scanned like code,
  // so a keyword WORD inside a string literal gets styled. A real lexer
  // would track strings — that is parsing territory, deliberately not
  // crossed for a v1 accent pass.
  const bool cpp_comments = (language == "cpp" || language == "c");
  const bool hash_comments = (language == "python");
  if (!cpp_comments && !hash_comments) {
    return;  // no lexical treatment for this language yet
  }
  const std::vector<std::string> &keywords = lexical_keywords(language);

  std::size_t i = 0;
  while (i < line.size()) {
    if (in_block_comment) {
      const std::size_t end = line.find("*/", i);
      if (end == std::string::npos) {
        // The whole remainder is comment; state carries to the next line.
        spans_out.push_back(lexical_span{
            static_cast<int>(i), static_cast<int>(line.size() - i), true});
        return;
      }
      spans_out.push_back(lexical_span{static_cast<int>(i),
                                       static_cast<int>(end + 2 - i), true});
      in_block_comment = false;
      i = end + 2;
      continue;
    }
    if (cpp_comments && line.compare(i, 2, "//") == 0) {
      spans_out.push_back(lexical_span{
          static_cast<int>(i), static_cast<int>(line.size() - i), true});
      return;  // the rest of the line is comment
    }
    if (cpp_comments && line.compare(i, 2, "/*") == 0) {
      in_block_comment = true;
      continue;  // the block branch picks up from here
    }
    if (hash_comments && line[i] == '#') {
      spans_out.push_back(lexical_span{
          static_cast<int>(i), static_cast<int>(line.size() - i), true});
      return;
    }
    if (std::isalpha(static_cast<unsigned char>(line[i])) || line[i] == '_') {
      std::size_t j = i;
      while (j < line.size() &&
             (std::isalnum(static_cast<unsigned char>(line[j])) ||
              line[j] == '_')) {
        ++j;
      }
      const std::string word = line.substr(i, j - i);
      for (const std::string &keyword : keywords) {
        if (word == keyword) {
          spans_out.push_back(lexical_span{static_cast<int>(i),
                                           static_cast<int>(j - i), false});
          break;
        }
      }
      i = j;  // word-boundary: no keyword can start inside an identifier
      continue;
    }
    ++i;
  }
}

bool lexical_overlaps_token(const lsp::SemanticToken *tokens,
                            std::size_t token_count, int token_line, int start,
                            int length) {
  for (std::size_t t = 0; t < token_count; ++t) {
    const lsp::SemanticToken &token = tokens[t];
    if (token.line != token_line) {
      continue;
    }
    // Half-open interval overlap test.
    if (start < token.start_char + token.length &&
        token.start_char < start + length) {
      return true;
    }
  }
  return false;
}

void bring_up_terminal(io::IoObject &io,
                       term::Terminal &terminal) {
  // Mouse reporting on CLICKS before initialize (TEDI parity): the title-
  // bar buttons paint only when reporting is enabled (do_show_mouse_ui),
  // and the click routing needs reported events to act on.
  terminal.mouse_reporting = term::mouse_reporting_mode::CLICKS;
  try {
    terminal.initialize(io);
  } catch (const std::exception &error) {
    // The protocol's failure shape: post the request WITH the error —
    // attempt_exit announces "ERROR: <what> - exiting" at fire time
    // (the error rides the protocol's own channel), finalizes whatever
    // initialize registered, and terminates from inside get_events.
    // Nothing returns from here — the loop is never left from app code.
    io.exit(EXIT_FAILURE, std::string("dview: ") + error.what());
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

void build_review_layout(wm::WindowManager &wm, review_set &set,
                         const term::Terminal &terminal) {
  // Two columns of the flat pane model (settled 2026-12-31): the desktop
  // holds a vector of panes; add_pane appends a column and set_pane_width
  // requests the list's cell width directly — the per-mille conversion,
  // the renormalisation and the verified landing all live in the WM now.
  wm::Pane &list_pane = wm.add_pane();
  wm::Pane &main_pane = wm.add_pane();

  const int terminal_width = (terminal.width > 0) ? terminal.width : 80;
  const int list_width = compute_list_pane_width(terminal_width);
  wm.set_pane_width(list_pane, list_width);

  // The left column stacks TWO windows (Michael's design, 2027-01-01):
  // the commit list on top, the file list below — creation order is the
  // band stack's top-to-bottom order. Variable bands distribute EVENLY
  // (Funky's bresenham shape), so a long history scrolls inside its own
  // band instead of squeezing the file list. The right column carries
  // the main window alone.
  wm::Window &commit_window = wm.create_window(list_pane, "Commits");
  wm::Window &list_window = wm.create_window(list_pane, "Files");
  wm::Window &main_window = wm.create_window(main_pane, "Main");

  // Wire close notifications: a CLOSE-button press destroys the window
  // under the app's feet; the notification nulls the observation instead
  // of leaving a dangling pointer for the paint pass.
  commit_window.on_close = [&set] { set.commit_window = nullptr; };
  list_window.on_close = [&set] { set.list_window = nullptr; };
  main_window.on_close = [&set] { set.main_window = nullptr; };

  // Track the window pointers in the review set (the WM does not expose
  // all_windows(); the app owns the observations).
  set.commit_window = &commit_window;
  set.list_window = &list_window;
  set.main_window = &main_window;
  set.main_pane = &main_pane;

  // The main window shows the selected file — set its extents and wire it
  // into the review_file vector (v1: one window per run, showing one file
  // at a time; a future increment may open multiple windows).
  if (!set.files.empty()) {
    review_file &first = set.files[0];
    first.window = &main_window;
    int longest_line = 0;
    for (const std::string &line : first.lines) {
      longest_line = std::max(longest_line, static_cast<int>(line.size()));
    }
    main_window.content_height = static_cast<int>(first.lines.size());
    main_window.content_width = longest_line;
  }

  // The list windows have no content of their own — they're UI panes.
  // Their content extents are the row counts (for scrolling).
  list_window.content_height = static_cast<int>(set.files.size());
  list_window.content_width = list_width - 2;  // minus scrollbar slot
  commit_window.content_height = static_cast<int>(set.targets.size());
  commit_window.content_width = list_width - 2;

  // Both lists are CURSOR WINDOWS (TEDI's USE_CURSOR pattern,
  // editor.fky:2134): cursor_row IS the selection, in the WM's 1-based
  // logical content coordinates. The WM's move ops already implement the
  // cursor branch (window_manager.fky's two-branch move_up/move_down), so
  // arrows navigate a list — when it has focus — and check_contents
  // scroll-follows the cursor inside update(). dview reads cursor_row back
  // as the selection index; there is no app-side arrow handling at all.
  if (!set.files.empty()) {
    list_window.cursor_row = 1;  // 1-based: first file is at row 1
  } else {
    list_window.cursor_row.reset();  // empty list: no cursor
  }
  // The commit cursor starts on the startup target's row — resolve
  // loaded that target's files, so the drawn state and the cursor agree
  // from the first pass (drawn_commit_index records the same fact).
  if (!set.targets.empty()) {
    commit_window.cursor_row = set.selected_target + 1;
  } else {
    commit_window.cursor_row.reset();
  }
  set.drawn_commit_index = set.selected_target;

  // Focus the LIST at startup (settled 2026-12-26): picking a file is the
  // user's first action in a review tool, and arrows only navigate the
  // focused window. Creating the list last would also focus it (creation
  // takes focus, Funky parity), but the main window's construction order
  // feeds the extents above — an explicit focus call keeps both orders
  // readable. Clicking either pane moves focus afterwards.
  wm.focus_window(list_window);
}

int selected_file_index(const wm::Window &list_window) {
  // The selection's single read path: derive the 0-based index from the
  // list window's cursor (1-based logical content coordinates, Funky
  // parity). A missing cursor (empty list / closed window) = -1.
  if (!list_window.cursor_row.has_value()) {
    return -1;
  }
  return *list_window.cursor_row - 1;
}

void draw_file_list_into_canvas(wm::WindowManager &wm, review_set &set) {
  // Draw every file row into the list window's canvas at its content row
  // — window-canvas concept Step 2: the WM's blit places the visible
  // slice, so scrolling needs no app work — and unlike the old per-pass
  // paint (which ignored first_visible_row), the canvas model keeps rows
  // and scroll offset in lockstep by construction. The selection highlight
  // and the ellipsis clip live at content coordinates; the separator rule
  // is viewport-pinned chrome and rides paint_pane_chrome instead.
  wm::Window *list_window = set.list_window;
  if (list_window == nullptr) {
    return;  // closed by its button — the pane is gone
  }
  const wm::colour_scheme &scheme = wm.current_colour_scheme();
  set.drawn_list_band_width = list_window->viewport_width();

  std::vector<std::string> row_texts;
  row_texts.reserve(set.files.size());
  for (const review_file &file : set.files) {
    row_texts.push_back(file.path);
  }
  draw_string_list_rows(*list_window, scheme, row_texts,
                        selected_file_index(*list_window));
}

void draw_commit_list_into_canvas(wm::WindowManager &wm, review_set &set) {
  // The commit list's rows — the virtual worktree entry and HEAD's
  // ancestry ("worktree" / "<hash> <subject>") — in the file list's
  // cursor-window shape.
  wm::Window *commit_window = set.commit_window;
  if (commit_window == nullptr) {
    return;  // closed by its button — the pane is gone
  }
  const wm::colour_scheme &scheme = wm.current_colour_scheme();
  set.drawn_commit_band_width = commit_window->viewport_width();

  std::vector<std::string> row_texts;
  row_texts.reserve(set.targets.size());
  for (const review_target &target : set.targets) {
    row_texts.push_back(target.display);
  }
  draw_string_list_rows(*commit_window, scheme, row_texts,
                        selected_target_index(*commit_window));
}

// One list window's canvas rows — both lists share the shape: the texts
// at their content rows, the selected row reversed across the clip width,
// long rows ellipsis-clipped. The canvas is content-sized to the row
// count; the WM's blit places the visible slice.
void draw_string_list_rows(wm::Window &list_window,
                           const wm::colour_scheme &scheme,
                           const std::vector<std::string> &row_texts,
                           int selected_index) {
  // The clip width for row text: the reserved viewport minus the
  // separator column — with the vertical bar showing the highlight ends
  // one column before the rule; without it, at the band edge. Geometry-
  // derived; the resize hooks in update_screen redraw when the viewport
  // changes underneath (a resize, or a bar arming on a row-count change,
  // which redraws anyway).
  const int clip_width = std::max(1, list_window.viewport_width() - 1);

  // The canvas is content-sized: one row per text, uniform clip width.
  list_window.set_content_size(clip_width, static_cast<int>(row_texts.size()));
  list_window.canvas.set_bg_color(scheme.background_colour);
  list_window.canvas.set_fg_color(scheme.text_colour);
  list_window.canvas.clear_text_attributes();
  list_window.canvas.clear();

  for (int row = 0; row < static_cast<int>(row_texts.size()); ++row) {
    // The row text: indent + text, ellipsis-clipped to the canvas width
    // (long rows end in an ellipsis instead of being hard-cut at the band
    // edge — the UX the clipping fix settled on).
    std::string row_text = " " + row_texts[static_cast<std::size_t>(row)];
    if (row_text.size() > static_cast<std::size_t>(clip_width)) {
      row_text = row_text.substr(0, static_cast<std::size_t>(clip_width - 1)) +
                 "\u2026";
    }

    // The selected row: reverse video across the canvas width (the old
    // band-width highlight), then the text in the swapped pair.
    if (row == selected_index) {
      list_window.canvas.set_bg_color(scheme.text_colour);
      list_window.canvas.set_fg_color(scheme.background_colour);
      list_window.canvas.draw_text(
          0, row, std::string(static_cast<std::size_t>(clip_width), ' '));
    } else {
      list_window.canvas.set_bg_color(scheme.background_colour);
      list_window.canvas.set_fg_color(scheme.text_colour);
    }
    list_window.canvas.draw_text(0, row, row_text);

    // Reset colours after the row.
    list_window.canvas.set_bg_color(scheme.background_colour);
    list_window.canvas.set_fg_color(scheme.text_colour);
  }
}

void draw_main_content_into_canvas(wm::WindowManager &wm,
                                   review_set &set) {
  // Draw the selected file's diff into the main window's canvas — the
  // window-canvas concept Step 2: every display row sits at its content
  // row, columns [gutter][text]; the WM's blit places the visible slice
  // and the scroll offsets select which part. The app does NO scroll math
  // and NO per-pass paint: drawing happens on selection / load change
  // only. Context lines plain, removed on red, added/changed on green
  // (the interleaved display rows); tints adapt to the scheme; LSP
  // semantic tokens and lexical accents ride as foreground colours.
  if (set.files.empty() || set.list_window == nullptr) {
    return;  // no selection or no list window — the canvas stays empty
  }
  const int selected_index = selected_file_index(*set.list_window);
  if (selected_index < 0 ||
      selected_index >= static_cast<int>(set.files.size())) {
    return;  // out of range — the canvas stays empty
  }
  review_file &file = set.files[static_cast<std::size_t>(selected_index)];

  // The main window is the SECOND window created (the split's second half).
  // Track its pointer from build_review_layout (the WM does not expose
  // all_windows(); the app owns the observation).
  wm::Window *main_window = set.main_window;
  if (main_window == nullptr) {
    return;  // closed by its button — the pane is gone
  }

  // The title bar carries the reviewed file's path (repo-relative, the
  // same string the list row shows) — the window identifies what it
  // displays. This draw runs on every selection change and the first
  // pass, so the title tracks the cursor through the list.
  main_window->title = file.path;

  const wm::colour_scheme &scheme = wm.current_colour_scheme();

  // The aligned display sequence: context / removed ('-') / added ('+')
  // rows interleaved — removed lines are shown inline now (the red/green
  // diff scheme). Computed per paint (v1: no caching; the LCS is cheap for
  // review-sized files). Deleted files naturally render as all-'-' rows.
  const std::vector<diff_row> rows =
      compute_display_rows(file.before_lines, file.lines);

  // Request semantic tokens for this file if not cached. The cache key
  // carries the selected target: the same path under another commit is
  // different content (self-review 2027-01-01).
  std::vector<lsp::SemanticToken> *tokens_ptr = nullptr;
  const session_state_key token_key = state_key_for(set, file.path);
  auto cache_it = set.token_cache.find(token_key);
  if (cache_it == set.token_cache.end()) {
    // Not cached — request from LSP.
    if (!set.lsp_client) {
      set.lsp_client = std::make_unique<lsp::Client>();
    }
    std::string language = lsp::detect_language(file.path);
    std::string full_path = set.repo_path + "/" + file.path;
    std::string content;
    for (const auto &line : file.lines) {
      content += line + "\n";
    }
    try {
      std::vector<lsp::SemanticToken> tokens =
          set.lsp_client->request_semantic_tokens(language, full_path, content);
      cache_it = set.token_cache.emplace(token_key, std::move(tokens)).first;
    } catch (const std::exception &) {
      // LSP failed — cache empty tokens, continue without highlighting.
      cache_it =
          set.token_cache
              .emplace(token_key, std::vector<lsp::SemanticToken>{})
              .first;
    }
  }
  tokens_ptr = &cache_it->second;

  // App-side lexical spans for this file (keywords/comments) — computed
  // once per file in a single ordered scan so block-comment state carries
  // from line one regardless of where the view starts. The scan is a
  // no-op for languages without a lexical pass. Keyed by target like the
  // token cache.
  auto lex_it = set.lexical_cache.find(token_key);
  if (lex_it == set.lexical_cache.end()) {
    const std::string lexical_language = lsp::detect_language(file.path);
    std::vector<std::vector<lexical_span>> per_line;
    bool in_block_comment = false;
    for (const std::string &line : file.lines) {
      std::vector<lexical_span> spans;
      scan_lexical_line(lexical_language, line, in_block_comment, spans);
      per_line.push_back(std::move(spans));
    }
    lex_it = set.lexical_cache.emplace(token_key, std::move(per_line)).first;
  }
  const std::vector<std::vector<lexical_span>> *lexical_ptr = &lex_it->second;

  const semantic_color_theme theme;
  const diff_colors colors = diff_colors_for(scheme);
  const int gutter = line_number_gutter_width(file);

  // Resolve semantic-token colours by the SERVER's legend names: type
  // indices are server-specific (LSP), so a fixed index mapping is wrong
  // by construction — clangd's index 0 is "variable", not "comment"
  // (verified against its initialize response). Without a legend the
  // types are uninterpretable and nothing gets coloured. Unmapped names
  // stay the scheme's text colour.
  std::vector<uint32_t> type_colors;
  if (set.lsp_client) {
    const std::vector<std::string> &legend =
        set.lsp_client->token_legend(lsp::detect_language(file.path));
    for (const std::string &name : legend) {
      uint32_t color = scheme.text_colour;
      if (name == "comment") {
        color = theme.comment;
      } else if (name == "string") {
        color = theme.string;
      } else if (name == "keyword") {
        color = theme.keyword;
      } else if (name == "number") {
        color = theme.number;
      } else if (name == "type" || name == "class" || name == "interface" ||
                 name == "enum" || name == "enumMember" ||
                 name == "typeParameter" || name == "namespace" ||
                 name == "concept") {
        color = theme.type;
      } else if (name == "function" || name == "method") {
        color = theme.function;
      }
      type_colors.push_back(color);
    }
  }

  // The canvas is content-sized: one row per display row, columns
  // [gutter][text]. set_content_size keeps the extent and the canvas in
  // lockstep (the WM's move bounds and scrollbar necessity read the
  // extent); the old manual extent writes + offset clamp go away — a
  // stale scroll offset from a previously selected (longer) file is
  // clamped by the WM's own per-pass logic now... actually no: the WM
  // clamps against the CURRENT extent every pass, so a shrink is handled
  // there. The app draws; the WM bounds.
  int longest_row = 0;
  for (const diff_row &row : rows) {
    longest_row = std::max(longest_row, static_cast<int>(row.text.size()));
  }
  main_window->set_content_size(gutter + longest_row,
                                static_cast<int>(rows.size()));
  main_window->canvas.set_bg_color(scheme.background_colour);
  main_window->canvas.set_fg_color(scheme.text_colour);
  main_window->canvas.clear_text_attributes();
  main_window->canvas.clear();
  set.drawn_selection_index = selected_index;

  // Every display row draws at its content row — no scroll offset in the
  // app (the blit's source rectangle is the offset), no band-width limit
  // (the canvas clips, and the overview bar paints opaquely over the
  // viewport's right edge in paint_pane_chrome).
  for (int display_row = 0; display_row < static_cast<int>(rows.size());
       ++display_row) {
    const diff_row &row = rows[static_cast<std::size_t>(display_row)];

    // Row background by kind: red for removed, green for added/changed,
    // scheme background for context. Foreground stays the scheme's text
    // colour — readable on all three tints in both scheme families.
    if (row.kind == '-') {
      main_window->canvas.set_bg_color(colors.removed_bg);
    } else if (row.kind == '+') {
      main_window->canvas.set_bg_color(colors.added_bg);
    } else {
      main_window->canvas.set_bg_color(scheme.background_colour);
    }
    main_window->canvas.set_fg_color(scheme.text_colour);

    // The gutter: the AFTER line number for context/added rows, blank for
    // removed rows (they have no position in the after file). TEDI's GREY
    // number + space separator.
    if (gutter > 0) {
      main_window->canvas.set_fg_color(LINE_NUMBER_GREY);
      const std::string number =
          row.after_number > 0
              ? pad_left(row.after_number, gutter - 1) + " "
              : std::string(static_cast<std::size_t>(gutter), ' ');
      main_window->canvas.draw_text(0, display_row, number);
    }

    // The row text: default colour, switched to LSP token colours where
    // tokens overlap (removed rows carry no after-side tokens). Tokens
    // arrive in order; the walk covers the whole line — the canvas clips
    // what the viewport does not show.
    const int token_line = (row.kind == '-') ? -1 : row.after_number - 1;
    std::size_t pos = 0;
    while (pos < row.text.size()) {
      const lsp::SemanticToken *hit = nullptr;
      if (token_line >= 0) {
        for (const lsp::SemanticToken &token : *tokens_ptr) {
          if (token.line == token_line &&
              token.start_char + token.length > static_cast<int>(pos)) {
            hit = &token;
            break;  // tokens are ordered — the first overlap wins
          }
        }
      }
      int segment = static_cast<int>(row.text.size() - pos);
      uint32_t fg = scheme.text_colour;
      if (hit != nullptr && hit->start_char > static_cast<int>(pos)) {
        // Default-coloured gap before the token.
        segment = std::min(segment, hit->start_char - static_cast<int>(pos));
      } else if (hit != nullptr) {
        // At/inside the token: its colour up to the token's end.
        segment = std::min(
            segment, hit->start_char + hit->length - static_cast<int>(pos));
        if (hit->token_type >= 0 &&
            static_cast<std::size_t>(hit->token_type) < type_colors.size()) {
          fg = type_colors[static_cast<std::size_t>(hit->token_type)];
        }
      }
      if (segment <= 0) {
        break;  // no progress — stop (defensive against odd token data)
      }
      main_window->canvas.set_fg_color(fg);
      main_window->canvas.draw_text(
          gutter + static_cast<int>(pos), display_row,
          row.text.substr(pos, static_cast<std::size_t>(segment)));
      pos += static_cast<std::size_t>(segment);
    }

    // Lexical accents on top: keywords BOLD, comments ITALIC — only where
    // no LSP token covers the span (the server wins what it tokenises),
    // and only for after-side rows ('-' shows removed content, left plain
    // — the red tint carries it). Attributes reset per span; the row-end
    // reset below makes the final state uniform.
    if (row.kind != '-' && row.after_number > 0 && lexical_ptr != nullptr) {
      const int file_line = row.after_number - 1;
      if (file_line >= 0 &&
          static_cast<std::size_t>(file_line) < lexical_ptr->size()) {
        for (const lexical_span &span :
             (*lexical_ptr)[static_cast<std::size_t>(file_line)]) {
          if (lexical_overlaps_token(tokens_ptr->data(), tokens_ptr->size(),
                                     file_line, span.start, span.length)) {
            continue;  // an LSP token covers it — the server wins
          }
          if (span.start >= static_cast<int>(row.text.size())) {
            continue;  // entirely past the line's end
          }
          const int length = std::min(
              span.length, static_cast<int>(row.text.size()) - span.start);
          main_window->canvas.set_fg_color(span.is_comment ? theme.comment
                                                           : theme.keyword);
          main_window->canvas.set_text_attributes(
              span.is_comment ? term::text_attribute::ITALIC
                              : term::text_attribute::BOLD);
          main_window->canvas.draw_text(
              gutter + span.start, display_row,
              row.text.substr(static_cast<std::size_t>(span.start),
                              static_cast<std::size_t>(length)));
          main_window->canvas.clear_text_attributes();
          main_window->canvas.set_fg_color(scheme.text_colour);
        }
      }
    }

    // Reset colours after the row.
    main_window->canvas.set_bg_color(scheme.background_colour);
    main_window->canvas.set_fg_color(scheme.text_colour);
    main_window->canvas.clear_text_attributes();
  }

  // The find highlight rides on top of every text layer — a live match is
  // part of the canvas content now, blitted and scrolled like the rest.
  paint_find_match_highlight(set);
}

// The per-session view memory at a selection change (Michael, settled
// 2027-01-01: "only per session" — nothing is persisted). remember stores
// the LEAVING file's place as the gutter's AFTER-file line number at the
// view top: the row there carries it when numbered; a removed row (no
// number of its own) takes the first numbered row at or below it — the
// first number the band actually shows. A view top in a tail of removed
// rows keeps the file's previous memory (no number to store); a deleted
// file has none to begin with.
void remember_file_view_position(review_set &set) {
  if (set.main_window == nullptr || set.drawn_selection_index < 0 ||
      set.drawn_selection_index >= static_cast<int>(set.files.size())) {
    return;  // nothing drawn yet / the old observation is gone
  }
  const review_file &file =
      set.files[static_cast<std::size_t>(set.drawn_selection_index)];
  const std::vector<diff_row> rows =
      compute_display_rows(file.before_lines, file.lines);
  if (rows.empty()) {
    return;
  }
  int view_top = set.main_window->first_visible_row - 1;  // 0-based
  view_top = std::clamp(view_top, 0, static_cast<int>(rows.size()) - 1);
  for (int i = view_top; i < static_cast<int>(rows.size()); ++i) {
    const int number = rows[static_cast<std::size_t>(i)].after_number;
    if (number > 0) {
      set.file_view_memory[state_key_for(set, file.path)] = number;
      return;
    }
  }
}

// The ENTERED file's view: its remembered line number lands band-top
// exactly like a go-to-line request — the same landing floor run_find_
// command and jump_to_diff use (a match near the file end keeps the
// viewport full). A number the content no longer carries (a re-read in
// between) clamps to the nearest numbered row, go-to-line's rule: below
// the first → the first, above the last → the last. No memory yet: the
// top — a first visit never inherits the previous file's scroll offset.
void restore_file_view_position(review_set &set) {
  if (set.main_window == nullptr || set.list_window == nullptr) {
    return;
  }
  const int selected_index = selected_file_index(*set.list_window);
  if (selected_index < 0 ||
      selected_index >= static_cast<int>(set.files.size())) {
    return;
  }
  const review_file &file =
      set.files[static_cast<std::size_t>(selected_index)];
  const auto memory_it =
      set.file_view_memory.find(state_key_for(set, file.path));
  if (memory_it == set.file_view_memory.end()) {
    set.main_window->first_visible_row = 1;  // a first visit opens at the top
    return;
  }
  const std::vector<diff_row> rows =
      compute_display_rows(file.before_lines, file.lines);
  if (rows.empty()) {
    return;  // nothing to land on
  }
  int target = -1;
  int first_numbered = -1;
  int last_numbered = -1;
  for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
    const int number = rows[static_cast<std::size_t>(i)].after_number;
    if (number <= 0) {
      continue;  // a removed row — no gutter number of its own
    }
    if (first_numbered < 0) {
      first_numbered = i;
    }
    last_numbered = i;
    if (target < 0 && number == memory_it->second) {
      target = i;
    }
  }
  if (target < 0) {
    // The remembered number is gone from the content: go-to-line's
    // clamp — below the first numbered row → the first, above the last →
    // the last; nothing numbered at all (a deleted file) → the first row.
    if (first_numbered < 0) {
      target = 0;
    } else if (memory_it->second <
               rows[static_cast<std::size_t>(first_numbered)].after_number) {
      target = first_numbered;
    } else {
      target = last_numbered;
    }
  }
  const int band_rows = set.main_window->viewport_height();
  const int max_first_row = std::max(
      1, static_cast<int>(rows.size()) - std::max(1, band_rows) + 1);
  set.main_window->first_visible_row =
      std::clamp(target + 1, 1, max_first_row);
}

// The selected file's display rows — the text the find searches and the
// main pane shows (context + removed + added, everything visible). Empty
// when nothing is selected or no window exists yet.
std::vector<diff_row> selected_file_display_rows(const review_set &set) {
  if (set.files.empty() || set.list_window == nullptr ||
      set.main_window == nullptr) {
    return {};
  }
  const int selected = selected_file_index(*set.list_window);
  if (selected < 0 || selected >= static_cast<int>(set.files.size())) {
    return {};
  }
  const review_file &file = set.files[static_cast<std::size_t>(selected)];
  return compute_display_rows(file.before_lines, file.lines);
}

// The cell column a byte column starts at on one display row: decoding
// from the row start counts cells (a wide glyph occupies two). A match
// starting mid-code-point is the documented pathological case — the walk
// lands on the glyph containing it.
int cell_column_of(const std::string &text, int byte_column) {
  int cells = 0;
  std::size_t at = 0;
  const std::size_t stop = static_cast<std::size_t>(std::max(0, byte_column));
  while (at < stop && at < text.size()) {
    std::size_t after = at;
    const char32_t code_point = unicode::decode_next(
        reinterpret_cast<const uint8_t *>(text.data()), text.size(), &after);
    cells += unicode::char_width(code_point);
    at = after;
  }
  return cells;
}

// Paint the current match as a reversed-colour span over its display row —
// the cell-level overlay after all text layers (the list highlight's swap
// pattern: colours exchanged per cell, attributes riding along in the
// copy). Stale spans (row or column past the content) are no-ops.
void paint_find_match_highlight(review_set &set) {
  const find_state &find = set.find;
  if (find.match_row < 0 || set.main_window == nullptr) {
    return;  // no live match
  }
  const std::vector<diff_row> rows = selected_file_display_rows(set);
  if (find.match_row >= static_cast<int>(rows.size())) {
    return;
  }
  const diff_row &row = rows[static_cast<std::size_t>(find.match_row)];
  if (find.match_column < 0 || find.match_length <= 0 ||
      static_cast<std::size_t>(find.match_column) >= row.text.size()) {
    return;
  }

  // The gutter width of the selected file (the same number the draw walk
  // used — text starts at that column).
  const int selected = selected_file_index(*set.list_window);
  const review_file &file = set.files[static_cast<std::size_t>(selected)];
  const int gutter = line_number_gutter_width(file);

  // The match's cell span: its start cell, and the cells its own code
  // points occupy (wide glyphs count two).
  const int start_cell = cell_column_of(row.text, find.match_column);
  const std::size_t match_end = std::min(
      row.text.size(),
      static_cast<std::size_t>(find.match_column + find.match_length));
  int span_cells = 0;
  std::size_t pos = static_cast<std::size_t>(find.match_column);
  while (pos < match_end) {
    std::size_t after = pos;
    const char32_t code_point = unicode::decode_next(
        reinterpret_cast<const uint8_t *>(row.text.data()), row.text.size(),
        &after);
    span_cells += unicode::char_width(code_point);
    pos = after;
  }

  // Reverse every cell of the span: read, swap colours, write back.
  for (int i = 0; i < span_cells; ++i) {
    const int column = gutter + start_cell + i;
    if (column >= set.main_window->canvas.width) {
      break;  // past the canvas extent — nothing to reverse there
    }
    term::Cell cell = set.main_window->canvas.get_cell(column, find.match_row);
    std::swap(cell.fg_color, cell.bg_color);
    set.main_window->canvas.set_cell(column, find.match_row, cell);
  }
}

// Open the find field: a regular one-text-line window in the MAIN pane
// (Funky's create_window SIZE = 1 shape — TEDI's find bar), the shared
// text_editor widget pre-filled with the last search string so RETURN
// re-runs it and editing refines it. The bar takes its exact height from
// set_fixed_content_rows (the arming operation); focus moves to it. While
// it is open the app owns the keyboard (field-mode commands first, then
// the widget) — see run_event_loop.
void open_find_field(wm::WindowManager &wm, review_set &set) {
  if (set.find.field_open || set.main_pane == nullptr) {
    return;  // already open (or no main pane to host the bar)
  }
  // Pre-fill with the last search string: RETURN re-runs it unchanged and
  // editing refines it — TEDI's bar keeps its text across searches.
  set.find.field.set_text(set.find.search_text);
  set.find.field.set_cursor_position(
      static_cast<int>(set.find.field.text().size()));
  // A fresh completion session per opening: the corpus belongs to the file
  // selected NOW, and the field's text was just reset — a session carried
  // over would cycle candidates against a prefix that is no longer there.
  set.find.completion_active = false;

  wm::Window &bar = wm.create_window(*set.main_pane, "Find text");
  // The bar's exact height — one text line (Funky's SIZE = 1) — through
  // the arming operation, so the layout re-runs with the request live.
  wm.set_fixed_content_rows(bar, 1);
  set.find_bar_window = &bar;
  bar.on_close = [&set] {
    // The CLOSE button can destroy the bar under the app's feet — the
    // observation nulls and field mode ends (the search string lives on).
    set.find_bar_window = nullptr;
    set.find.field_open = false;
  };
  draw_find_field_canvas(wm, set);
  wm.focus_window(bar);
  set.find.field_open = true;
}

void close_find_field(wm::WindowManager &wm, review_set &set) {
  if (!set.find.field_open) {
    return;
  }
  set.find.field_open = false;
  if (set.find_bar_window != nullptr) {
    // close_window does NOT fire on_close — that notification belongs to
    // the CLOSE-button path — so the app nulls its own observation here.
    wm.close_window(*set.find_bar_window);
    set.find_bar_window = nullptr;
  }
}

// Search the selected file's display rows for the search text (TEDI's
// find without history or pattern syntax). Repeats continue from the last
// match — forwards past its end, backwards before its start; a first
// search scans from the view edge (top forwards, bottom backwards). No
// wrap: at the ends the search reports through the message line and the
// string persists (TEDI-faithful, otedi.fky $search_forwards). Each
// landing scrolls the match into view and redraws the canvas — the
// highlight is cell content now.
void run_find_command(wm::WindowManager &wm, review_set &set, bool forwards) {
  find_state &find = set.find;
  if (!find.has_search_string || find.search_text.empty() ||
      set.main_window == nullptr) {
    return;  // nothing to search for yet / no main window
  }
  const std::vector<diff_row> rows = selected_file_display_rows(set);
  if (rows.empty()) {
    return;
  }

  int start_row = 0;
  if (find.match_row >= 0 && find.match_row < static_cast<int>(rows.size())) {
    // A live match anchors the repeat: past its end / before its start.
    if (forwards) {
      start_row = find.match_row + 1;
    } else {
      start_row = find.match_row - 1;
    }
  } else {
    // First search (or the match went stale with the content): scan from
    // the view edge — the top forwards, one past the bottom backwards.
    const int band_rows = set.main_window->viewport_height();
    if (!forwards) {
      start_row = std::max(0, static_cast<int>(rows.size()) - band_rows);
    }
  }

  // The scan: rows in direction order, first occurrence of the byte
  // substring wins. Byte semantics (documented): a match may start inside
  // a multi-byte glyph — users search text, not stray bytes.
  for (int step = 0; step < static_cast<int>(rows.size()); ++step) {
    const int row_index = forwards ? start_row + step
                                   : start_row - step;
    if (row_index < 0 || row_index >= static_cast<int>(rows.size())) {
      break;  // ran off the far end — the TEDI stop, reported below
    }
    const diff_row &row = rows[static_cast<std::size_t>(row_index)];
    const std::size_t found = row.text.find(find.search_text);
    if (found != std::string::npos) {
      find.match_row = row_index;
      find.match_column = static_cast<int>(found);
      find.match_length = static_cast<int>(find.search_text.size());

      // Scroll the match into view: the band top lands on the match row
      // (clamped into the valid range — the same floor jump_to_diff uses).
      const int band_rows = set.main_window->viewport_height();
      const int max_first_row = std::max(
          1, static_cast<int>(rows.size()) - std::max(1, band_rows) + 1);
      set.main_window->first_visible_row =
          std::clamp(row_index + 1, 1, max_first_row);

      draw_main_content_into_canvas(wm, set);  // highlight rides the redraw
      return;
    }
  }

  // Nothing found in this direction: report and keep the string (the next
  // CTRL_N/CTRL_P still works; ESC-free flow per TEDI).
  wm.show_message(0, 5, "No matching string found");
}

// ---------------------------------------------------------------------------
// Completion in the find field — TEDI's smart_completion (editor.fky:1600-
// 1875) adapted to the bar. The corpus is the selected file's display rows
// in FILE ORDER (no outward spiral — that is the document case's
// cursor-relative ordering; the find field has no corpus cursor). The
// prefix is the identifier run immediately before the cursor
// (match_back_identifier's letter/digit/'_' set, editor.fky:1831 — the
// colon does NOT extend the prefix run); an empty prefix collects every
// corpus word (TEDI's complete_prefix default). Corpus words are runs of
// is_an_identifier_character characters — letter/digit/'_'/':'
// (editor.fky:1874-1875), scanned byte-wise: the identifier set is ASCII,
// so multi-byte sequences simply break runs. TEDI's '::' splitting of
// collected words (add_identifier, editor.fky:1787-1802) is NOT ported —
// namespace completion is a later call; corpus runs stay whole words.
// Session semantics per TEDI: ONE candidate inserts directly without a
// session; many open a session {prefix, candidates, index} and insert the
// first (forwards) or last (backwards). Cycling is BOUNDED — out of range
// at either end the field reverts to the bare prefix and the index stays
// (change_completion's unchanged-info return, editor.fky:1852-1861).
// ---------------------------------------------------------------------------

// The corpus word character: TEDI's is_an_identifier_character.
bool is_completion_word_character(char character) {
  const unsigned char byte = static_cast<unsigned char>(character);
  return std::isalnum(byte) || character == '_' || character == ':';
}

// The prefix-run character: TEDI's match_back_identifier set — the colon
// is NOT in it (editor.fky:1831), even though it extends corpus words.
bool is_completion_prefix_character(char character) {
  const unsigned char byte = static_cast<unsigned char>(character);
  return std::isalnum(byte) || character == '_';
}

// The start offset of the identifier run immediately before the cursor
// (TEDI's match_back_identifier position, editor.fky:1817-1838). The
// widget guarantees the cursor sits within [0, text size].
int completion_run_start_before_cursor(const std::string &text, int cursor) {
  int run_start = cursor;
  while (run_start > 0 &&
         is_completion_prefix_character(
             text[static_cast<std::size_t>(run_start - 1)])) {
    --run_start;
  }
  return run_start;
}

// The corpus words for a completion session (TEDI's collect_words +
// add_word chain, editor.fky:1736-1815, adapted): identifier runs of every
// display row in file order. `seen` is the insert-order set's membership
// half (first-seen order wins, duplicates drop); `candidates` keeps that
// order. The add_word filter: has_prefix(prefix) && word != prefix — a
// word equal to the prefix is never a candidate (the field already holds
// it), which the size check folds in.
void collect_completion_candidates(const std::vector<diff_row> &rows,
                                   const std::string &prefix,
                                   std::vector<std::string> &candidates,
                                   std::set<std::string> &seen) {
  for (const diff_row &row : rows) {
    std::size_t at = 0;
    while (at < row.text.size()) {
      if (!is_completion_word_character(row.text[at])) {
        ++at;
        continue;
      }
      const std::size_t run_start = at;
      while (at < row.text.size() &&
             is_completion_word_character(row.text[at])) {
        ++at;
      }
      const std::string word = row.text.substr(run_start, at - run_start);
      if (word.size() > prefix.size() &&
          std::equal(prefix.begin(), prefix.end(), word.begin()) &&
          seen.insert(word).second) {
        candidates.push_back(word);
      }
    }
  }
}

// Replace the field's prefix run with the candidate (TEDI's
// insert_completion, editor.fky:1696-1698: the run before the cursor is
// replaced by the word), cursor after the inserted word.
void insert_completion_candidate(wm::text_editor &field, int run_start,
                                 const std::string &candidate) {
  const std::string text = field.text();
  const int cursor = field.cursor_position();
  std::string new_text = text.substr(0, static_cast<std::size_t>(run_start));
  new_text += candidate;
  new_text += text.substr(static_cast<std::size_t>(cursor));
  field.set_text(new_text);
  field.set_cursor_position(run_start +
                            static_cast<int>(candidate.size()));
}

void run_field_completion(review_set &set, int direction) {
  find_state &find = set.find;
  const std::string text = find.field.text();
  const int cursor = find.field.cursor_position();
  const int run_start = completion_run_start_before_cursor(text, cursor);
  const std::string prefix =
      text.substr(static_cast<std::size_t>(run_start),
                  static_cast<std::size_t>(cursor - run_start));

  if (find.completion_active) {
    // change_completion (editor.fky:1840-1872): the index steps; in range
    // the candidate replaces the field's content from the prefix-run start
    // (the field IS the line here — the document case's left/right split
    // around the cursor collapses to that); out of range at either end the
    // field reverts to the bare prefix and the session index stays.
    const int stepped = find.completion_index + direction;
    if (stepped < 0 ||
        stepped >= static_cast<int>(find.completion_candidates.size())) {
      find.field.set_text(find.completion_prefix);
      find.field.set_cursor_position(
          static_cast<int>(find.completion_prefix.size()));
      return;
    }
    find.completion_index = stepped;
    insert_completion_candidate(find.field, run_start,
                                find.completion_candidates[stepped]);
    return;
  }

  // start_completion (editor.fky:1616-1702): collect the corpus, then one
  // candidate inserts directly without a session, many open one and insert
  // the first (forwards) or last (backwards), none changes nothing.
  const std::vector<diff_row> rows = selected_file_display_rows(set);
  std::vector<std::string> candidates;
  std::set<std::string> seen;
  collect_completion_candidates(rows, prefix, candidates, seen);
  if (candidates.empty()) {
    return;
  }
  find.completion_active = true;
  find.completion_prefix = prefix;
  find.completion_candidates = std::move(candidates);
  find.completion_index = direction > 0
                             ? 0
                             : static_cast<int>(find.completion_candidates.size()) - 1;
  insert_completion_candidate(find.field, run_start,
                              find.completion_candidates[find.completion_index]);
}

// The field's canvas: the widget's line at the bar's content origin in
// the scheme's colours. The canvas is one row tall (the fixed band's
// content), wide as the viewport; the widget hard-cuts at that width.
void draw_find_field_canvas(wm::WindowManager &wm, review_set &set) {
  if (set.find_bar_window == nullptr) {
    return;
  }
  wm::Window &bar = *set.find_bar_window;
  const wm::colour_scheme &scheme = wm.current_colour_scheme();
  bar.set_content_size(std::max(1, bar.viewport_width()), 1);
  bar.canvas.set_bg_color(scheme.background_colour);
  bar.canvas.set_fg_color(scheme.text_colour);
  bar.canvas.clear_text_attributes();
  bar.canvas.clear();
  set.find.field.render(bar.canvas, 0, 0,
                        std::max(1, bar.viewport_width()));
}

// Open the go-to-line bar: TEDI's GO_TO_BAR shape — a regular one-text-
// line window in the main pane (create_window SIZE = 1), fixed height via
// the arming operation, the shared text_editor widget as content, focus on
// it. The field starts EMPTY (no history — Michael's ruling covers TEDI's
// go_to_history lines too); RETURN fires, ESC cancels.
void open_goto_line_field(wm::WindowManager &wm, review_set &set) {
  if (set.goto_field_open || set.main_pane == nullptr) {
    return;  // already open (or no main pane to host the bar)
  }
  wm::Window &bar = wm.create_window(*set.main_pane, "Go to line");
  wm.set_fixed_content_rows(bar, 1);
  set.goto_bar_window = &bar;
  bar.on_close = [&set] {
    // The CLOSE button can destroy the bar under the app's feet — the
    // observation nulls and the bar mode ends.
    set.goto_bar_window = nullptr;
    set.goto_field_open = false;
  };
  draw_goto_field_canvas(wm, set);
  wm.focus_window(bar);
  set.goto_field_open = true;
}

void close_goto_line_field(wm::WindowManager &wm, review_set &set) {
  if (!set.goto_field_open) {
    return;
  }
  set.goto_field_open = false;
  if (set.goto_bar_window != nullptr) {
    // close_window does NOT fire on_close — the app nulls its own
    // observation here (the find bar's comment carries the rule).
    wm.close_window(*set.goto_bar_window);
    set.goto_bar_window = nullptr;
  }
}

// Jump to the requested line — TEDI's go_to_line (new_tedi editor.fky:
// 2580) adapted to dview's review view. The number is the GUTTER's
// after-file line number: context/added rows carry it, removed rows have
// no number of their own, so a request landing in their range takes the
// next numbered row (deleted file = none numbered → the first row). Out-
// of-range numbers clamp to the first/last numbered row (editor
// convention; TEDI's goto_xy clamps too). Non-numeric input reports
// "Invalid line no.!" — new_tedi's message verbatim; EMPTY input never
// reaches here (the dispatch treats it as a plain close, otedi's rule).
// The landing puts the target at the band top, exactly like a find match.
void run_goto_line_command(wm::WindowManager &wm, review_set &set) {
  const std::string input = set.goto_field.text();
  if (input.empty()) {
    return;  // defensive: the dispatch closes on empty before firing
  }
  bool all_digits = true;
  for (const char ch : input) {
    if (ch < '0' || ch > '9') {
      all_digits = false;
      break;
    }
  }
  if (!all_digits) {
    wm.show_message(0, 5, "Invalid line no.!");
    return;
  }
  const int requested = std::atoi(input.c_str());

  const std::vector<diff_row> rows = selected_file_display_rows(set);
  if (rows.empty() || set.main_window == nullptr) {
    return;
  }

  // The numbered rows and the exact match (if the number exists in the
  // gutter at all).
  int first_numbered = -1;
  int last_numbered = -1;
  int target = -1;
  for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
    const int number = rows[static_cast<std::size_t>(i)].after_number;
    if (number <= 0) {
      continue;  // a removed row — no gutter number of its own
    }
    if (first_numbered < 0) {
      first_numbered = i;
    }
    last_numbered = i;
    if (target < 0 && number == requested) {
      target = i;
    }
  }
  if (target < 0) {
    // Out of range: clamp to the nearest numbered row (editor convention).
    if (first_numbered < 0) {
      target = 0;  // nothing numbered (a deleted file) — the first row
    } else if (requested < rows[static_cast<std::size_t>(first_numbered)]
                                             .after_number) {
      target = first_numbered;
    } else {
      target = last_numbered;
    }
  }

  // Land band-top on the target — the same clamp floor run_find_command
  // uses (a match near the file end keeps the viewport full).
  const int band_rows = set.main_window->viewport_height();
  const int max_first_row = std::max(
      1, static_cast<int>(rows.size()) - std::max(1, band_rows) + 1);
  set.main_window->first_visible_row =
      std::clamp(target + 1, 1, max_first_row);
}

// The go-to bar's canvas: the widget's line at the bar's content origin
// in the scheme's colours — the find field's drawing, bar for bar.
void draw_goto_field_canvas(wm::WindowManager &wm, review_set &set) {
  if (set.goto_bar_window == nullptr) {
    return;
  }
  wm::Window &bar = *set.goto_bar_window;
  const wm::colour_scheme &scheme = wm.current_colour_scheme();
  bar.set_content_size(std::max(1, bar.viewport_width()), 1);
  bar.canvas.set_bg_color(scheme.background_colour);
  bar.canvas.set_fg_color(scheme.text_colour);
  bar.canvas.clear_text_attributes();
  bar.canvas.clear();
  set.goto_field.render(bar.canvas, 0, 0, std::max(1, bar.viewport_width()));
}

void paint_pane_chrome(term::Terminal &terminal,
                       const wm::WindowManager &wm, review_set &set) {
  // The viewport-pinned chrome the content canvases cannot carry: it
  // references the band's RIGHT EDGE, which moves with scrollbars and
  // resizes, so it paints app-side AFTER the WM's blit (the blit would
  // overwrite canvas cells at those columns) and rides update_screen's
  // second Terminal::update() diff in the same frame — identical content
  // erased by the band clear and repainted here, one write burst.
  //
  // The pane separator is NOT here: it moved into the WM (settled
  // 2026-12-31 — borders are the bottom-most layer together with window
  // contents; menus and dialog boxes may overdraw them). An app-side rule
  // painted after wm.update() landed ABOVE menu popups and dialogs — the
  // ordering bug that settled the move. The WM carves a 1-cell gutter at
  // every split boundary and paints the rule along it, in its own pass,
  // between the bands and the overlays.
  const wm::colour_scheme &scheme = wm.current_colour_scheme();

  // The change-overview bar (tkdiff-style): every display row maps into
  // one of the band's rows as bar cells — 1:1 top-aligned when the file
  // fits the viewport, proportionally compressed when it does not. Cells
  // draw as half-block GLYPHS in the diff tints (foreground colour): full
  // blocks for solid regions, upper/lower halves where a region enters or
  // leaves a cell — change boundaries taper instead of stepping. Added
  // wins the colour when both kinds touch a cell; context cells stay
  // blank, so the track IS the changes. Position stays the WM scrollbar's
  // job — this bar answers "where and how densely do changes sit", not
  // "where am I". The track paints OPAQUELY (scheme background) over the
  // bar columns: the content canvas now spans the full width, so the bar
  // must cover what scrolls under it — the settled look keeps its blank
  // track with glyphs marking the changes.
  wm::Window *main_window = set.main_window;
  if (set.files.empty() || set.list_window == nullptr ||
      main_window == nullptr ||
      main_window->size_state == wm::window_size_state::MINIMIZED) {
    return;
  }
  const int selected_index = selected_file_index(*set.list_window);
  if (selected_index < 0 ||
      selected_index >= static_cast<int>(set.files.size())) {
    return;
  }
  const review_file &file = set.files[static_cast<std::size_t>(selected_index)];
  const std::vector<diff_row> rows =
      compute_display_rows(file.before_lines, file.lines);
  const int band_rows = main_window->viewport_height();
  const int row_count = static_cast<int>(rows.size());
  if (row_count <= 0 || band_rows <= 0) {
    return;
  }

  // Per-cell accumulation in bar coordinates: display row r occupies
  // [r*B/R, (r+1)*B/R); a changed row contributes its overlap length and
  // overlap centre to the cell(s) it touches. Coverage decides the glyph
  // (>= 3/4 full, else the half whose side holds the mass).
  std::vector<double> coverage(static_cast<std::size_t>(band_rows), 0.0);
  std::vector<double> center(static_cast<std::size_t>(band_rows), 0.0);
  std::vector<char> cell_kind(static_cast<std::size_t>(band_rows), ' ');
  if (row_count <= band_rows) {
    // Fits: exact 1:1 mapping — row r owns cell r, fully covered. The bar
    // cells then align with the text rows beside them.
    for (int r = 0; r < row_count; ++r) {
      const char kind = rows[static_cast<std::size_t>(r)].kind;
      if (kind == ' ') {
        continue;
      }
      std::size_t idx = static_cast<std::size_t>(r);
      coverage[idx] = 1.0;
      center[idx] = 0.5;
      cell_kind[idx] = kind;
    }
  } else {
    // Compressed: the fractional overlap walk below.
    for (int r = 0; r < row_count; ++r) {
      const char kind = rows[static_cast<std::size_t>(r)].kind;
      if (kind == ' ') {
        continue;
      }
      // The row's bar-space interval, in fixed-point units of 1/64 cell.
      const long long lo =
          static_cast<long long>(r) * band_rows * 64 / row_count;
      const long long hi =
          static_cast<long long>(r + 1) * band_rows * 64 / row_count;
      for (long long cell_base = (lo / 64) * 64; cell_base < hi;
           cell_base += 64) {
        const int cell = static_cast<int>(cell_base / 64);
        if (cell >= band_rows) {
          break;
        }
        // Overlap of [lo, hi) with this cell's [cell_base, cell_base+64).
        const long long overlap =
            std::min(hi, cell_base + 64) - std::max(lo, cell_base);
        if (overlap <= 0) {
          continue;
        }
        // Overlap centre within the cell, in cell fractions.
        const long long o_lo = std::max(lo, cell_base) - cell_base;
        const long long o_hi = std::min(hi, cell_base + 64) - cell_base;
        const double part = static_cast<double>(overlap) / 64.0;
        const double centre =
            (static_cast<double>(o_lo) + static_cast<double>(o_hi)) / 2.0 /
            64.0;
        std::size_t idx = static_cast<std::size_t>(cell);
        // Running weighted centre: fold this row's mass into the cell's.
        center[idx] = (center[idx] * (coverage[idx]) + centre * part) /
                      (coverage[idx] + part);
        coverage[idx] += part;
        if (cell_kind[idx] != '+') {
          cell_kind[idx] = kind;  // added wins
        }
      }
    }
  }

  const diff_colors colors = diff_colors_for(scheme);
  const int bar_x =
      main_window->x + main_window->viewport_width() - OVERVIEW_BAR_WIDTH;
  // The opaque track: dark grey over the bar columns, all band rows —
  // covering whatever content scrolls under it. Michael's request
  // (settled 2026-12-31): the track had NO background colour of its own
  // (it painted scheme.background_colour, blending into the content), so
  // the bar read as loose glyphs instead of a strip. The palette's
  // DARK_GREY gives it a visible identity in every scheme; the diff-tint
  // glyphs stay legible on it (pale tints on the light scheme, muted
  // darks carry the dark schemes' marks).
  terminal.set_bg_color(term::DARK_GREY);
  terminal.set_fg_color(scheme.text_colour);
  terminal.clear_text_attributes();
  for (int row = 0; row < band_rows; ++row) {
    terminal.draw_text(
        bar_x, main_window->y + 1 + row,
        std::string(static_cast<std::size_t>(OVERVIEW_BAR_WIDTH), ' '));
  }
  // The glyphs on top (foreground = the diff tint).
  for (int b = 0; b < band_rows; ++b) {
    std::size_t idx = static_cast<std::size_t>(b);
    if (cell_kind[idx] == ' ') {
      continue;
    }
    char32_t glyph = BAR_FULL_BLOCK;
    if (coverage[idx] < 0.75) {
      glyph = (center[idx] < 0.5) ? BAR_UPPER_HALF : BAR_LOWER_HALF;
    }
    terminal.set_fg_color(cell_kind[idx] == '+' ? colors.added_bg
                                                : colors.removed_bg);
    terminal.draw_text(
        bar_x, main_window->y + 1 + b,
        std::u32string(static_cast<std::size_t>(OVERVIEW_BAR_WIDTH), glyph));
  }
  terminal.set_fg_color(scheme.text_colour);
}

void add_dview_menus(io::IoObject &io, wm::WindowManager &wm,
                     review_set &set) {
  // The menu bar: File > Quit, Review > navigation (n/p), Help > About.
  wm.add_menu("File", {{"Quit application (ctrl-q)",
                        [&io] { io.exit(EXIT_SUCCESS); }}});
  wm.add_menu(
      "Review",
      {{"Next change (n)", [&set] { jump_selected_file_to_diff(set, 1); }},
       {"Previous change (p)",
        [&set] { jump_selected_file_to_diff(set, -1); }},
       {"Find (ctrl-f)", [&wm, &set] { open_find_field(wm, set); }},
       {"Go to line (ctrl-g)",
        [&wm, &set] { open_goto_line_field(wm, set); }}});
  wm.add_menu("Help", {{"About", [&wm] {
                          wm.open_dialog(wm::Dialog{
                              "About",
                              {"dview 0.1", "the review application",
                               "the fkcpp-tools project",
                               std::vector<wm::dialog_push_button>{
                                   {"Ok", '\0', nullptr}}}});
                        }}});
}

void update_screen(io::IoObject &io, term::Terminal &terminal,
                   wm::WindowManager &wm, review_set &set) {
  // The canvas redraw hooks (window-canvas concept Step 2): the canvases
  // are drawn on CONTENT change only — everything else between passes is
  // static. Selection moves (the cursor IS the selection) redraw the main
  // canvas and move the list highlight; a band-geometry change redraws
  // the list (its ellipsis clip width derives from the viewport). The WM's
  // update then clears + blits + paints chrome and returns the diff.
  const int selected_index =
      set.list_window != nullptr ? selected_file_index(*set.list_window) : -1;
  const int commit_index = set.commit_window != nullptr
                               ? selected_target_index(*set.commit_window)
                               : -1;
  if (commit_index >= 0 && commit_index != set.drawn_commit_index &&
      commit_index < static_cast<int>(set.targets.size())) {
    // Target switch (Michael's commit list): remember the leaving file's
    // place under the OLD target key first, load the new target's files,
    // reset the file cursor, drop the find match (a match belongs to
    // content, not to the string — the string itself lives on), then put
    // the entered file back where its own key left it.
    remember_file_view_position(set);
    set.selected_target = commit_index;
    load_files_for_target(set);
    set.find.match_row = -1;
    if (set.list_window != nullptr) {
      if (set.files.empty()) {
        set.list_window->cursor_row.reset();
      } else {
        set.list_window->cursor_row = 1;
      }
    }
    set.drawn_commit_index = commit_index;
    draw_commit_list_into_canvas(wm, set);  // the highlight moved
    draw_main_content_into_canvas(wm, set);  // updates drawn_selection_index
    restore_file_view_position(set);  // the entered file's own place
    draw_file_list_into_canvas(wm, set);
  } else if (selected_index != set.drawn_selection_index) {
    remember_file_view_position(set);  // the leaving file's place, first
    draw_main_content_into_canvas(wm, set);  // updates drawn_selection_index
    restore_file_view_position(set);  // the entered file's own place
    draw_file_list_into_canvas(wm, set);     // the highlight moved
  }
  if (set.list_window != nullptr &&
      set.list_window->viewport_width() != set.drawn_list_band_width) {
    draw_file_list_into_canvas(wm, set);
  }
  if (set.commit_window != nullptr &&
      set.commit_window->viewport_width() != set.drawn_commit_band_width) {
    draw_commit_list_into_canvas(wm, set);
  }
  // The input bars' canvases follow the viewport width while open (a
  // resize re-clips the widget's line; typing redraws at its key site).
  if (set.find.field_open) {
    draw_find_field_canvas(wm, set);
  }
  if (set.goto_field_open) {
    draw_goto_field_canvas(wm, set);
  }

  std::string output = wm.update();

  // The viewport-pinned chrome (separator rule + overview bar) paints
  // AFTER the blit — it references the band's right edge, which the blit
  // would otherwise overwrite at those columns. The second Terminal::
  // update() diffs the chrome cells into the SAME frame: the pass's first
  // diff carries the band clear's erase of those columns, this one their
  // repaint — identical content, one write burst, no visible flicker.
  // (Idle costs nothing: update_screen runs per event batch only. The
  // churn is a few columns × band rows per active pass — strictly less
  // than the old model's full per-pass band redraw.)
  paint_pane_chrome(terminal, wm, set);
  output += terminal.update();

  if (!output.empty()) {
    io.write(output);
  }
}

void run_event_loop(io::IoObject &io, term::Terminal &terminal,
                    wm::WindowManager &wm, review_set &set) {
  for (;;) {
    try {
      auto events = io.get_events();  // may terminate the process from inside
      io.handle_events(events);       // runs the read->key transform in place

      for (auto &event : events) {
        if ((set.find.field_open || set.goto_field_open) &&
            event->type == io::key_event_type) {
          // Input-bar mode: the app owns the keyboard while a bar is open
          // (TEDI's bar windows) — commands dispatch FIRST from that bar's
          // table, then the widget takes the rest; every other key is
          // swallowed. Mouse events still route to the WM below. The two
          // bars never open at once, so one branch serves both.
          const bool find_bar = set.find.field_open;
          const term::KeyEvent *key_event = downcast<term::KeyEvent>(event);
          const auto &bindings =
              find_bar ? FIELD_MODE_BINDINGS : GO_TO_LINE_FIELD_BINDINGS;
          wm::text_editor &field =
              find_bar ? set.find.field : set.goto_field;
          switch (command_for_key(bindings, key_event->code)) {
            case app_command::FIND_START_FORWARDS:
            case app_command::FIND_START_BACKWARDS: {
              // otedi's empty-bar rule (:3258): RETURN on an empty line
              // just closes the bar — no search fires, the old string
              // lives on for the cycling keys.
              if (set.find.field.text().empty()) {
                close_find_field(wm, set);
                break;
              }
              // A NEW string resets the match anchor: the old match
              // belongs to the OLD string, and keeping it would start the
              // scan past it — skipping every earlier occurrence of the
              // new one (self-review 2027-01-01, finding 1). Same-string
              // repeats keep their anchor; that is what cycling is for.
              if (set.find.field.text() != set.find.search_text) {
                set.find.match_row = -1;
                set.find.match_column = -1;
                set.find.match_length = 0;
              }
              set.find.search_text = set.find.field.text();
              set.find.has_search_string = true;
              const bool forwards =
                  key_event->code != term::KC::CTRL_P;  // RETURN/CTRL_N fwd
              close_find_field(wm, set);  // the bar closes when it fires
              run_find_command(wm, set, forwards);
              break;
            }
            case app_command::GO_TO_LINE_JUMP: {
              // otedi's rule for the go-to bar too: an empty line just
              // closes; a number jumps (invalid reports inside).
              if (set.goto_field.text().empty()) {
                close_goto_line_field(wm, set);
                break;
              }
              close_goto_line_field(wm, set);  // the bar closes when it fires
              run_goto_line_command(wm, set);
              break;
            }
            case app_command::FIND_COMPLETE:
            case app_command::FIND_UNCOMPLETE: {
              // TAB/SHIFT-TAB complete from the reviewed text (increment
              // B). Only the find bar's table binds them — line numbers do
              // not complete — so this arm is reachable with find_bar true
              // by construction of the table selection above.
              run_field_completion(set,
                                   key_event->code == term::KC::TABULATOR
                                       ? 1
                                       : -1);
              draw_find_field_canvas(wm, set);  // the line follows the word
              break;
            }
            case app_command::CANCEL_INPUT_BAR:
              if (find_bar) {
                close_find_field(wm, set);  // ESC cancels; string lives on
              } else {
                close_goto_line_field(wm, set);
              }
              break;
            default:
              if (field.apply_key(*key_event)) {
                if (find_bar) {
                  draw_find_field_canvas(wm, set);  // the line follows typing
                } else {
                  draw_goto_field_canvas(wm, set);
                }
              }
              break;
          }
          continue;
        }
        if (wm.handle_event(*event)) {
          continue;  // WM business: dialog grab, menus, buttons, navigation
                     // (arrow keys move the FOCUSED window's cursor — for
                     // the list that IS the selection, and check_contents
                     // scroll-follows it inside update())
        }
        if (event->type != io::key_event_type) {
          continue;
        }
        const term::KeyEvent *key_event = downcast<term::KeyEvent>(event);
        // Normal mode: the command table dispatches — the golden rule's
        // payoff; redefining keys never touches this code.
        switch (command_for_key(NORMAL_MODE_BINDINGS, key_event->code)) {
          case app_command::QUIT:
            io.exit(EXIT_SUCCESS);  // request only: the loop keeps pumping
            break;
          case app_command::NEXT_CHANGE:
            jump_selected_file_to_diff(set, 1);  // next change block
            break;
          case app_command::PREV_CHANGE:
            jump_selected_file_to_diff(set, -1);  // previous change block
            break;
          case app_command::FIND_OPEN:
            open_find_field(wm, set);
            break;
          case app_command::GO_TO_LINE_OPEN:
            open_goto_line_field(wm, set);
            break;
          case app_command::FIND_NEXT:
            run_find_command(wm, set, true);
            break;
          case app_command::FIND_PREVIOUS:
            run_find_command(wm, set, false);
            break;
          case app_command::WINDOW_NEXT:
            // Michael's proposal (2027-01-01): TAB/SHIFT-TAB switch windows
            // — the WM's complete circle through all windows in layout
            // order. Bars and dialogs keep their keys (the bar branch ran
            // first; the modal grab consumed TAB above), so this arm only
            // sees plain desktop navigation.
            wm.focus_next_window();
            break;
          case app_command::WINDOW_PREVIOUS:
            wm.focus_previous_window();
            break;
          default:
            break;  // unbound keys pass through (none today)
        }
      }

      update_screen(io, terminal, wm, set);
    } catch (const std::exception &e) {
      // Funky exit_on_error pattern: the loop is NOT left — request orderly
      // termination with the error text and keep pumping.
      io.exit(EXIT_FAILURE, e.what());
    }
  }
}

}  // namespace