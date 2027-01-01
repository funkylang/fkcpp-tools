#!/usr/bin/env python3
"""PTY probe for fkcpp-tools' text_viewer — drives the real binary under a
pseudo-terminal, reconstructs the screen grid from raw bytes with a minimal
VT emulator (CUP/SGR/EL/ED/LF/CR/BS + autowrap; incomplete escapes held
across chunks), and asserts what the user would see.

Usage: pty_probe.py <scenario>
(scenarios: initial | scroll | hscroll | emptyfile | about | close |
          twofiles | linenumbers | reread | scrollbars | hbar)
Each scenario is a fresh process run; exits nonzero on any assertion."""

import fcntl
import os
import pty
import select
import struct
import sys
import termios
import unicodedata
import time

ROWS, COLS = 24, 80
SAMPLE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "sample60.txt")
VIEWER = os.path.join(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
    "bin", "text_viewer")


def set_winsize(fd):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))


class VtScreen:
    """Minimal VT emulator — enough for fkcpp's absolute-positioned diffs."""

    def __init__(self):
        self.grid = [[" "] * COLS for _ in range(ROWS)]
        self.row = 0
        self.col = 0
        self.pending = ""
        self.saw_cursor_hide = False   # ?25l seen (hide_cursor emitted)
        self.saw_cursor_show = False   # ?25h seen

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
                self._line_feed()
            elif ch == "\x08":
                self.col = max(0, self.col - 1)
            elif ch >= " ":
                self._put_char(ch)
            i += 1

    def _try_parse_escape(self, text, start):
        if start + 1 >= len(text):
            return 0  # incomplete — hold across chunks
        if text[start + 1] == "[":
            j = start + 2
            while j < len(text) and not (0x40 <= ord(text[j]) <= 0x7E):
                j += 1
            if j >= len(text):
                return 0  # incomplete CSI — hold
            self._csi(text[start + 2 : j], text[j])
            return j + 1 - start
        return 2  # non-CSI escape: consume and ignore

    def _csi(self, params, final):
        if final == "h" and params.endswith("25"):
            self.saw_cursor_show = True
        elif final == "l" and params.endswith("25"):
            self.saw_cursor_hide = True
        elif final in ("H", "f"):  # CUP — 1-based row;col
            parts = params.split(";")
            row = int(parts[0]) - 1 if parts and parts[0] else 0
            col = int(parts[1]) - 1 if len(parts) > 1 and parts[1] else 0
            self.row = max(0, min(ROWS - 1, row))
            self.col = max(0, min(COLS - 1, col))
        elif final == "A":  # cursor up — fkcpp's diff runs use these
            self.row = max(0, self.row - int(params or 1))
        elif final == "B":  # cursor down
            self.row = min(ROWS - 1, self.row + int(params or 1))
        elif final == "C":  # cursor forward
            self.col = min(COLS - 1, self.col + int(params or 1))
        elif final == "D":  # cursor back
            self.col = max(0, self.col - int(params or 1))
        elif final == "J" and params in ("", "2", "3"):
            self.grid = [[" "] * COLS for _ in range(ROWS)]
            if params in ("", "2"):
                # ECMA-48: ED homes the cursor (xterm agrees); the app's
                # initialize emits 2J followed by relative paints.
                self.row = 0
                self.col = 0
        elif final == "K":
            mode = params or ""
            span = (
                range(self.col, COLS) if mode in ("", "0")
                else range(COLS) if mode == "2"
                else range(0, min(self.col + 1, COLS))
            )
            for c in span:
                self.grid[self.row][c] = " "

    def _line_feed(self):
        self.row += 1
        if self.row >= ROWS:
            self.grid.pop(0)
            self.grid.append([" "] * COLS)
            self.row = ROWS - 1

    def _put_char(self, ch):
        if self.col >= COLS:
            self._line_feed()
            self.col = 0
        self.grid[self.row][self.col] = ch
        # Device semantics: East-Asian Wide/Fullwidth glyphs occupy TWO
        # cells — the continuation cell carries a sentinel that line()
        # renders as a space, so string indices equal device columns.
        width = 2 if unicodedata.east_asian_width(ch) in ("W", "F") else 1
        if width == 2 and self.col + 1 < COLS:
            self.grid[self.row][self.col + 1] = ""
        self.col += width

    def line(self, r):
        return "".join(c if c != "" else " " for c in self.grid[r]).rstrip()


