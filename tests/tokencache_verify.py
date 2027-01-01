#!/usr/bin/env python3
"""Per-target semantic-token-cache verification (self-review 2027-01-01).

The token cache keys by (target selector, path): the same file under two
commits is two different contents, and a bare-path key paints the FIRST
commit's tokens over the second's lines.

Fixture: HEAD~1 has `int alpha_one` on line 1. HEAD prepends a comment
line (shifting everything down one) AND renames the function to
`beta_two`. clangd paints the function-definition name with its
`function` token (verified empirically: teal 0x008080; keywords and
comments get no tokens from clangd). Startup selects HEAD (clean tree):
`beta_two` must be teal on line 2. SHIFT-TAB + DOWN steps to HEAD~1:
`alpha_one` must be teal on line 1 — under bare-path keys the parent view
reuses HEAD's cache, whose token sits at line 2 col 4, landing the teal
on the parent's `return` line instead and leaving `alpha_one` plain.

Run from tests/ (imports bar_verify's color-tracking emulator).
Optional DVIEW_BIN env var overrides the binary path."""
import fcntl
import os
import pty
import select
import struct
import subprocess
import tempfile
import termios
import time

from bar_verify import COLS, ROWS, ColorScreen

DVIEW = os.environ.get(
    "DVIEW_BIN",
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bin",
                 "dview"))

FUNCTION_TEAL = (0, 128, 128)  # theme.function — clangd's function token


def make_fixture():
    """HEAD~1: alpha_one on line 1. HEAD: a prepended comment line plus a
    rename to beta_two — the token LINE SHIFTS between the targets."""
    d = tempfile.mkdtemp(prefix="dview_tokencache_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "f.cpp"), "w") as f:
        f.write("int alpha_one(void) {\n"
                "    return 1;\n"
                "}\n")
    git("add", ".")
    git("commit", "-qm", "add f.cpp")
    with open(os.path.join(d, "f.cpp"), "w") as f:
        f.write("// leading comment line\n"
                "int beta_two(void) {\n"
                "    return 2;\n"
                "}\n")
    git("add", ".")
    git("commit", "-qm", "prepend comment + rename")
    return d


def teal_row_text(screen, needle):
    """The text of the row where `needle` appears in function-teal fg.

    Content rows start at screen row 2 (row 0 = menu bar, row 1 = window
    title bars); the first display row can therefore sit at row 2."""
    for r in range(2, ROWS):
        line = "".join(screen.char[r])
        if needle not in line:
            continue
        # Is the needle's cell range teal?
        start = line.index(needle)
        span = screen.fg[r][start:start + len(needle)]
        if any(fg == FUNCTION_TEAL for fg in span):
            return r, line.strip()
    return None, None


def main():
    fixture = make_fixture()
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ,
                    struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        # The packaged config tier dispatches .cpp to clangd — the same
        # server the pre-config path used; the user tier stays untouched.
        os.environ["DVIEW_PACKAGED_LANGUAGES_DIR"] = os.path.join(
            os.path.dirname(os.path.abspath(__file__)), "..", "config")
        os.environ.pop("DVIEW_LANGUAGES_DIR", None)
        os.chdir(fixture)
        os.execv(DVIEW, ["dview"])
        os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ,
                struct.pack("HHHH", ROWS, COLS, 0, 0))

    screen = ColorScreen()
    failures = []

    def check(condition, label):
        print(("ok   " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    def drain(seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.05)
            if r:
                try:
                    data = os.read(master, 65536)
                except OSError:
                    return
                if not data:
                    return
                screen.feed(data)

    drain(3.0)  # startup: HEAD selected (clean tree)
    row, text = teal_row_text(screen, "beta_two")
    check(row is not None,
          "HEAD's own function name carries clangd's function token")
    if row is not None:
        gutter_number = "".join(screen.char[row][26:28]).strip()
        check(gutter_number == "2",
              f"the teal lands on the line the gutter numbers 2 "
              f"(found number {gutter_number!r})")

    # Step to HEAD~1: SHIFT-TAB focuses the commit window, DOWN loads
    # the parent target.
    os.write(master, b"\x1b[Z")
    drain(0.4)
    os.write(master, b"\x1b[B")
    drain(2.0)
    row, text = teal_row_text(screen, "alpha_one")
    check(row is not None,
          "the parent target shows ITS OWN function name in teal — the "
          "cache key carries the target, not the bare path")
    if row is not None:
        gutter_number = "".join(screen.char[row][26:28]).strip()
        check(gutter_number == "1",
              f"the parent's teal lands on gutter line 1, NOT one line "
              f"off (found {gutter_number!r}) — HEAD's cached token line "
              f"does not leak into the parent's view")

    os.write(master, b"\x11")
    time.sleep(0.4)
    try:
        os.close(master)
        os.waitpid(pid, 0)
    except OSError:
        pass

    print()
    if failures:
        print(f"{len(failures)} check(s) FAILED")
        raise SystemExit(1)
    print("VERDICT: PASS — the semantic-token cache follows the selected "
          "target")


if __name__ == "__main__":
    main()