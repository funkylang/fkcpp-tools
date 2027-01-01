#!/usr/bin/env python3
"""Acceptance pin for Michael's ruling (settled 2026-12-31):

    For terminal width >= 116 a text-width 80 character line should have
    no need for a horizontal scroll bar.

Runs dview under a PTY at COLS=116 against a fixture that reproduces the
complaint on the OLD layout: a file with > 1000 lines (line-number gutter
5) whose lines are exactly 80 characters — content_width = 5 + 80 = 85,
which overflows the old main-pane viewport (84 after the vertical-bar
reservation) and summoned the horizontal scrollbar. Asserts on the NEW
layout:

  1. no horizontal-slider glyph track on the main band's bottom row, and
  2. a known context line's full 80 characters are visible on screen
     (not clipped at the viewport edge, not covered by the overview
     bar's opaque track).

The emulator is bar_verify.py's ColorScreen (CUP/moves/SGR/ED/EL + chars).
Exit nonzero on any assertion failure.
"""
import fcntl
import os
import pty
import select
import struct
import subprocess
import sys
import termios
import time

ROWS, COLS = 30, 116
DVIEW = "/home/euclid/workspace/fkcpp-tools/repo/bin/dview"
FIXTURE = "/tmp/width80_fixture"
LINE_WIDTH = 80
FILE_LINES = 1200  # > 1000 -> gutter 5; forces the old-layout overflow
# The list pane is 24 wide + 1 WM gutter -> the main band starts at 25.
MAIN_X = 25


class ColorScreen:
    def __init__(self):
        self.bg = [[None] * COLS for _ in range(ROWS)]
        self.fg = [[None] * COLS for _ in range(ROWS)]
        self.char = [[" "] * COLS for _ in range(ROWS)]
        self.row = 0
        self.col = 0
        self.cur_bg = None
        self.cur_fg = None
        self.pending = ""

    def feed(self, data: bytes):
        text = self.pending + data.decode("utf-8", "replace")
        self.pending = ""
        i = 0
        while i < len(text):
            ch = text[i]
            if ch == "\x1b":
                consumed = self._escape(text, i)
                if consumed == 0:
                    self.pending = text[i:]
                    break
                i += consumed
                continue
            if ch == "\r":
                self.col = 0
            elif ch == "\n":
                self.row = min(ROWS - 1, self.row + 1)
            elif ch == "\x08":
                self.col = max(0, self.col - 1)
            elif ch >= " ":
                self._put(ch)
            i += 1

    def _put(self, ch):
        if self.row < ROWS and self.col < COLS:
            self.char[self.row][self.col] = ch
            self.bg[self.row][self.col] = self.cur_bg
            self.fg[self.row][self.col] = self.cur_fg
        self.col = min(COLS - 1, self.col + 1)

    def _escape(self, text, start):
        if start + 1 >= len(text):
            return 0
        if text[start + 1] != "[":
            return 2  # non-CSI escape: skip the next char (conservative)
        j = start + 2
        while j < len(text) and not (0x40 <= ord(text[j]) <= 0x7E):
            j += 1
        if j >= len(text):
            return 0  # incomplete
        params, final = text[start + 2 : j], text[j]
        self._csi(params, final)
        return j + 1 - start

    def _csi(self, params, final):
        nums = [int(p) for p in params.split(";") if p.isdigit()]
        if final in ("H", "f"):
            self.row = (nums[0] - 1) if len(nums) > 0 and nums[0] else 0
            self.col = (nums[1] - 1) if len(nums) > 1 and nums[1] else 0
        elif final == "A":
            self.row = max(0, self.row - (nums[0] if nums else 1))
        elif final == "B":
            self.row = min(ROWS - 1, self.row + (nums[0] if nums else 1))
        elif final == "C":
            self.col = min(COLS - 1, self.col + (nums[0] if nums else 1))
        elif final == "D":
            self.col = max(0, self.col - (nums[0] if nums else 1))
        elif final == "J" and params in ("", "2"):
            for r in range(ROWS):
                for c in range(COLS):
                    self.char[r][c] = " "
                    self.bg[r][c] = None
                    self.fg[r][c] = None
            if params == "2":
                self.row = self.col = 0
        elif final == "K":
            mode = nums[0] if nums else 0
            span = (range(self.col, COLS) if mode == 0
                    else range(COLS) if mode == 2
                    else range(0, min(self.col + 1, COLS)))
            for c in span:
                self.char[self.row][c] = " "
                self.bg[self.row][c] = None
                self.fg[self.row][c] = None
        elif final == "m":
            self._sgr(params)

    def _sgr(self, params_raw):
        parts = params_raw.split(";") if params_raw else ["0"]
        i = 0
        while i < len(parts):
            p = parts[i]
            if p == "" or p == "0":
                self.cur_bg = None
                self.cur_fg = None
            elif p == "48" and i + 2 < len(parts) and parts[i + 1] == "2":
                try:
                    self.cur_bg = (int(parts[i + 2]), int(parts[i + 3]),
                                   int(parts[i + 4]))
                except (IndexError, ValueError):
                    pass
                i += 4
            elif p == "38" and i + 2 < len(parts) and parts[i + 1] == "2":
                try:
                    self.cur_fg = (int(parts[i + 2]), int(parts[i + 3]),
                                   int(parts[i + 4]))
                except (IndexError, ValueError):
                    pass
                i += 4
            elif p == "49":
                self.cur_bg = None
            elif p == "39":
                self.cur_fg = None
            i += 1


