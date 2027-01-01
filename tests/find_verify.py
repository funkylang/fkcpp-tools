#!/usr/bin/env python3
"""dview find-flow verification (Ruling 6, TEDI-shaped find).

Real binary under a PTY, keys injected as raw bytes, screen asserted at
each step: CTRL_F opens the one-line bar window; typing fills it; RETURN
fires the search and CLOSES the bar (the text is never covered while
cycling); CTRL_N/CTRL_P cycle the matches from the view edge; the bar
re-opens pre-filled with the last string; ESC cancels; ctrl-q exits
clean. Also pins the pure-reader rule: no .dview/ is created.

Run from tests/ (imports click_dump's screen emulator and bar_verify's
colour-aware one).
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

from bar_verify import ColorScreen  # colour-aware emulator (focus tints)
from click_dump import Screen

ROWS, COLS = 30, 100
DVIEW = "/home/euclid/workspace/fkcpp-tools/repo/bin/dview"

KEY_CTRL_F = b"\x06"
KEY_CTRL_G = b"\x07"
KEY_CTRL_N = b"\x0e"
KEY_CTRL_P = b"\x10"
KEY_RETURN = b"\r"
KEY_ESC = b"\x1b"
KEY_CTRL_Q = b"\x11"
KEY_TAB = b"\t"
KEY_SHIFT_TAB = b"\x1b[Z"
KEY_BACKSPACE = b"\x7f"


def make_fixture():
    """A repo with one pending change: a 123-line file whose three
    MARKER_TOKEN occurrences sit at lines 40/70/110 — far enough down
    that the startup view (lines 1..~24) shows none of them. The tail
    carries identifier-rich lines (size_state family) for the completion
    checks; "appended tail line" stays LAST so the CTRL_END and clamp
    checks keep their anchors."""
    d = tempfile.mkdtemp(prefix="dview_find_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    lines = [f"filler line {i:03d}" for i in range(1, 121)]
    lines[39] = "MARKER_TOKEN at line 040"
    lines[69] = "MARKER_TOKEN at line 070"
    lines[109] = "MARKER_TOKEN at line 110"
    with open(os.path.join(d, "target.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    # The second review-set file (the position-memory checks switch to
    # it and back). "zzz_other.txt" sorts after "target.txt", so the
    # startup selection — and every existing check — stays untouched.
    other = [f"other line {i:03d}" for i in range(1, 41)]
    with open(os.path.join(d, "zzz_other.txt"), "w") as f:
        f.write("\n".join(other) + "\n")
    git("add", ".")
    git("commit", "-qm", "base")
    # The pending change -> the review set is these files' diff view.
    with open(os.path.join(d, "target.txt"), "a") as f:
        f.write("int size_state = 0;\n"
                "size_state_counter += size_state;\n"
                "// size_state tracks sizes\n"
                "appended tail line\n")
    with open(os.path.join(d, "zzz_other.txt"), "a") as f:
        f.write("modified in the worktree\n")
    # The anchor-reset fixture (self-review finding 1): a string whose
    # ONLY occurrences sit ABOVE the first MARKER_TOKEN. After a search
    # lands on a marker, searching this string must scan from the view
    # top — a stale anchor would skip its early occurrence. The replace
    # runs BEFORE the commit: the committed base carries EARLY_TOKEN at
    # line 5, so it is CONTEXT in the worktree diff (a committed string,
    # not a change) — and the appended size_state lines still land the
    # pre-8c2 search's anchor near the END of the file.
    with open(os.path.join(d, "target.txt"), "r+") as f:
        content = f.read()
        f.seek(0)
        f.write(content.replace("filler line 005",
                                "EARLY_TOKEN filler line 005"))
        f.truncate()
    git("commit", "-qam", "base with the early token")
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

    screen = Screen()
    color = ColorScreen()  # same stream, cell colours tracked (8d's tints)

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
                color.feed(data)

    def send(keys, wait=0.6):
        os.write(master, keys)
        drain(wait)

    failures = []

    def check(condition, label):
        print(("ok   " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    def rows():
        return [screen.line(r) for r in range(ROWS)]

    def has_marker(row_list):
        return any("MARKER_TOKEN" in row for row in row_list)

    def bar_title_row(row_list):
        for i, row in enumerate(row_list):
            if "Find text" in row:
                return i
        return -1

    drain(2.5)  # startup

    # 1. Startup: no bar, and the startup view shows none of the markers.
    check(bar_title_row(rows()) == -1, "no find bar at startup")
    check(not has_marker(rows()), "the startup view shows no marker line")

    # 2. CTRL_F opens the one-line bar window.
    send(KEY_CTRL_F)
    title = bar_title_row(rows())
    check(title != -1, "CTRL_F opens the Find text bar")
    if title != -1:
        check("MARKER_TOKEN" not in rows()[title + 1],
              "the fresh field is empty")

    # 3. Typing fills the field on the line below the title.
    send(b"MARKER_TOKEN")
    title = bar_title_row(rows())
    check(title != -1 and "MARKER_TOKEN" in rows()[title + 1],
          "typing lands in the field line")

    # 4. RETURN fires the search AND closes the bar; the first match
    #    (line 40) scrolls into view.
    send(KEY_RETURN, wait=0.9)
    check(bar_title_row(rows()) == -1,
          "RETURN closes the bar — nothing covers the text")
    check(has_marker(rows()),
          "the first search lands a marker in view (scrolled from the top)")

    # 5. CTRL_N cycles to the second occurrence; CTRL_P back.
    send(KEY_CTRL_N)
    r = rows()
    check(any("MARKER_TOKEN at line 070" in row for row in r),
          "CTRL_N cycles to the next occurrence")
    send(KEY_CTRL_P)
    r = rows()
    check(any("MARKER_TOKEN at line 040" in row for row in r),
          "CTRL_P steps back to the previous occurrence")

    # 6. The bar re-opens PRE-FILLED with the last search string.
    send(KEY_CTRL_F)
    title = bar_title_row(rows())
    check(title != -1 and "MARKER_TOKEN" in rows()[title + 1],
          "re-opening pre-fills the field with the last string")

    # 7. ESC cancels the bar; the view is untouched.
    send(KEY_ESC)
    r = rows()
    check(bar_title_row(r) == -1, "ESC closes the bar")
    check(any("MARKER_TOKEN at line 040" in row for row in r),
          "cancelling leaves the landed match in view")

    # 8. Jump to text start/end: focus the main pane with a click (its
    #    content press focuses — no cursor there), then CTRL_HOME /
    #    CTRL_END (the 1;5 CSI family the scanner now maps).
    send(b"\x1b[<0;61;10M")  # grid (60,9) — main pane content
    drain(0.2)
    send(b"\x1b[<0;61;10m")
    drain(0.4)
    send(b"\x1b[1;5H")
    check(any("filler line 001" in row for row in rows()),
          "CTRL_HOME jumps the text to its start")
    send(b"\x1b[1;5F")
    check(any("appended tail line" in row for row in rows()),
          "CTRL_END jumps the text to its end")

    # 8b. Go-to-line (TEDI's GO_TO_BAR): CTRL_G opens the one-line bar,
    #     typing fills it, RETURN jumps to the gutter's line number and
    #     CLOSES the bar; out-of-range clamps; invalid input reports.
    send(KEY_CTRL_G)
    goto_title = -1
    for i, row in enumerate(rows()):
        if "Go to line" in row:
            goto_title = i
            break
    check(goto_title != -1, "CTRL_G opens the Go to line bar")

    send(b"70")
    r = rows()
    goto_title = next((i for i, row in enumerate(r) if "Go to line" in row), -1)
    check(goto_title != -1 and "70" in r[goto_title + 1],
          "typing lands in the go-to field")

    send(KEY_RETURN, wait=0.9)
    r = rows()
    check(not any("Go to line" in row for row in r),
          "RETURN closes the go-to bar — nothing covers the text")
    # The band top lands on after-file line 70: its gutter number + the
    # marker text sit together on one visible row.
    check(any("70" in row and "MARKER_TOKEN at line 070" in row for row in r),
          "go-to-line 70 lands band-top on the gutter's line 70")

    # Out of range: 9999 clamps to the last numbered row (the tail).
    send(KEY_CTRL_G)
    send(b"9999")
    send(KEY_RETURN, wait=0.9)
    check(any("appended tail line" in row for row in rows()),
          "an out-of-range number clamps to the end")

    # Empty RETURN just closes (otedi's rule) — no report, no jump. This
    # runs BEFORE the invalid-input step: a report from that step would
    # still be on screen (5s TTL) and pollute the absence check.
    send(KEY_CTRL_G)
    send(KEY_RETURN, wait=0.6)
    r = rows()
    check(not any("Go to line" in row for row in r) and
          not any("Invalid line no.!" in row for row in r),
          "empty RETURN just closes the bar")

    # Invalid input: new_tedi's report, no jump. (Last — its report is
    # still on screen at the exit checks, which do not depend on absence.)
    send(KEY_CTRL_G)
    send(b"abc")
    send(KEY_RETURN, wait=0.9)
    r = rows()
    check(not any("Go to line" in row for row in r),
          "invalid input closes the bar")
    check(any("Invalid line no.!" in row for row in r),
          "invalid input reports \"Invalid line no.!\"")

    # 8c. TAB completion in the find field (increment B — TEDI's
    #     smart_completion shape). The bar is open and pre-filled with
    #     MARKER_TOKEN; clear it, type the prefix, TAB completes from the
    #     reviewed text: first candidate inserts + opens the session,
    #     further TABs cycle (bounded), SHIFT-TAB steps back, out-of-range
    #     at either end reverts to the bare prefix. The field line is read
    #     from the main pane's origin (column 26 at COLS=100: list 25 +
    #     gutter) — a plain strip() would keep the pane divider glyph.
    MAIN_PANE_COL = 26

    def field_line():
        r = rows()
        title = bar_title_row(r)
        return r[title + 1][MAIN_PANE_COL:].rstrip() if title != -1 else ""

    send(KEY_CTRL_F)
    title = bar_title_row(rows())
    check(title != -1, "the bar re-opens for the completion checks")
    send(KEY_BACKSPACE * 30)  # clear the pre-filled string (extra hits inert)
    send(b"si")
    send(KEY_TAB)
    field = field_line()
    check(field == "size_state",
          f"TAB extends 'si' to the first candidate (got '{field}')")
    send(KEY_TAB)
    field = field_line()
    check(field == "size_state_counter",
          f"TAB cycles to the next candidate (got '{field}')")
    send(KEY_SHIFT_TAB)
    field = field_line()
    check(field == "size_state",
          f"SHIFT-TAB steps back to the previous candidate (got '{field}')")
    # Bounded cycling: past the first candidate backwards the field
    # reverts to the bare prefix (TEDI's out-of-range branch).
    send(KEY_SHIFT_TAB)
    field = field_line()
    check(field == "si",
          f"cycling past the first candidate reverts to the prefix "
          f"(got '{field}')")
    # The completed string searches like any typed one: RETURN fires and
    # closes the bar; the landed line is the size_state family's first.
    send(KEY_CTRL_F)  # re-open (pre-filled with the last search string)
    send(KEY_BACKSPACE * 30)
    send(b"size_state_counter")
    send(KEY_RETURN, wait=0.9)
    r = rows()
    check(bar_title_row(r) == -1, "RETURN after completion closes the bar")
    check(any("size_state_counter += size_state;" in row for row in r),
          "the completed string finds its line")

    # 8c2. A NEW search string resets the match anchor (self-review
    #      finding 1): the live match belongs to the OLD string — keeping
    #      it would start the scan past it and skip every EARLIER
    #      occurrence of the new one. Sequence: land on MARKER_TOKEN
    #      (line 40, anchor set), then search EARLY_TOKEN whose only
    #      occurrence sits at line 5 — ABOVE the anchor. Correct: the
    #      scan starts from the view top and lands on line 5. Stale
    #      anchor: the scan starts past line 40 and finds nothing.
    send(KEY_CTRL_F)
    send(KEY_BACKSPACE * 30)
    send(b"EARLY_TOKEN")
    send(KEY_RETURN, wait=0.9)
    r = rows()
    check(any("EARLY_TOKEN filler line 005" in row for row in r),
          "a new string scans from the top — the stale anchor is gone "
          "(the early occurrence lands, not a later one or nothing)")

    # 8d. Window switching — TAB/SHIFT-TAB cycle the COMPLETE circle
    #     through all windows (Michael's ruling, 2027-01-01). The desktop
    #     now holds THREE windows: the commit list atop the left pane, the
    #     file list below it, the main pane at the right — the layout order
    #     is commits -> files -> main. Focus is visible as the title-bar
    #     tint: focused TEAL (0x00C0C0), unfocused grey-teal (0x70A0A0) —
    #     read through the colour-aware emulator fed from the same stream.
    #     Layout at COLS=100: the list pane is 25 wide (compute_list_pane_
    #     width's narrow fallback), the gutter column 25, the main pane
    #     from 26; samples are col 2 (the left pane's title band) and
    #     col 30 (the main title). The commits and main titles share the
    #     top band row; the files title sits lower. Before this section
    #     the find bar closed on RETURN — close_window's creation-order
    #     successor is now the COMMITS window (the first-created band).
    FOCUSED_TINT = (0, 192, 192)
    UNFOCUSED_TINT = (112, 160, 160)

    def title_row_of(marker):
        for i, row in enumerate(rows()):
            if marker in row:
                return i
        return -1

    commits_title = title_row_of("Commits")
    files_title = title_row_of("Files")
    check(commits_title != -1 and files_title != -1,
          "the commit and file windows carry their titles")
    check(color.bg[commits_title][2] == FOCUSED_TINT and
          color.bg[files_title][2] == UNFOCUSED_TINT,
          "focus starts on the commits window after the bar closed")

    # TAB steps down the left stack: the file list.
    send(KEY_TAB)
    drain(0.4)
    check(color.bg[files_title][2] == FOCUSED_TINT and
          color.bg[commits_title][2] == UNFOCUSED_TINT,
          "TAB steps from the commits window down to the file list")

    # TAB crosses the pane boundary: the main window.
    send(KEY_TAB)
    drain(0.4)
    check(color.bg[commits_title][30] == FOCUSED_TINT and
          color.bg[commits_title][2] == UNFOCUSED_TINT,
          "TAB crosses the pane boundary to the main window")

    # TAB past the last window wraps: the complete circle through THREE.
    send(KEY_TAB)
    drain(0.4)
    check(color.bg[commits_title][2] == FOCUSED_TINT and
          color.bg[commits_title][30] == UNFOCUSED_TINT,
          "TAB past the main window wraps to the circle's first window")

    # SHIFT-TAB wraps backwards across the whole desktop: back to main.
    send(KEY_SHIFT_TAB)
    drain(0.4)
    check(color.bg[commits_title][30] == FOCUSED_TINT and
          color.bg[commits_title][2] == UNFOCUSED_TINT,
          "SHIFT-TAB wraps backwards to the main window")

    # 8e. Per-session position memory (Michael, 2027-01-01: "only per
    #     session"). Scroll the main pane to the end, visit the second
    #     file (a first visit opens at ITS top), come back — the tail is
    #     restored. Under the old global-offset behaviour the intermediate
    #     file's clamp would have lost the position.
    send(b"\x1b[<0;61;10M")  # focus the main pane (content press)
    drain(0.2)
    send(b"\x1b[<0;61;10m")
    drain(0.3)
    send(b"\x1b[1;5F")  # CTRL_END — the view goes to the end
    check(any("appended tail line" in row for row in rows()),
          "CTRL_END puts the tail in view before the switch")

    def list_row_of(name):
        for i, row in enumerate(rows()):
            if name in row[:25]:  # the list pane's columns only
                return i
        return -1

    def click_list_row(row_index):
        send(f"\x1b[<0;10;{row_index + 1}M".encode())
        drain(0.2)
        send(f"\x1b[<0;10;{row_index + 1}m".encode())
        drain(0.5)

    zzz_row = list_row_of("zzz_other.txt")
    check(zzz_row != -1, "the second file shows in the list pane")
    click_list_row(zzz_row)
    check(any("other line 001" in row for row in rows()),
          "a first visit opens at the file's top, not a leaked offset")

    click_list_row(list_row_of("target.txt"))
    check(any("appended tail line" in row for row in rows()),
          "returning to a file restores its remembered position")

    # 9. ctrl-q exits clean; the pure-reader rule holds.
    send(KEY_CTRL_Q, wait=1.0)
    try:
        _, status = os.waitpid(pid, 0)
    except ChildProcessError:
        status = 0
    exited = os.WIFEXITED(status)
    code = os.WEXITSTATUS(status) if exited else -1
    check(exited and code == 0, f"ctrl-q exited cleanly (code {code})")
    check(not os.path.exists(os.path.join(fixture, ".dview")),
          "no .dview/ store was created (pure reader)")

    print()
    if failures:
        print(f"{len(failures)} check(s) FAILED")
        raise SystemExit(1)
    print("VERDICT: PASS — the TEDI-shaped find flow holds end to end")


if __name__ == "__main__":
    main()