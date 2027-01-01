#!/usr/bin/env python3
"""Per-target highlight-cache verification (self-review 2027-01-01).

The lexical-span and semantic-token caches key by (target selector,
path): the same file under two commits is two different contents, and a
bare-path key paints the FIRST commit's spans over the second's lines.

Fixture: HEAD~1 carries `// one` inside the function; HEAD moves the
comment outside (`// trailing comment line`) and renames the function.
Startup selects HEAD (clean tree); SHIFT-TAB + DOWN steps to HEAD~1.
The italic runs must follow each target's OWN content — under bare-path
keys the second view reuses the first's spans and shows none (the span
lines no longer match) or the wrong ones.

Run from tests/ (imports lex_verify's attribute-tracking emulator).
"""
import fcntl
import os
import pty
import select
import struct
import subprocess
import tempfile
import termios
import time

from lex_verify import AttrScreen

ROWS, COLS = 30, 100
DVIEW = "/home/euclid/workspace/fkcpp-tools/repo/bin/dview"


def make_fixture():
    """A repo with two commits touching f.cpp's comment placement."""
    d = tempfile.mkdtemp(prefix="dview_tokencache_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "f.cpp"), "w") as f:
        f.write("int alpha_one(void) {\n"
                "    return 1;  // one\n"
                "}\n")
    git("add", ".")
    git("commit", "-qm", "add f.cpp")
    with open(os.path.join(d, "f.cpp"), "w") as f:
        f.write("int alpha_two(void) {\n"
                "    return 2;\n"
                "}\n"
                "// trailing comment line\n")
    git("add", ".")
    git("commit", "-qm", "rename + comment")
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

    screen = AttrScreen()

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

    def italics():
        return [(row, text.strip()) for row, text in screen.runs(3, ROWS, 2)]

    failures = []

    def check(condition, label):
        print(("ok   " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    drain(2.5)  # startup: HEAD selected (clean tree)
    head_italics = italics()
    check(any("trailing comment" in text for _, text in head_italics),
          "HEAD's own comment carries the italic accent")

    # Step to HEAD~1: SHIFT-TAB focuses the commit window, DOWN loads
    # the parent target.
    os.write(master, b"\x1b[Z")
    drain(0.4)
    os.write(master, b"\x1b[B")
    drain(1.5)
    parent_italics = italics()
    check(any("// one" in text for _, text in parent_italics),
          "the parent target shows ITS OWN comment italic — the cache "
          "key carries the target, not the bare path")
    check(not any("trailing comment" in text for _, text in parent_italics),
          "HEAD's comment span does NOT leak into the parent's view")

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
    print("VERDICT: PASS — the highlight caches follow the selected target")


if __name__ == "__main__":
    main()