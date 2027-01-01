#!/usr/bin/env python3
"""Negative pin: dview carries NO app-side lexical highlighting.

The lexical pass (bold keywords / italic comments) was removed — dview's
only highlight source is the language server's semantic tokens, which
carry foreground colours and no text attributes. This probe asserts the
absence: zero BOLD runs and zero ITALIC runs in the content area, while
the file's own text still renders (so the pin cannot pass vacuously on a
blank screen).

Run from tests/. Optional DVIEW_BIN env var overrides the binary path
(used for mutation-verification against a pre-removal build)."""
import fcntl
import os
import pty
import select
import struct
import subprocess
import tempfile
import termios
import time

# AttrScreen below is also imported by tokencache_verify — keep it.

ROWS, COLS = 30, 100
DVIEW = os.environ.get(
    "DVIEW_BIN",
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bin",
                 "dview"))


class AttrScreen:
    def __init__(self):
        self.char = [[" "] * COLS for _ in range(ROWS)]
        self.attrs = [[0] * COLS for _ in range(ROWS)]  # bitmask: 1=bold 2=italic
        self.row = 0
        self.col = 0
        self.bold = False
        self.italic = False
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
            elif ch >= " ":
                self._put(ch)
            i += 1

    def _attr(self):
        a = 0
        if self.bold:
            a |= 1
        if self.italic:
            a |= 2
        return a

    def _put(self, ch):
        if self.row < ROWS and self.col < COLS:
            self.char[self.row][self.col] = ch
            self.attrs[self.row][self.col] = self._attr()
        self.col += 1

    def _escape(self, text, start):
        if start + 1 >= len(text):
            return 0
        if text[start + 1] != "[":
            return 2
        j = start + 2
        while j < len(text) and not (0x40 <= ord(text[j]) <= 0x7E):
            j += 1
        if j >= len(text):
            return 0
        self._csi(text[start + 2 : j], text[j])
        return j + 1 - start

    def _csi(self, params, final):
        nums = [int(p) for p in params.split(";") if p.isdigit()]
        if final in ("H", "f"):
            self.row = (nums[0] - 1) if nums and nums[0] else 0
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
                    self.attrs[r][c] = 0
        elif final == "K":
            mode = nums[0] if nums else 0
            span = (range(self.col, COLS) if mode == 0
                    else range(COLS) if mode == 2
                    else range(0, min(self.col + 1, COLS)))
            for c in span:
                self.char[self.row][c] = " "
                self.attrs[self.row][c] = 0
        elif final == "m":
            self._sgr(params)

    def _sgr(self, params_raw):
        parts = params_raw.split(";") if params_raw else ["0"]
        i = 0
        while i < len(parts):
            p = parts[i] if parts[i] else "0"
            if p == "0":
                self.bold = self.italic = False
            elif p == "1":
                self.bold = True
            elif p == "22":
                self.bold = False
            elif p == "3":
                self.italic = True
            elif p == "23":
                self.italic = False
            i += 1

    def runs(self, row_min, row_max, bit):
        """Collect same-attribute runs per content row as (row, text)."""
        out = []
        for r in range(row_min, min(row_max, ROWS)):
            run = ""
            run_attrs = 0
            for c in range(COLS):
                a = self.attrs[r][c] & bit
                ch = self.char[r][c]
                if a == run_attrs and run_attrs != 0:
                    run += ch
                else:
                    if run_attrs & bit and run.strip():
                        out.append((r, run))
                    run = ch if a else ""
                    run_attrs = a
            if run_attrs & bit and run.strip():
                out.append((r, run))
        return out


def make_fixture():
    """A repo whose single commit carries keywords and a comment."""
    d = tempfile.mkdtemp(prefix="dview_lex_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "f.cpp"), "w") as f:
        f.write("int main(void) {\n"
                "    for (int i = 0; i < 3; ++i) {\n"
                "        if (i == 1) {\n"
                "            return i;  // the marker comment\n"
                "        }\n"
                "    }\n"
                "    return 0;\n"
                "}\n")
    git("add", ".")
    git("commit", "-qm", "add f.cpp")
    return d


def main():
    fixture = make_fixture()
    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ,
                    struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        # The packaged config tier runs clangd on the fixture: semantic
        # tokens flow as foreground colours while the pin demands ZERO
        # text attributes — the negative pin gets stronger, not weaker.
        os.environ["DVIEW_PACKAGED_LANGUAGES_DIR"] = os.path.join(
            os.path.dirname(os.path.abspath(__file__)), "..", "config")
        os.environ.pop("DVIEW_LANGUAGES_DIR", None)
        os.chdir(fixture)
        os.execv(DVIEW, ["dview"])
        os._exit(127)
    fcntl.ioctl(master, termios.TIOCSWINSZ,
                struct.pack("HHHH", ROWS, COLS, 0, 0))

    screen = AttrScreen()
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

    failures = []

    def check(condition, label):
        print(("ok   " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    # Sanity: the file's text rendered at all (no vacuous blank screen).
    content_text = "".join(
        ch for row in range(3, ROWS) for ch in screen.char[row])
    check("return" in content_text,
          "the reviewed file's text renders (pin is not vacuous)")

    bold_runs = screen.runs(3, ROWS, 1)
    italic_runs = screen.runs(3, ROWS, 2)
    for r, t in bold_runs[:6]:
        print(f"  unexpected BOLD row {r}: {t!r}")
    for r, t in italic_runs[:6]:
        print(f"  unexpected ITALIC row {r}: {t!r}")
    check(not bold_runs, "no BOLD runs in the content area (keywords plain)")
    check(not italic_runs,
          "no ITALIC runs in the content area (comments plain)")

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
    print("VERDICT: PASS — no app-side lexical accents; the server channel "
          "is the only highlight source")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())