def run_scenario(scenario):
    extra_files = []
    if scenario == "twofiles":
        extra_files = ["sample30.txt"]
    elif scenario == "linenumbers":
        extra_files = ["sample30.txt"]
    viewer_args = [SAMPLE] + extra_files
    scenario_dir = os.path.dirname(os.path.abspath(__file__))
    if scenario == "hscroll":
        viewer_args = [os.path.join(scenario_dir, "sample_mixed.txt")]
    elif scenario == "hbar":
        viewer_args = [os.path.join(scenario_dir, "sample_mixed.txt")]
    elif scenario == "emptyfile":
        viewer_args = [os.path.join(scenario_dir, "sample_empty.txt")]
    elif scenario == "reread":
        # The scenario rewrites this fixture on disk mid-run; ctrl-r must
        # pick the new bytes up (TEDI's reload of the current document).
        reread_path = os.path.join(scenario_dir, "sample_reread.txt")
        with open(reread_path, "w") as fixture:
            for line_no in range(1, 31):
                fixture.write(f"line {line_no} OLD\n")
        viewer_args = [reread_path]
    pid, master = pty.fork()
    if pid == 0:
        # Child: window size BEFORE the app queries it at initialize.
        set_winsize(0)
        os.environ["TERM"] = "xterm-256color"
        os.execv(VIEWER, [VIEWER] + viewer_args)
        os._exit(127)

    set_winsize(master)
    screen = VtScreen()
    deadline = time.time() + 10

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

    def send(payload):
        os.write(master, payload)

    failures = []

    def expect(condition, description):
        if not condition:
            failures.append(description)
            print(f"FAIL: {description}")
        else:
            print(f"ok   {description}")

    try:
        if not drain():
            expect(False, "the app produced initial output")
            return 1

        if scenario == "initial":
            expect(screen.saw_cursor_hide,
                   "the hardware cursor is hidden — no blinking corner")
            expect(screen.line(0).startswith("File"),
                   f"menu bar shows File (row 0: {screen.line(0)!r})")
            expect("Help" in screen.line(0),
                   f"menu bar shows Help (row 0: {screen.line(0)!r})")
            title_row = screen.line(1)
            expect("sample60.txt" in title_row,
                   f"title bar carries the file path (row 1: {title_row!r})")
            expect(title_row[72] == "\uff0b" and title_row[75] == "\uff0d"
                   and title_row[78] == "\uff38",
                   f"title-bar buttons paint right-aligned at the band edge"
                   f" (fullwidth \uff0b \uff0d \uff38 at 72/75/78;"
                   f" row 1 tail: {title_row[70:]!r})")
            expect(screen.line(2).startswith("line 1"),
                   f"content starts under the title bar (row 2:"
                   f" {screen.line(2)!r})")
            expect(screen.line(23).startswith("line 22"),
                   f"the band shows 22 lines (row 23: {screen.line(23)!r})")

        elif scenario == "scroll":
            drain()
            for _ in range(5):
                send(b"\x1b[B")  # CURSOR_DOWN
                time.sleep(0.05)
            if not drain():
                expect(False, "output after scrolling")
            expect(screen.line(2).startswith("line 6"),
                   f"five downs scroll to line 6 (row 2:"
                   f" {screen.line(2)!r})")

        elif scenario == "close":
            # SGR 1006 left press on the '\uff38' glyph: row 1 → wire y 2,
            # column 79 → wire x 80 (the run is right-aligned: the final
            # glyph's cells sit ON the band's last two columns).
            send(b"\x1b[<0;80;2M")
            if not drain():
                expect(False, "output after the close click")
            title_row = screen.line(1)
            expect(title_row.strip() == "",
                   f"the close button cleared the band (row 1:"
                   f" {title_row!r})")
            expect(screen.line(2).strip() == "",
                   f"no content residue below (row 2: {screen.line(2)!r})")

        elif scenario == "about":
            send(b"\x1bh")  # ALT+H opens the Help popup
            if not drain():
                expect(False, "output after ALT+H")
            expect("About" in screen.line(2),
                   f"the Help popup lists About (row 2: {screen.line(2)!r})")
            send(b"a")  # 'a' fires the About item
            if not drain():
                expect(False, "output after firing About")
            grid_text = "\n".join(screen.line(r) for r in range(ROWS))
            expect("text_viewer 0.1" in grid_text,
                   "the About dialog shows the version line")
            # The box geometry, asserted cell-exact (Michael's screen caught
            # the sideways-┃ defect a string-only assertion missed): three
            # text lines + the Ok button row = 4 rows → box 29 wide × 8 tall,
            # centred x=25 y=8 on 80x24. Rows: border 8, content 10-12,
            # button row 13 (" Ok " centred at cols 37-40), border 15.
            expect(screen.line(8)[25] == "┏" and screen.line(8)[53] == "┓",
                   "the dialog corners sit at the computed centre")
            expect(screen.line(8)[37:42] == "About",
                   "the title centres ON the top border row")
            expect(all(screen.line(r)[25] == "┃" and screen.line(r)[53] == "┃"
                       for r in range(9, 15)),
                   "vertical borders run down both sides at every inner row")
            expect(screen.line(10)[28:43] == "text_viewer 0.1",
                   "content draws from the box's content origin")
            expect(screen.line(13)[38:40] == "Ok",
                   "the Ok button paints centred on its own row (TEDI's"
                   " okay_dialog shape)")
            expect(screen.line(15)[25] == "┗" and screen.line(15)[53] == "┛",
                   "the bottom border closes the box (heavy corners match"
                   " the heavy edges)")
            send(b"\r")  # ENTER fires the focused Ok button (focus starts on it)
            if not drain():
                expect(False, "output after ENTER")
            grid_text = "\n".join(screen.line(r) for r in range(ROWS))
            expect("text_viewer 0.1" not in grid_text,
                   "ENTER on the Ok button closed the dialog, no residue")

            # Michael's bug (found on his screen 2026-12-31): CLICKING the
            # Ok button did nothing — the WM's dialog-click branch left
            # button rows as a v1 no-op. Re-open and click it: the wire is
            # 1-based, the grid 0-based, so grid (13, 39) -> wire (40, 14).
            # Single write per event (the scanner drops split sequences).
            send(b"\x1bh")
            if not drain():
                expect(False, "output after ALT+H (reopen)")
            send(b"a")
            if not drain():
                expect(False, "output after firing About (reopen)")
            grid_text = "\n".join(screen.line(r) for r in range(ROWS))
            expect("text_viewer 0.1" in grid_text,
                   "the About dialog is open again before the click")
            send(f"\x1b[<0;40;14M".encode())  # press on the painted Ok
            if not drain():
                expect(False, "output after the Ok press")
            send(f"\x1b[<0;40;14m".encode())  # release
            if not drain():
                expect(False, "output after the Ok release")
            grid_text = "\n".join(screen.line(r) for r in range(ROWS))
            expect("text_viewer 0.1" not in grid_text,
                   "clicking the Ok button closed the dialog, no residue")

        elif scenario == "twofiles":
            # Two files → two stacked windows (TEDI's shape): 23 window
            # rows split 11/12 — the first owns rows 1-11 (title + ten
            # content rows), the second rows 12-23.
            expect("sample60.txt" in screen.line(1),
                   f"the first window's title bar sits on top (row 1:"
                   f" {screen.line(1)!r})")
            expect("sample30.txt" in screen.line(12),
                   f"the second window's title bar below (row 12:"
                   f" {screen.line(12)!r})")
            expect(screen.line(2).startswith("line 1"),
                   f"first band shows its own content (row 2:"
                   f" {screen.line(2)!r})")
            expect(screen.line(13).startswith("line 1"),
                   f"second band shows its own content (row 13:"
                   f" {screen.line(13)!r})")

        elif scenario == "hscroll":
            # Regression pin for the review-caught crash: a short line
            # BEFORE a long one, scrolled right past the short line's end —
            # substr(pos > size) threw out_of_range and killed the app.
            for _ in range(35):
                send(b"\x1b[C")  # CURSOR_RIGHT
                time.sleep(0.02)
            if not drain():
                expect(False, "output after the horizontal scroll")
            done_pid, _ = os.waitpid(pid, os.WNOHANG)
            expect(done_pid == 0,
                   "the app survived scrolling past a short line's end"
                   " (the substr clamp)")
            # The long line is the file's 160-char digit string; after 35
            # rights first_visible_column = 36 → offset 35 → digit
            # (35 mod 10) = '5'. Max scroll stays well above (160-80+1).
            expect(screen.line(3)[0:1] == "5",
                   f"the long line scrolled to its digit at offset 35"
                   f" (row 3: {screen.line(3)[:12]!r})")
            expect(screen.line(2).strip() == "",
                   f"the short line clamps to blank at that offset"
                   f" (row 2: {screen.line(2)!r})")

        elif scenario == "emptyfile":
            # The empty-file fix: zero lines (not one phantom row) — the
            # band stays blank and navigation is inert on zero content.
            expect(screen.line(2).strip() == "",
                   f"an empty file paints a blank band (row 2:"
                   f" {screen.line(2)!r})")
            for _ in range(5):
                send(b"\x1b[B")  # CURSOR_DOWN — inert on zero content
                time.sleep(0.02)
            if not drain():
                expect(False, "output after the inert scroll keys")
            done_pid, _ = os.waitpid(pid, os.WNOHANG)
            expect(done_pid == 0, "the app survived the inert scroll")
            expect(screen.line(2).strip() == "",
                   "the band stayed blank through the inert keys")

        elif scenario == "linenumbers":
            # TEDI's line-numbers toggle: F6 flips the FOCUSED file's flag
            # (per-page in TEDI — two files open, focus on the second).
            # sample30 (30 lines → digit width 2 → gutter 3: " N ").
            expect(screen.line(2)[0:6] == "line 1",
                   f"no gutter before the toggle (row 2:"
                   f" {screen.line(2)[:10]!r})")
            send(b"\x1b[17~")  # F6 → toggle the focused (second) file
            if not drain():
                expect(False, "output after F6")
            expect(screen.line(13)[0:3] == " 1 ",
                   f"the focused file's gutter paints right-aligned+space"
                   f" (row 13: {screen.line(13)[:12]!r})")
            expect(screen.line(13)[3:9] == "line 1",
                   f"the text shifts by the gutter (row 13:"
                   f" {screen.line(13)[:12]!r})")
            expect(screen.line(2)[0:6] == "line 1",
                   f"the UNfocused file keeps its full-width text (row 2:"
                   f" {screen.line(2)[:10]!r})")
            send(b"\x1b[17~")  # F6 again → back off
            if not drain():
                expect(False, "output after the second F6")
            expect(screen.line(13)[0:6] == "line 1",
                   f"the toggle flips back (row 13: {screen.line(13)[:12]!r})")

        elif scenario == "reread":
            # TEDI's reload shape (editor.fky $reload): ctrl-r re-reads the
            # FOCUSED file. Fixture: 30 OLD lines; scroll to the clamp
            # (first row 9 = last page of 30 lines over a 22-row band),
            # rewrite the file with 5 NEW lines, reload — the content swaps
            # AND the stale scroll clamps back into range. Then delete the
            # file: a failed re-read keeps the content and reports through
            # the message line (the startup load-failure shape).
            expect(screen.line(2).startswith("line 1"),
                   f"the 30-line fixture loads (row 2:"
                   f" {screen.line(2)!r})")
            for _ in range(25):
                send(b"\x1b[B")  # CURSOR_DOWN — clamps at first row 9
                time.sleep(0.02)
            if not drain():
                expect(False, "output after scrolling")
            expect(screen.line(2).startswith("line 9"),
                   f"scroll sits at line 9 (row 2:"
                   f" {screen.line(2)!r})")
            with open(reread_path, "w") as fixture:
                for line_no in range(1, 6):
                    fixture.write(f"line {line_no} NEW\n")
            send(b"\x12")  # CTRL_R — reload the current document
            if not drain():
                expect(False, "output after ctrl-r")
            expect(screen.line(2).startswith("line 1 NEW"),
                   f"ctrl-r swapped in the new content and clamped the"
                   f" scroll (row 2: {screen.line(2)!r})")
            grid_text = "\n".join(screen.line(r) for r in range(ROWS))
            expect("OLD" not in grid_text,
                   "no OLD residue after the reload")
            os.remove(reread_path)
            send(b"\x12")  # CTRL_R on a missing file — must not kill us
            if not drain():
                expect(False, "output after the failing ctrl-r")
            done_pid, _ = os.waitpid(pid, os.WNOHANG)
            expect(done_pid == 0,
                   "the app survived a failed re-read")
            grid_text = "\n".join(screen.line(r) for r in range(ROWS))
            expect("line 1 NEW" in grid_text,
                   "a failed re-read keeps the loaded content")
            expect("could not re-read" in grid_text,
                   "the failure reports through the message line")

        elif scenario == "scrollbars":
            # The C7 chrome on a real screen: sample60.txt (60 lines over
            # a 22-row viewport) arms the VERTICAL bar — strip at columns
            # 78-79, rows 2-23. At pos=1 the knob spans whole cells only
            # (top=0, bottom=64 — no partial glyph). One CURSOR_DOWN moves
            # it to top=3/bottom=67: the partial-edge glyph ▅ (U+2585, the
            # runtime's 1-based vertical table) appears at rows 2 and 10.
            # Then CLICK-TO-SCROLL (C7c): a press mid-track jumps the
            # offset proportionally — Funky's fvr = round(rel*(extent-
            # track)/(track-1))+1 = round(10*38/21)+1 = 19 for rel 10.
            expect(screen.line(2)[78:80].strip() == "",
                   f"the bar strip shows no glyph at the scroll top"
                   f" (row 2 tail: {screen.line(2)[76:]!r})")
            send(b"\x1b[B")  # CURSOR_DOWN → fvr 2
            if not drain():
                expect(False, "output after the first down")
            expect(screen.line(2).startswith("line 2"),
                   f"the content follows the scroll (row 2:"
                   f" {screen.line(2)[:10]!r})")
            expect(screen.line(2)[78] == "\u2585" and
                       screen.line(2)[79] == "\u2585" and
                       screen.line(10)[78] == "\u2585" and
                       screen.line(10)[79] == "\u2585",
                   f"the knob's partial edges paint ▅ at rows 2 and 10"
                   f" (row 2: {screen.line(2)[76:]!r})")
            # Click mid-track: canvas row 12 (rel 10) → wire y 13; strip
            # column 78 → wire x 79. fvr jumps to 19 → row 2 shows
            # "line 19"; the knob's edges now sit at rows 8 and 16 as ▃.
            send(b"\x1b[<0;79;13M")
            if not drain():
                expect(False, "output after the mid-track click")
            expect(screen.line(2).startswith("line 19"),
                   f"the track click jumped to line 19 (row 2:"
                   f" {screen.line(2)[:10]!r})")
            expect(screen.line(8)[78] == "\u2583" and
                       screen.line(16)[78] == "\u2583",
                   f"the knob moved with the offset — partial edges at"
                   f" rows 8 and 16 (row 8: {screen.line(8)[76:]!r})")
            # Click the track bottom: canvas row 23 (rel 21) → wire y 24.
            # fvr = round(21*38/21)+1 = 39 = the last full band position;
            # row 23 then shows line 60 — the viewport fully used.
            send(b"\x1b[<0;79;24M")
            if not drain():
                expect(False, "output after the bottom click")
            expect(screen.line(2).startswith("line 39") and
                       screen.line(23).startswith("line 60"),
                   f"the bottom click reached the last full band position"
                   f" (rows 2/23: {screen.line(2)[:10]!r}/"
                   f"{screen.line(23)[:10]!r})")
            # Click the track top: canvas row 2 (rel 0) → wire y 3.
            send(b"\x1b[<0;79;3M")
            if not drain():
                expect(False, "output after the top click")
            expect(screen.line(2).startswith("line 1"),
                   f"the top click returned to line 1 (row 2:"
                   f" {screen.line(2)[:10]!r})")

        elif scenario == "hbar":
            # sample_mixed.txt ("short" + a 160-char digit line, 2 lines):
            # the width overflows → the HORIZONTAL bar arms — row 23 (the
            # window's bottom), knob at pos=1 spans whole cells only. One
            # CURSOR_RIGHT moves the knob to left=4: the partial-edge glyph
            # ▌ (U+258C) paints at columns 0 and 40 of row 23, and the
            # content scrolls with it (digit line starts at offset 1).
            expect(screen.line(23).strip() == "",
                   f"the bar row shows no glyph at the scroll left"
                   f" (row 23: {screen.line(23)[:12]!r})")
            expect(screen.line(3)[0] == "0",
                   f"the digit line starts unscrolled (row 3:"
                   f" {screen.line(3)[:6]!r})")
            send(b"\x1b[C")  # CURSOR_RIGHT → fvc 2
            if not drain():
                expect(False, "output after the first right")
            expect(screen.line(23)[0] == "\u258c" and
                       screen.line(23)[40] == "\u258c",
                   f"the knob's partial edges paint ▌ at columns 0 and 40"
                   f" (row 23: {screen.line(23)[36:44]!r})")
            expect(screen.line(3)[0] == "1",
                   f"the content scrolled with the knob (row 3:"
                   f" {screen.line(3)[:6]!r})")

        # Every scenario ends with Ctrl-Q; the process must exit cleanly.
        send(b"\x11")
        end = time.time() + 5
        exited = None
        while time.time() < end:
            done_pid, status = os.waitpid(pid, os.WNOHANG)
            if done_pid == pid:
                exited = status
                break
            drain(0.2)
        expect(exited is not None, "Ctrl-Q ended the process")
        if exited is not None:
            expect(os.waitstatus_to_exitcode(exited) == 0,
                   f"exit status 0 (got {exited:#x})")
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
        if scenario == "reread":
            try:
                os.remove(os.path.join(
                    os.path.dirname(os.path.abspath(__file__)),
                    "sample_reread.txt"))
            except OSError:
                pass

    return 1 if failures else 0


if __name__ == "__main__":
    scenario = sys.argv[1] if len(sys.argv) > 1 else "initial"
    sys.exit(run_scenario(scenario))
