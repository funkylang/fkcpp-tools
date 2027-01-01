#!/usr/bin/env python3
"""Diff-table cap verification (self-review 2027-01-01, finding 3).

Past DIFF_TABLE_CELL_CAP the LCS walk degrades to the common
prefix/suffix trim: O(n+m), no table. This probe builds a repo whose
committed pair exceeds the cap (6000x6000 lines = 36M cells > 25M) with
a middle-only change, and asserts:

- dview opens and paints FAST (the trim, not the table — the pre-fix
  build allocates a ~144 MB table per paint call and stalls);
- peak RSS stays small (no DP table);
- the change is reachable and renders: n lands the block top (the
  removed run), and the added run's content carries the marker.

Run from tests/.
"""
import fcntl
import os
import pty
import random
import re
import select
import struct
import subprocess
import tempfile
import termios
import time

ROWS, COLS = 30, 100
DVIEW = "/home/euclid/workspace/fkcpp-tools/repo/bin/dview"
LINE_COUNT = 6000          # 6001^2 = 36M cells > the 25M cap
CHANGED_FROM, CHANGED_TO = 3000, 3100   # 0-based middle-only change


def make_fixture():
    d = tempfile.mkdtemp(prefix="dview_diffcap_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    rng = random.Random(7)
    lines = [f"line {i} content {rng.randint(0, 9999)}"
             for i in range(LINE_COUNT)]
    with open(os.path.join(d, "big.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    git("add", ".")
    git("commit", "-qm", "base")
    for i in range(CHANGED_FROM, CHANGED_TO):
        lines[i] += " CHANGED"
    with open(os.path.join(d, "big.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    git("add", ".")
    git("commit", "-qm", "middle changed")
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

    from click_dump import Screen
    screen = Screen()

    peak_rss = 0
    first_content_at = None

    def drain(seconds):
        nonlocal peak_rss, first_content_at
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
                if first_content_at is None and b"line 1 content" in data:
                    first_content_at = time.time() - START
                screen.feed(data)
            try:
                with open(f"/proc/{pid}/statm") as statm:
                    peak_rss = max(peak_rss,
                                   int(statm.read().split()[1]) * 4096)
            except (FileNotFoundError, ProcessLookupError):
                return

    failures = []

    def check(condition, label):
        print(("ok   " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    START = time.time()
    drain(8.0)
    check(first_content_at is not None and first_content_at < 5.0,
          f"the over-cap file's first content arrives fast "
          f"({first_content_at:.1f}s — the trim path, not the DP table)")
    check(peak_rss < 60 * 1024 * 1024,
          f"peak RSS stays small ({peak_rss / 1e6:.0f} MB — no table; "
          "the cap-disabled build's DP table pushes this past the line "
          "even when the machine absorbs it)")

    def rows():
        return [screen.line(r) for r in range(ROWS)]

    # The change block: n lands its top (the removed run's first line).
    os.write(master, b"n")
    drain(1.5)
    check(any("line 3000 content" in row for row in rows()),
          "n lands the change block's top (the removed run)")

    # The added run: go-to its middle — the marker text must render.
    os.write(master, b"\x1b[<0;61;15M")
    drain(0.2)
    os.write(master, b"\x1b[<0;61;15m")
    drain(0.4)
    os.write(master, b"\x07")          # CTRL_G — the go-to bar
    drain(0.4)
    os.write(master, b"3050")
    drain(0.3)
    os.write(master, b"\r")
    drain(1.5)
    check(any("CHANGED" in row for row in rows()),
          "the added run's content carries its marker (the trim's + block)")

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
    print("VERDICT: PASS — the over-cap diff degrades to the trim and "
          "stays reviewable")


if __name__ == "__main__":
    main()