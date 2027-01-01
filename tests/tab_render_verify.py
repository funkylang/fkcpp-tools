#!/usr/bin/env python3
"""Tab-content rendering pin (Michael's Makefile report).

A raw TAB byte on the wire desynchronizes fkcpp's one-cell-one-column diff
model (the terminal expands it, the model counts one), so follow-on
renderings clear at shifted columns and stale characters survive. dview
normalizes content at load: tabs expand to spaces at DISPLAY_TAB_STOP=8,
relative to the line start.

Pinned here:
1. WIRE INVARIANT — no raw 0x09 byte ever appears in any frame.
2. Leading-tab recipe lines render as gutter + 8-space indentation.
3. Mid-line tabs expand at their own stops ("mid\\there\\ttwo" ->
   "mid" + 5 spaces + "here" + 4 spaces + "two").
4. FOLLOW-ON RENDERING is clean: after a repaint cycle (selection away
   and back), the main pane's content area matches frame 1 cell for
   cell — no stale characters where space belongs.

Run from tests/. Optional DVIEW_BIN env var overrides the binary path."""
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


def make_fixture():
    """A repo with a Makefile (leading-tab recipes) and a mid-line tab
    file. 'Makefile' sorts first — the startup selection."""
    d = tempfile.mkdtemp(prefix="dview_tabrender_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "Makefile"), "w") as f:
        f.write("all: build\n"
                "\n"
                "build:\n"
                "\tgcc -o app main.c utils.c\n"
                "\tgcc -c extra.c\n"
                "\n"
                "clean:\n"
                "\trm -f app *.o\n")
    with open(os.path.join(d, "tabs.txt"), "w") as f:
        f.write("mid\there\ttwo\n")
    git("add", ".")
    git("commit", "-qm", "tab fixtures")
    return d


def main():
    fixture = make_fixture()
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ,
                    struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        os.chdir(fixture)
        os.execv(DVIEW, ["dview"])
        os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ,
                struct.pack("HHHH", ROWS, COLS, 0, 0))

    screen = ColorScreen()
    wire = bytearray()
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
                wire.extend(data)
                screen.feed(data)

    def row_text(r):
        return "".join(screen.char[r])

    def find_row(needle):
        for r in range(2, ROWS):
            if needle in row_text(r):
                return r
        return None

    drain(3.0)  # startup: Makefile selected (alphabetically first)

    # 1+2. The recipe line: gutter digit, then the tab expanded to 8 spaces.
    recipe_row = find_row("gcc -o app main.c utils.c")
    check(recipe_row is not None, "the recipe line renders")
    if recipe_row is not None:
        text = row_text(recipe_row)
        idx = text.index("gcc -o app")
        gap = text[:idx]
        check("│" in gap, "the pane divider is present on the recipe row")
        tail = gap.split("│")[-1]
        check(tail == "4" + " " * 9,
              f"gutter digit + space + 8-space tab expansion "
              f"(got {tail!r})")

    # Frame 1 snapshot of the content area for the follow-on comparison.
    frame1 = [row_text(r) for r in range(2, ROWS)]

    # Repaint cycle: selection away (DOWN -> tabs.txt) and back (UP).
    os.write(master, b"\x1b[B")
    drain(1.5)
    # 3. Mid-line expansion on the second file.
    mid_row = find_row("mid")
    check(mid_row is not None, "the mid-line tab file renders")
    if mid_row is not None:
        line = row_text(mid_row)
        start = line.index("mid")
        # Expansion rule: tab at column 3 -> stop 8 (5 spaces); "here"
        # ends at column 12 -> next stop 16 (4 spaces).
        expected = "mid" + " " * 5 + "here" + " " * 4 + "two"
        rendered = line[start:start + len(expected)]
        check(rendered == expected,
              f"mid-line tabs expand at their own stops "
              f"(got {rendered!r})")

    os.write(master, b"\x1b[A")
    drain(2.0)  # back on the Makefile: full repaint of the tab content
    frame2 = [row_text(r) for r in range(2, ROWS)]
    check(frame1 == frame2,
          "follow-on rendering matches frame 1 cell for cell — no stale "
          "characters where space belongs")

    # 4. The wire invariant across every frame of the run.
    check(b"\x09" not in bytes(wire),
          "no raw TAB byte ever reached the wire")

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
        return 1
    print("VERDICT: PASS — tabs normalize at load; every rendering is clean")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())