#!/usr/bin/env python3
"""dview commit-switching verification (Michael's design, 2027-01-01).

The left pane stacks TWO windows: the commit list on top (the virtual
"worktree" entry when the tree has changes, then HEAD's ancestry), the
file list below showing the selected target's files. This probe pins:

- startup selects the worktree entry when dirty and HEAD when clean (no
  worktree row at all);
- moving the commit cursor loads that target's files — the SAME path can
  denote different contents and diffs across commits, so each target's
  marker lines appear/disappear with its selection;
- keyboard navigation reaches the commit window (SHIFT-TAB + arrows);
- per-session view memory is keyed by (commit, path): scrolling one
  target's file, visiting the same path under another target, and
  returning restores the first place.

Navigation is click-based wherever order matters (git's listing order is
a fixture detail, not a contract); the screen is asserted through the
find_verify harness shape. Run from tests/.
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

from click_dump import Screen

ROWS, COLS = 30, 100
DVIEW = "/home/euclid/workspace/fkcpp-tools/repo/bin/dview"

KEY_CTRL_Q = b"\x11"
KEY_BTAB = b"\x1b[Z"       # SHIFT-TAB — focus steps to the commit window
KEY_DOWN = b"\x1b[B"
KEY_CTRL_G = b"\x07"
KEY_RETURN = b"\r"
KEY_CTRL_END = b"\x1b[1;5F"

MAIN_FOCUS_PRESS = b"\x1b[<0;61;10M"  # grid (60,9) — main pane content
MAIN_FOCUS_RELEASE = b"\x1b[<0;61;10m"


def make_fixture():
    """A repo with three commits and a dirty worktree:

    - commit 1 (root) adds alpha.txt (3 lines) + beta.txt + LONG.txt
      (60 lines);
    - commit 2 changes alpha.txt's line two, appends its line four and
      grows LONG.txt by one line;
    - commit 3 rewrites alpha.txt's line three and appends its line five;
    - the worktree appends a line to alpha.txt and twelve to LONG.txt.

    Every target carries distinct marker lines, so the screen tells
    exactly which target is loaded. (File order in a list follows git's
    listing — probes select by TEXT, never by assumed row.)
    """
    d = tempfile.mkdtemp(prefix="dview_commits_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "alpha.txt"), "w") as f:
        f.write("alpha one\nalpha two\nalpha three MARKER_C1\n")
    with open(os.path.join(d, "beta.txt"), "w") as f:
        f.write("beta line\n")
    long_lines = [f"long line {i:03d}" for i in range(1, 61)]
    with open(os.path.join(d, "LONG.txt"), "w") as f:
        f.write("\n".join(long_lines) + "\n")
    git("add", ".")
    git("commit", "-qm", "first commit MARKER_C1")

    with open(os.path.join(d, "alpha.txt"), "w") as f:
        f.write("alpha one\nalpha TWO changed\n"
                "alpha three MARKER_C1\nalpha four MARKER_C2\n")
    with open(os.path.join(d, "LONG.txt"), "a") as f:
        f.write("long tail MARKER_C2\n")
    git("commit", "-qam", "second commit MARKER_C2")

    with open(os.path.join(d, "alpha.txt"), "w") as f:
        f.write("alpha one\nalpha TWO changed\n"
                "alpha three MARKER_C3\nalpha four MARKER_C2\n"
                "alpha five MARKER_C3\n")
    git("commit", "-qam", "third commit MARKER_C3")

    # The dirty worktree: one more line on alpha, twelve on LONG.
    with open(os.path.join(d, "alpha.txt"), "a") as f:
        f.write("alpha six WORKTREE\n")
    with open(os.path.join(d, "LONG.txt"), "a") as f:
        for i in range(61, 73):
            f.write(f"worktree long {i:03d}\n")
    return d


def make_clean_fixture():
    """The same repo with the worktree change committed — no dirty tree,
    so NO virtual worktree entry may appear. (The commit subject avoids
    the word "worktree" — it would false-match the absence check.)"""
    d = make_fixture()
    subprocess.run(["git", "-C", d, "commit", "-qam",
                    "clean up the pending changes"],
                   check=True, capture_output=True)
    return d


def make_quote_fixture():
    """A repo whose PATHS carry single quotes (self-review 2027-01-01,
    finding 2): a committed b'q.txt and a dirty c'q2.txt. The naive sh
    quoting broke on both — the shell saw an unterminated string, git
    never ran, and the review set came back silently empty."""
    d = tempfile.mkdtemp(prefix="dview_quotes_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "b'q.txt"), "w") as f:
        f.write("quote content one\n")
    git("add", ".")
    git("commit", "-qm", "add the quoted file")
    with open(os.path.join(d, "c'q2.txt"), "w") as f:
        f.write("second quoted file\n")
    git("add", ".")
    return d


def make_quoted_repo_path_fixture():
    """The repository PATH itself carries a single quote — run_git's
    -C argument rides the same quoting as every file argument."""
    base = tempfile.mkdtemp(prefix="dview_quoted_repo_")
    d = os.path.join(base, "re'po")
    os.mkdir(d)

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "f.txt"), "w") as f:
        f.write("quoted repo path content\n")
    git("add", ".")
    git("commit", "-qm", "base in a quoted repo path")
    return d


class Runner:
    """One dview run under a PTY with the find_verify harness shape."""

    def __init__(self, fixture):
        self.fixture = fixture
        self.pid, self.master = pty.fork()
        if self.pid == 0:
            fcntl.ioctl(0, termios.TIOCSWINSZ,
                        struct.pack("HHHH", ROWS, COLS, 0, 0))
            os.environ["TERM"] = "xterm-256color"
            os.chdir(fixture)
            os.execv(DVIEW, ["dview"])
            os._exit(127)
        fcntl.ioctl(self.master, termios.TIOCSWINSZ,
                    struct.pack("HHHH", ROWS, COLS, 0, 0))
        self.screen = Screen()

    def drain(self, seconds):
        deadline = time.time() + seconds
        while time.time() < deadline:
            r, _, _ = select.select([self.master], [], [], 0.05)
            if r:
                try:
                    data = os.read(self.master, 65536)
                except OSError:
                    return
                if not data:
                    return
                self.screen.feed(data)

    def send(self, keys, wait=0.6):
        os.write(self.master, keys)
        self.drain(wait)

    def rows(self):
        return [self.screen.line(r) for r in range(ROWS)]

    def click(self, col, row):
        # Single-write SGR press + release (wire 1-based vs grid 0-based).
        self.send(f"\x1b[<0;{col + 1};{row + 1}M".encode(), wait=0.25)
        self.send(f"\x1b[<0;{col + 1};{row + 1}m".encode(), wait=0.7)

    def click_list_row(self, name):
        """Click the row whose list-pane columns carry `name` — the
        selection read path is the cursor, so this IS the selection."""
        row_index = next((i for i, row in enumerate(self.rows())
                          if name in row[:25]), -1)
        if row_index == -1:
            return False
        self.click(10, row_index)
        return True

    def has(self, text):
        return any(text in row for row in self.rows())

    def quit(self):
        self.send(KEY_CTRL_Q, wait=1.0)
        try:
            _, status = os.waitpid(self.pid, 0)
        except ChildProcessError:
            status = 0
        return os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0


def main():
    failures = []

    def check(condition, label):
        print(("ok   " if condition else "FAIL ") + label)
        if not condition:
            failures.append(label)

    # ---- The dirty repo: the worktree entry leads, HEAD selected... ---
    fixture = make_fixture()
    run = Runner(fixture)
    run.drain(2.5)

    check(run.has("Commits"), "the commit window titles itself")
    check(run.has("worktree"),
          "the dirty tree shows the virtual worktree entry")
    check(run.click_list_row("alpha.txt"),
          "the file list carries the worktree target's alpha.txt")
    check(run.has("alpha six WORKTREE") and run.has("alpha five MARKER_C3"),
          "startup loads the worktree target (click-selecting alpha shows "
          "its lines)")

    # Keyboard navigation: SHIFT-TAB focuses the commit window (the file
    # list holds startup focus), DOWN steps to HEAD's row.
    run.send(KEY_BTAB)
    run.send(KEY_DOWN, wait=0.9)
    check(run.has("alpha five MARKER_C3") and
          not run.has("alpha six WORKTREE"),
          "moving to HEAD loads THAT commit's content")
    check(not run.has("beta.txt") and not run.has("LONG.txt"),
          "HEAD touched only alpha.txt — the file list shrank to it")

    # Click the root commit row: its files come back, and its own alpha.
    check(run.click_list_row("first commit"), "the root commit row clicks")
    check(run.has("beta.txt"), "the root commit's file list carries beta.txt")
    run.click_list_row("alpha.txt")
    check(run.has("MARKER_C1") and not run.has("alpha four"),
          "the root shows its own three-line alpha (no later lines)")

    # ---- View memory across targets, keyed by (commit, path). ---------
    # Scroll the ROOT target's LONG.txt to its tail, jump the SAME file
    # under the worktree target elsewhere, then return: the restore must
    # land on the root key's place — a bare-path key would leak the
    # worktree's position instead.
    run.click_list_row("LONG.txt")
    run.send(MAIN_FOCUS_PRESS, wait=0.2)
    run.send(MAIN_FOCUS_RELEASE, wait=0.4)
    run.send(KEY_CTRL_END, wait=0.8)
    check(run.has("long line 060"),
          "CTRL_END reaches the root LONG.txt's tail (line 060)")

    run.click_list_row("worktree")  # the virtual entry
    run.send(KEY_CTRL_G, wait=0.5)   # the go-to bar opens over the list
    run.send(b"20", wait=0.3)
    run.send(KEY_RETURN, wait=0.8)
    check(run.has("long line 020") and not run.has("worktree long"),
          "the worktree's LONG.txt jumps to line 20 (its own key)")

    run.click_list_row("first commit")  # back to the root target
    run.click_list_row("LONG.txt")      # its LONG.txt restores the ROOT key
    check(run.has("long line 039") and run.has("long line 060") and
          not run.has("worktree long"),
          "returning restores the ROOT target's remembered place — "
          "the per-target key holds")

    check(run.quit(), "the dirty-repo run exited cleanly")

    # ---- The clean repo: no worktree entry, HEAD selected. ------------
    clean = make_clean_fixture()
    run2 = Runner(clean)
    run2.drain(2.5)
    check(not any("worktree" in row[:25] for row in run2.rows()),
          "a clean tree shows NO virtual worktree entry")
    run2.click_list_row("alpha.txt")
    check(run2.has("alpha six WORKTREE"),
          "startup selects HEAD — the committed content is in its diff")
    check(run2.quit(), "the clean-repo run exited cleanly")

    # ---- Quoted paths (self-review finding 2). ------------------------
    # A file whose name carries a single quote: the naive sh quoting
    # broke the git call and the review set came back empty. Both the
    # worktree target (dirty c'q2.txt) and the commit target (b'q.txt)
    # must list AND review their quoted file.
    quoted = make_quote_fixture()
    run3 = Runner(quoted)
    run3.drain(2.5)
    check(run3.has("c'q2.txt"),
          "the worktree target lists the quoted c'q2.txt")
    check(run3.click_list_row("c'q2.txt"),
          "the quoted file's row clicks (it is a real selection)")
    check(run3.has("second quoted file"),
          "the quoted file reviews — its content shows")
    check(run3.quit(), "the quoted-paths run exited cleanly")

    # The repository PATH itself carrying a quote: run_git's -C argument
    # rides the same quoting as every file argument.
    quoted_repo = make_quoted_repo_path_fixture()
    run4 = Runner(quoted_repo)
    run4.drain(2.5)
    check(run4.has("f.txt"),
          "a quoted REPO path still resolves — f.txt lists")
    check(run4.click_list_row("f.txt"), "the quoted-repo file clicks")
    check(run4.has("quoted repo path content"),
          "the quoted-repo file reviews — its content shows")
    check(run4.quit(), "the quoted-repo-path run exited cleanly")

    print()
    if failures:
        print(f"{len(failures)} check(s) FAILED")
        raise SystemExit(1)
    print("VERDICT: PASS — commit switching holds end to end")


if __name__ == "__main__":
    main()