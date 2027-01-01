# dview — usage guide

`dview [PATH]` reviews a git repository's changes. PATH is the repo
root (default: the current directory). The tool is read-only — reviewed
files are never modified, and nothing is persisted between sessions.

## The layout

Three windows in two panes:

- **Commits** (left, top) — HEAD's ancestry, newest first. When the
  working tree has changes since the last commit, a `worktree` entry
  sits at the top and is selected at startup; otherwise HEAD is. Moving
  the cursor loads that target's file list: a commit shows its diff
  against its parent (merge commits list nothing in this version), the
  worktree entry shows the pending changes.
- **Files** (left, bottom) — the files of the selected target, as git
  reports them. The cursor is the selection.
- **Main pane** (right) — the selected file's diff: context lines
  plain, removed lines on red, added/changed lines on green (tints adapt
  to the color scheme). Line numbers come from the after-file. A narrow
  bar at the pane's right edge maps every change of the whole file at a
  glance — one mark per change location, density visible without
  scrolling. Syntax colors come from language servers (see
  [language-config.md](language-config.md)); a file whose language has
  no configured server renders plain.

Each window remembers its own scroll position per session: leaving a
file and returning lands you where you were; the first visit opens at
the top.

## Keys

Commands are named operations; the key maps are data (rebinding them is
a planned user-configuration step). Current bindings:

### Normal mode

| Key          | Action                                      |
|--------------|---------------------------------------------|
| `n` / `p`    | next / previous change block                |
| `ctrl-f`     | open the find bar                           |
| `ctrl-n` / `ctrl-p` | repeat the last search forwards / backwards |
| `ctrl-g`     | open the go-to-line bar                     |
| `TAB` / `shift-TAB` | cycle the windows (a complete circle: commits, files, document) |
| `ctrl-q`     | quit                                        |

### Find bar

| Key          | Action                                      |
|--------------|---------------------------------------------|
| type + `RETURN` or `ctrl-n` | search forwards from the bar's text |
| `ctrl-p`     | search backwards                            |
| `TAB` / `shift-TAB` | complete from the reviewed text (identifier words of the file, in file order; cycling is bounded) |
| `ESC`        | cancel — the bar closes, the string lives on |

The bar closes when a search fires, so results are never covered. The
search string survives closure: `ctrl-n`/`ctrl-p` repeat it with zero UI.
No wrap-around: at either end the tool reports "no match" through the
message line. There is no search history — the corpus is the text
itself.

### Go-to-line bar

| Key          | Action                                      |
|--------------|---------------------------------------------|
| type a number + `RETURN` | jump to that after-file line (clamped into range) |
| `ESC`        | cancel                                      |

### Mouse

Clicks select rows in the lists and act on title-bar buttons; every
window carries the fullwidth `＋ － Ｘ` set (minimize, maximize, close).
The menu bar (File, Review, Help) mirrors the keyboard commands and
carries Help > Usage & keys — an in-app summary of everything above.

## Content handling

- **Tabs** expand to spaces at tab stop 8 when a file loads, relative to
  the line's own start — what you see is exactly what the diff walk,
  search and completion operate on. (A raw tab byte would desynchronize
  terminal rendering; viewers normalize at load.)
- **CRLF** files render clean (trailing carriage returns stripped).
- Diff rows are computed from an LCS alignment; very large before/after
  pairs degrade to a bounded prefix/suffix trim instead of allocating an
  unbounded table.

## Limits worth knowing

- Merge commits list no files (the version reads `git show` without
  `-m`/`--cc`).
- The tool reviews what git reports: renames appear as git reports them;
  binary files are not diffed for display.
- Nothing is written anywhere: no sidecar state, no caches on disk, no
  history files. Per-session memory dies with the process.