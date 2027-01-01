#!/usr/bin/env python3
"""End-to-end pin of the config-driven dispatch: a FAKE language server,
registered through a per-language config file, must light up its known
token range in dview — and an extension whose config names a command that
is not installed must degrade to plain text.

No real language server is involved: the fake speaks just enough LSP
(initialize + semanticTokens/full) over stdio with a fixed legend and a
fixed token. The user config tier is pointed at a temp directory through
DVIEW_LANGUAGES_DIR, so the probe never touches the real ~/.config.

Run from tests/."""
import fcntl
import json
import os
import pty
import select
import stat
import struct
import subprocess
import sys
import tempfile
import termios
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from bar_verify import COLS, ROWS, ColorScreen  # noqa: E402

DVIEW = os.environ.get(
    "DVIEW_BIN",
    os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "bin",
                 "dview"))

FUNCTION_TEAL = (0, 128, 128)  # theme.function — legend name "function"

# A minimal LSP server: answers initialize with a one-name legend and
# semanticTokens/full with one fixed token — line 0, col 6, length 4
# ("fake" in "hello fake world"), type index 0 = "function".
FAKE_SERVER = r'''#!/usr/bin/env python3
import json
import sys

def read_message():
    headers = {}
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            return None
        line = line.decode("utf-8", "replace").strip()
        if not line:
            break
        name, _, value = line.partition(":")
        headers[name.strip().lower()] = value.strip()
    length = int(headers.get("content-length", "0"))
    body = sys.stdin.buffer.read(length)
    return json.loads(body.decode("utf-8")) if body else None

def write_message(payload):
    body = json.dumps(payload).encode("utf-8")
    sys.stdout.buffer.write(b"Content-Length: " + str(len(body)).encode()
                            + b"\r\n\r\n" + body)
    sys.stdout.buffer.flush()

while True:
    message = read_message()
    if message is None:
        break
    method = message.get("method", "")
    msg_id = message.get("id")
    if method == "initialize":
        write_message({"jsonrpc": "2.0", "id": msg_id, "result": {
            "capabilities": {"semanticTokensProvider": {
                "legend": {"tokenTypes": ["function"],
                           "tokenModifiers": []},
                "textDocumentSync": 1}}}})
    elif method == "textDocument/semanticTokens/full":
        # [deltaLine, deltaStartChar, length, tokenType, tokenModifiers]
        write_message({"jsonrpc": "2.0", "id": msg_id,
                       "result": {"data": [0, 6, 4, 0, 0]}})
    # notifications (initialized, didOpen): no answer.
'''


def make_fixture(config_dir):
    """A repo with one .fak file (the fake server's range) and one
    .absent file (config names a command that does not exist). Alphabetical
    order puts colored.fak first — the startup selection."""
    d = tempfile.mkdtemp(prefix="dview_configdisp_")

    def git(*args):
        subprocess.run(["git", "-C", d] + list(args), check=True,
                       capture_output=True)

    git("init", "-q")
    git("config", "user.email", "t@t")
    git("config", "user.name", "t")
    with open(os.path.join(d, "colored.fak"), "w") as f:
        f.write("hello fake world\n")
    with open(os.path.join(d, "plain.absent"), "w") as f:
        f.write("nothing here\n")
    git("add", ".")
    git("commit", "-qm", "add fixtures")

    script = os.path.join(config_dir, "..", "fake_lsp_server.py")
    with open(script, "w") as f:
        f.write(FAKE_SERVER)
    os.chmod(script, 0o755)
    with open(os.path.join(config_dir, "fake.conf"), "w") as f:
        f.write("extensions = .fak\nlanguageId = fake\ncommand    = "
                + os.path.abspath(script) + "\n")
    with open(os.path.join(config_dir, "absent.conf"), "w") as f:
        f.write("extensions = .absent\nlanguageId = absent\n"
                "command    = no_such_server_xyz_12345\n")
    return d


def teal_cells_in_text_area(screen):
    """Count content-area cells (gutter right, overview bar excluded)
    painted in the function teal."""
    count = 0
    for r in range(2, ROWS):
        for c in range(26, COLS - 4):
            if screen.fg[r][c] == FUNCTION_TEAL:
                count += 1
    return count


def content_text(screen):
    return "".join(ch for r in range(2, ROWS) for ch in screen.char[r])


def main():
    config_dir = tempfile.mkdtemp(prefix="dview_configdisp_conf_")
    fixture = make_fixture(config_dir)

    pid, master = pty.fork()
    if pid == 0:
        fcntl.ioctl(0, termios.TIOCSWINSZ,
                    struct.pack("HHHH", ROWS, COLS, 0, 0))
        os.environ["TERM"] = "xterm-256color"
        # The child inherits the parent environment; apply the probe's
        # config-tier isolation HERE so the real ~/.config is untouched.
        os.environ["DVIEW_LANGUAGES_DIR"] = config_dir
        os.environ.pop("XDG_CONFIG_HOME", None)
        os.environ.pop("DVIEW_PACKAGED_LANGUAGES_DIR", None)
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

    drain(3.0)  # startup: colored.fak selected (alphabetically first)
    check("hello fake world" in content_text(screen),
          "the .fak file's text renders")
    check(teal_cells_in_text_area(screen) == 4,
          "exactly the fake server's token range (\"fake\", 4 cells) is "
          "painted in the legend's function color — config reached the "
          "server and its tokens render")

    # Step to plain.absent: the list window holds the startup focus; DOWN
    # moves the selection. Its config names a command that does not exist.
    os.write(master, b"\x1b[B")
    drain(2.5)
    check("nothing here" in content_text(screen),
          "the .absent file's text renders")
    check(teal_cells_in_text_area(screen) == 0,
          "a command not on PATH degrades to plain text — no tokens, no "
          "crash, no hang")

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
    print("VERDICT: PASS — config -> server -> tokens end to end, with the "
          "honest plain-text fallback beside it")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())