def fixture_line(n):
    """One exactly-80-character line: 'NNNN ' + dots (+ marker for 500)."""
    prefix = f"{n:04d} "
    fill_width = LINE_WIDTH - len(prefix) - (1 if n == 500 else 0)
    return prefix + "." * fill_width + ("X" if n == 500 else "")


def build_fixture():
    """A git repo with one modified file: 1200 lines of exactly 80 chars.

    The edit swaps one dot for '#' mid-line, keeping the width at 80 — a
    real pending change (one '-'/'+' row pair) without perturbing the
    geometry the assertion checks.
    """
    subprocess.run(["rm", "-rf", FIXTURE], check=True)
    os.makedirs(FIXTURE)

    def run(*args):
        subprocess.run(args, check=True, capture_output=True, cwd=FIXTURE)

    run("git", "init", "-q")
    run("git", "config", "user.email", "test@example.com")
    run("git", "config", "user.name", "Test")

    path = os.path.join(FIXTURE, "wide.txt")
    with open(path, "w") as handle:
        handle.write("\n".join(fixture_line(n)
                               for n in range(1, FILE_LINES + 1)) + "\n")
    run("git", "add", ".")
    run("git", "commit", "-qm", "initial")

    with open(path) as handle:
        lines = handle.read().splitlines()
    edited = list(lines[499])
    edited[40] = "#"  # one dot -> '#': width unchanged, content changed
    lines[499] = "".join(edited)
    with open(path, "w") as handle:
        handle.write("\n".join(lines) + "\n")


def main():
    build_fixture()
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS,
                                                       0, 0))
        os.environ["TERM"] = "xterm-256color"
        os.chdir(FIXTURE)
        os.execv(DVIEW, ["dview"])
        os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS,
                                                        0, 0))

    screen = ColorScreen()
    deadline = time.time() + 4.0
    while time.time() < deadline:
        readable, _, _ = select.select([master], [], [], 0.1)
        if readable:
            try:
                data = os.read(master, 65536)
                if not data:
                    break
                screen.feed(data)
            except OSError:
                break

    failures = []

    # Assertion 1: no horizontal-slider track anywhere in the main pane.
    # The WM's h-slider paints its track as EMPTY cells in VERY_LIGHT_GREY
    # (0xE0E0E0) and its knob body in KNOB colour (0xB0B0B0) — glyphs only
    # at the knob's two edge columns (slider.cpp). So the signature is a
    # long horizontal run of those background colours across the band;
    # the overview bar (scheme background) and the vertical slider (2 cols
    # wide) can never reach the threshold.
    track_bgs = {(0xE0, 0xE0, 0xE0), (0xB0, 0xB0, 0xB0)}
    for r in range(ROWS):
        slider_cells = [c for c in range(MAIN_X, COLS)
                        if screen.bg[r][c] in track_bgs]
        if len(slider_cells) > 30:
            failures.append(
                f"horizontal scrollbar track on row {r}: "
                f"{len(slider_cells)} cells in slider colours")

    # Assertion 2: a known context line's full 80 characters are visible.
    # Line 3 renders at the view top (the view opens at row 1); its text
    # sits at MAIN_X + gutter (5 for a 1200-line file). Search every row
    # for the exact 80-char string — clipped or bar-covered lines fail.
    needle = fixture_line(3)
    found = any("".join(screen.char[r][c:c + LINE_WIDTH]) == needle
                for r in range(ROWS)
                for c in range(MAIN_X, COLS - LINE_WIDTH + 1))
    if not found:
        # Report what the top content rows actually hold, for diagnosis.
        sample = ["".join(screen.char[r][MAIN_X:MAIN_X + 90]).rstrip()
                  for r in range(2, 6)]
        failures.append("line 3's full 80 chars not found on screen; "
                        f"rows 2-5 from MAIN_X: {sample}")

    os.write(master, b"\x11")  # ctrl-q
    time.sleep(0.5)
    try:
        os.close(master)
        os.waitpid(pid, 0)
    except OSError:
        pass

    for failure in failures:
        print("FAIL:", failure)
    if failures:
        print(f"VERDICT: FAIL — {len(failures)} assertion(s) failed")
        return 1
    print("ok   no horizontal scrollbar on the main band at COLS=116")
    print("ok   a full 80-character line is visible without scrolling")
    print("VERDICT: PASS — ruling holds at terminal width 116")
    return 0


if __name__ == "__main__":
    sys.exit(main())
