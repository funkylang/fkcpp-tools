# fkcpp-tools

Terminal viewers and review tools built on the [fkcpp](../fkcpp) C++
libraries (semantic POSIX wrappers, an event-driven io object, and a
terminal + window-manager layer with canvas-based windows). Everything
here runs locally: no cloud services, no telemetry, no network access
beyond what a tool's own language servers need.

## The tools

### dview — a change-set review tool

`dview [PATH]` reviews a git repository's changes: the left pane stacks
a COMMIT list (HEAD's ancestry, plus a `worktree` entry when the tree
has uncommitted changes) over the FILE list of the selected target; the
main pane shows the selected file's diff — removed lines on red, added
lines on green — with line numbers, a change-overview bar mapping every
change of the whole file, find/go-to bars, per-session view memory, and
semantic highlighting from language servers (see
[docs/language-config.md](docs/language-config.md)). The tool is
read-only: reviewed files are never modified, and no state is persisted.

Full guide: [docs/dview-usage.md](docs/dview-usage.md).

### text_viewer — a plain text viewer

`text_viewer FILE...` opens one window per file (TEDI-shaped: title-bar
buttons, scrollbars on overflow, F6 line-number toggle, ctrl-r reload).
No editing — reading only.

## Building

Requirements: a C++23 compiler (gcc 13+ or clang), make, and the fkcpp
repository checked out as a sibling (`../../fkcpp/repo` by default —
override with `FKCPP_REPO=...`). fkcpp must be built first (its
`build/` provides the shared libraries and generated headers).

```sh
make            # builds bin/dview and bin/text_viewer
make install    # optional: binaries + language configs to /usr/local
```

## Tests

The regression battery lives in `tests/` — PTY-driven probes that run
the real binaries and assert on the reconstructed screen. Run them from
that directory; each probe exits nonzero on any failed check:

```sh
cd tests
python3 pty_probe.py initial     # text_viewer scenario (see its usage)
python3 help_verify.py           # dview help dialog
python3 find_verify.py           # dview find / go-to / completion
# ... one probe per feature; `ls tests/` lists them all
```