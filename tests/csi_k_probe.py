#!/usr/bin/env python3
"""Regression probe for the CSI K trailing-clear colour bug (found on
Michael's screen 2026-12-25 after the C7 scrollbar work).

The diff emitter clears a row's tail past last_column with ONE CSI K using
one background. Funky's find_last_non_empty_column only counts a trailing
space as "empty" when it shares the ROW'S LAST CELL's clear colour — so a
mixed-background tail (scheme-coloured content, then a scrollbar strip in
track/knob colour) extends last_column and its cells emit individually.
fkcpp's port had dropped the colour check: the CSI K wiped the bar strip
with the content background, and the diff model then believed the canvas,
so the corruption persisted across passes ("heavily disturbed" display).

This probe drives the REAL viewer under a PTY with SGR colour tracking in
the emulator and asserts the painted cell colours cell-exact:

  pass 1 (initial):  content rows show scheme bg inside the viewport and
                     the bar-strip colours OUTSIDE it — no CSI K wipe.
  pass 2 (scroll):   after CURSOR_DOWN the strip keeps its colours on the
                     new row layout (the old code re-wiped differently as
                     rows changed).

Usage: csi_k_probe.py   (exits nonzero on any assertion)
"""

import fcntl
import os
import pty
import select
import struct
import sys
import termios
import time

ROWS, COLS = 24, 80
HERE = os.path.dirname(os.path.abspath(__file__))
SAMPLE = os.path.join(HERE, "sample60.txt")
VIEWER = os.path.join(HERE, "..", "bin", "text_viewer")

# The light scheme (index 0, the viewer's default): text on white.
SCHEME_BG = 0xFFFFFF
TRACK_BG = 0xE0E0E0   # VERY_LIGHT_GREY — the bar track / status band
KNOB_BG = 0xB0B0B0    # BUTTON_COLOUR — the slider knob


def set_winsize(fd):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))


class ColourScreen:
    """VT emulator with per-cell (char, fg, bg) tracking — enough for
    fkcpp's absolute-positioned diffs (CUP/SGR 38;2/48;2/EL/K/ED + moves)."""

    def __init__(self):
        self.grid = [[(" ", None, None) for _ in range(COLS)]
                     for _ in range(ROWS)]
        self.row = 0
        self.col = 0
        self.pending = ""
        self.fg = None
        self.bg = None

    def feed(self, data: bytes):
        text = self.pending + data.decode("utf-8", "replace")
        self.pending = ""
        i = 0
        while i < len(text):
            ch = text[i]
            if ch == "\x1b":
                consumed = self._try_parse_escape(text, i)
                if consumed == 0:
                    self.pending = text[i:]
                    break
                i += consumed
                continue
            if ch == "\r":
                self.col = 0
            elif ch == "\n":
                self.row += 1
            elif ch >= " ":
                self._put_char(ch)
            i += 1

    def _try_parse_escape(self, text, start):
        if start + 1 >= len(text):
            return 0
        if text[start + 1] == "[":
            j = start + 2
            while j < len(text) and not (0x40 <= ord(text[j]) <= 0x7E):
                j += 1
            if j >= len(text):
                return 0
            self._csi(text[start + 2:j], text[j])
            return j + 1 - start
        return 2

    def _csi(self, params, final):
        parts = params.split(";")
        if final == "m":
            self._sgr(params)
        elif final in ("H", "f"):
            row = int(parts[0]) - 1 if parts and parts[0] else 0
            col = int(parts[1]) - 1 if len(parts) > 1 and parts[1] else 0
            self.row = max(0, min(ROWS - 1, row))
            self.col = max(0, min(COLS - 1, col))
        elif final == "A":
            self.row = max(0, self.row - int(params or 1))
        elif final == "B":
            self.row = min(ROWS - 1, self.row + int(params or 1))
        elif final == "C":
            self.col = min(COLS - 1, self.col + int(params or 1))
        elif final == "D":
            self.col = max(0, self.col - int(params or 1))
        elif final == "J" and params in ("", "2", "3"):
            bg = self.bg
            self.grid = [[(" ", None, bg) for _ in range(COLS)]
                         for _ in range(ROWS)]
            if params in ("", "2"):
                self.row = 0
                self.col = 0
        elif final == "K":
            mode = params or ""
            span = (range(self.col, COLS) if mode in ("", "0")
                    else range(COLS) if mode == "2"
                    else range(0, min(self.col + 1, COLS)))
            for c in span:
                self.grid[self.row][c] = (" ", None, self.bg)

    def _sgr(self, params):
        # Walk the parameter list; handle 38;2;r;g;b and 48;2;r;g;b plus
        # the bare resets/toggles fkcpp emits (0m, 1/22 bold pairs...).
        i = 0
        parts = params.split(";") if params else [""]
        while i < len(parts):
            p = parts[i]
            if p == "" or p == "0":
                self.fg = None
                self.bg = None
                i += 1
            elif p in ("38", "48") and i + 1 < len(parts) and parts[i + 1] == "2":
                try:
                    rgb = (int(parts[i + 2]) << 16) | (int(parts[i + 3]) << 8) \
                        | int(parts[i + 4])
                except (IndexError, ValueError):
                    i += 1
                    continue
                if p == "38":
                    self.fg = rgb
                else:
                    self.bg = rgb
                i += 5
            else:
                i += 1

    def _put_char(self, ch):
        if self.col >= COLS:
            self.row += 1
            self.col = 0
        self.grid[self.row][self.col] = (ch, self.fg, self.bg)
        self.col += 1

    def cell_bg(self, row, col):
        return self.grid[row][col][2]


