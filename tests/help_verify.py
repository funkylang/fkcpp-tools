#!/usr/bin/env python3
"""Help-dialog pin for dview (the help function, 2027-01-01).

Help > Usage & keys opens a modal dialog carrying the workflow and every
built-in binding; ESC closes it without residue. The probe also guards
the About item — the Help menu's list was restructured to carry both,
and About must keep working.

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
    d = tempfile.mkdtemp(prefix="dview_help_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "f.cpp"), "w") as f:
        f.write("int main(void) {\n    return 0;\n}\n")
    git("add", ".")
    git("commit", "-qm", "initial")
    return d


def grid_text(screen):
    return "\n".join("".join(screen.char[r]) for r in range(ROWS))


def main():
    fixture = make_fixture()
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ,
                    struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        os.environ.pop("DVIEW_PACKAGED_LANGUAGES_DIR", None)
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

    def send(keys):
        os.write(master, keys)

    drain(3.0)  # startup

    # 1. ALT+H opens the Help popup; both items must be listed.
    send(b"\x1bh")
    drain(0.8)
    text = grid_text(screen)
    check("Usage & keys" in text, "the Help popup lists Usage & keys")
    check("About" in text, "the Help popup still lists About")

    # 2. 'u' fires the Usage & keys item; the dialog carries the content.
    send(b"u")
    drain(1.0)
    text = grid_text(screen)
    check("READ-ONLY:" in text,
          "the help dialog shows the read-only promise")
    check("n / p" in text and "ctrl-q" in text and "ctrl-g" in text,
          "the help dialog lists the built-in keys")
    check("worktree" in text,
          "the help dialog explains the commit list's worktree entry")

    # 3. ESC closes the modal without residue (settled: ESC cancels any
    # dialog).
    send(b"\x1b")
    drain(1.0)
    text = grid_text(screen)
    check("READ-ONLY:" not in text,
          "ESC closed the help dialog without residue")

    # 4. About still fires from the restructured menu list.
    send(b"\x1bh")
    drain(0.8)
    send(b"a")
    drain(1.0)
    text = grid_text(screen)
    check("dview 0.1" in text, "the About dialog still opens and shows")
    send(b"\x1b")
    drain(1.0)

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
    print("VERDICT: PASS — the help function opens, carries the content, "
          "and closes cleanly; About unaffected")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())