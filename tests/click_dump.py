#!/usr/bin/env python3
"""Fullwidth-aware PTY screen dump + click test for dview.

Reconstructs the terminal grid treating East-Asian Wide/Fullwidth glyphs as
2 cells (the device semantics), then optionally injects an SGR mouse click
and dumps the resulting screen. Usage:
  click_dump.py <dir> [wire_x wire_y]   # no click coords = paint only
"""
import fcntl, os, pty, select, struct, sys, termios, time
import unicodedata

ROWS, COLS = 30, 100


def char_width(ch):
    if unicodedata.east_asian_width(ch) in ("W", "F"):
        return 2
    return 1


class Screen:
    def __init__(self):
        self.grid = [[" "] * COLS for _ in range(ROWS)]
        self.row = self.col = 0
        self.pending = ""

    def feed(self, data: bytes):
        text = self.pending + data.decode("utf-8", "replace")
        self.pending = ""
        i = 0
        while i < len(text):
            ch = text[i]
            if ch == "\x1b":
                consumed = self._try_escape(text, i)
                if consumed == 0:
                    self.pending = text[i:]
                    break
                i += consumed
                continue
            if ch == "\r":
                self.col = 0
            elif ch == "\n":
                self.row = min(self.row + 1, ROWS - 1)
            elif ch == "\x08":
                self.col = max(0, self.col - 1)
            else:
                w = char_width(ch)
                if self.row < ROWS and self.col < COLS:
                    self.grid[self.row][self.col] = ch
                    # wide glyph: mark the continuation cell
                    if w == 2 and self.col + 1 < COLS:
                        self.grid[self.row][self.col + 1] = ""
                self.col += w
                if self.col >= COLS:
                    self.col = COLS - 1
            i += 1

    def _try_escape(self, text, i):
        if i + 1 < len(text) and text[i + 1] == "[":
            j = i + 2
            while j < len(text) and not ("@" <= text[j] <= "~"):
                j += 1
            if j >= len(text):
                return 0
            params, final = text[i + 2:j], text[j]
            if final in ("H", "f"):
                p = params.split(";") if params else []
                self.row = int(p[0]) - 1 if len(p) > 0 and p[0] else 0
                self.col = int(p[1]) - 1 if len(p) > 1 and p[1] else 0
            elif final == "A":
                self.row = max(0, self.row - int(params or 1))
            elif final == "B":
                self.row = min(ROWS - 1, self.row + int(params or 1))
            elif final == "C":
                self.col = min(COLS - 1, self.col + int(params or 1))
            elif final == "D":
                self.col = max(0, self.col - int(params or 1))
            elif final == "J":
                if params in ("", "0", "2"):
                    for r in range(ROWS):
                        self.grid[r] = [" "] * COLS
            elif final == "K":
                if params in ("", "0"):
                    for c in range(self.col, COLS):
                        self.grid[self.row][c] = " "
                elif params == "1":
                    for c in range(0, self.col + 1):
                        self.grid[self.row][c] = " "
                else:
                    self.grid[self.row] = [" "] * COLS
            return j + 1 - i
        return 0

    def line(self, r):
        return "".join(c if c != "" else " " for c in self.grid[r]).rstrip()


def main():
    target = sys.argv[1]
    click = (int(sys.argv[2]), int(sys.argv[3])) if len(sys.argv) > 3 else None
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        os.chdir(target)
        os.execv("/home/euclid/.local/bin/dview", ["dview"])
        os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))

    screen = Screen()

    def drain(seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            r, _, _ = select.select([master], [], [], 0.05)
            if r:
                try:
                    d = os.read(master, 65536)
                    if not d:
                        return
                    screen.feed(d)
                except OSError:
                    return

    drain(2.0)
    if click:
        x, y = click
        os.write(master, f"\x1b[<0;{x};{y}M".encode())
        time.sleep(0.3)
        drain(0.6)
        os.write(master, f"\x1b[<0;{x};{y}m".encode())
        time.sleep(0.2)
        drain(0.6)

    for r in range(ROWS):
        print(f"{r:2d}|{screen.line(r)}")
    os.write(master, b"\x11")  # ctrl-q
    time.sleep(0.4)
    try:
        os.kill(pid, 9)
        os.waitpid(pid, 0)
    except Exception:
        pass


if __name__ == "__main__":
    main()