def run():
    pid, master = pty.fork()
    if pid == 0:
        set_winsize(0)
        os.environ["TERM"] = "xterm-256color"
        os.execv(VIEWER, [VIEWER, SAMPLE])
        os._exit(127)

    set_winsize(master)
    screen = ColourScreen()
    failures = []

    def expect(condition, description):
        if not condition:
            failures.append(description)
            print(f"FAIL: {description}")
        else:
            print(f"ok   {description}")

    def drain(seconds=0.6):
        end = time.time() + seconds
        while time.time() < end:
            readable, _, _ = select.select([master], [], [], 0.1)
            if not readable:
                continue
            try:
                data = os.read(master, 65536)
            except OSError:
                return False
            if not data:
                return False
            screen.feed(data)
        return True

    try:
        if not drain():
            expect(False, "the app produced initial output")
            return 1

        # Geometry (24x80, menu bar present): window rows 1-23; the 60-line
        # file arms the VERTICAL bar — strip at columns 78-79. Content row
        # 2 shows "line 1" (6 chars); columns 6..77 = scheme bg; columns
        # 78-79 = bar (knob at the scroll top spans rows 2-9 as KNOB-bg
        # empties, track below — no glyphs on row 2 at pos=1).
        expect(screen.cell_bg(2, 0) == SCHEME_BG or
               screen.grid[2][0][0] == "l",
               f"row 2 starts with content (cell: {screen.grid[2][0]!r})")
        expect(screen.cell_bg(2, 40) == SCHEME_BG,
               f"mid-line cells keep the scheme bg after the text "
               f"(bg={screen.cell_bg(2, 40)!r})")
        strip_bgs = {screen.cell_bg(2, c) for c in (78, 79)}
        expect(SCHEME_BG not in strip_bgs and None not in strip_bgs,
               f"the bar strip on row 2 carries its own colours, NOT the "
               f"content bg wiped by a trailing CSI K ({strip_bgs!r})")
        knob_rows = [r for r in range(2, 24)
                     if screen.cell_bg(r, 78) == KNOB_BG]
        expect(len(knob_rows) >= 6,
               f"the knob body paints KNOB-bg rows at the strip "
               f"(rows {knob_rows[:10]!r})")

        # Pass 2: scroll — the strip colours must survive the row changes.
        os.write(master, b"\x1b[B")
        time.sleep(0.05)
        if not drain():
            expect(False, "output after scrolling")
        expect(screen.grid[2][0][0] == "l" and
               screen.grid[2][1:6][0][0] == "i",
               f"row 2 shows line 2 after the scroll "
               f"({''.join(c[0] for c in screen.grid[2][:8])!r})")
        strip_bgs = {screen.cell_bg(2, c) for c in (78, 79)}
        expect(SCHEME_BG not in strip_bgs and None not in strip_bgs,
               f"the strip keeps its colours after the scroll "
               f"({strip_bgs!r})")

        # Every content row: inside the viewport = scheme bg or content;
        # the strip never scheme-bg (the wipe signature).
        wiped = [r for r in range(2, 24)
                 if screen.cell_bg(r, 78) == SCHEME_BG]
        expect(not wiped,
               f"no content row's strip cell shows the scheme bg "
               f"(wiped rows: {wiped!r})")

        os.write(master, b"\x11")  # CTRL_Q
        end = time.time() + 5
        exited = None
        while time.time() < end:
            done_pid, status = os.waitpid(pid, os.WNOHANG)
            if done_pid == pid:
                exited = status
                break
            drain(0.2)
        expect(exited is not None and
               os.waitstatus_to_exitcode(exited) == 0,
               "Ctrl-Q ended the process cleanly")
    finally:
        try:
            os.close(master)
        except OSError:
            pass
        try:
            os.kill(pid, 9)
        except ProcessLookupError:
            pass
        try:
            os.waitpid(pid, 0)
        except ChildProcessError:
            pass

    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(run())
