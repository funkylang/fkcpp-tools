#!/usr/bin/env python3
"""Raw-wire verification of dview's change-overview bar.

Runs dview under a PTY, records the raw escape stream, replays it through
a minimal color-aware emulator (CUP/moves/SGR/ED/EL + chars), and reports
which cells in the main pane's right edge carry the diff tints as GLYPH
FOREGROUND colours (the settled half-block rendering):
  pale red  (255,192,192) = removed-region block
  pale green (192,255,192) = added-region block
The fixture /tmp/multiblock has 3 replacement blocks + 1 pure deletion,
so the bar must show green marks AND at least one red mark.
"""
import fcntl
import os
import pty
import select
import struct
import sys
import termios
import time

ROWS, COLS = 30, 100
RED_FG = (255, 192, 192)
GREEN_FG = (192, 255, 192)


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


def main():
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        os.chdir("/tmp/multiblock")
        os.execv("/home/euclid/workspace/fkcpp-tools/repo/bin/dview", ["dview"])
        os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))

    screen = ColorScreen()
    deadline = time.time() + 3.0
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

    # Report tinted cells in the main pane's right-edge band (cols 90+).
    # The settled bar rendering (half-block glyphs, settled 2026-12-26)
    # carries the diff tints as FOREGROUND over a blank track — the old
    # BG-tint check predates the glyph change and can never match it.
    red_cells = [(r, c) for r in range(ROWS) for c in range(90, COLS)
                 if screen.fg[r][c] == RED_FG]
    green_cells = [(r, c) for r in range(ROWS) for c in range(90, COLS)
                   if screen.fg[r][c] == GREEN_FG]

    # Bar columns: main pane right edge minus scrollbar (2) minus bar (2).
    # Report distinct ROWS carrying tints at cols >= 94 (bar zone) and the
    # full right-edge picture.
    bar_rows_red = sorted({r for r, c in red_cells if c >= 94})
    bar_rows_green = sorted({r for r, c in green_cells if c >= 94})
    print("red glyph rows (cols>=94):", bar_rows_red)
    print("green glyph rows (cols>=94):", bar_rows_green)
    print("total red cells (cols>=90):", len(red_cells),
          " green:", len(green_cells))

    os.write(master, b"\x11")  # ctrl-q
    time.sleep(0.5)
    try:
        os.close(master)
        os.waitpid(pid, 0)
    except OSError:
        pass

    ok = bar_rows_red and bar_rows_green
    print("VERDICT:", "PASS — bar shows both red and green blocks" if ok
          else "FAIL — missing red or green bar cells")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())