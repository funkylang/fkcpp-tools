# Language configuration

dview carries no language knowledge of its own. Highlighting comes from
language servers over the Language Server Protocol, and which server
serves which files is pure data: one small configuration file per
language. Adding a language never means touching code — drop a `.conf`
file into your config directory.

## The file format

One `<name>.conf` per language, plain `key = value` lines (the filename
is human-facing; dispatch keys off the `extensions` field):

```
# C / C++ — clangd by default.
# Lines starting with '#' are comments; blank lines are ignored.

extensions = .c .cpp .cxx .cc .h .hpp .hxx
languageId = cpp
command    = clangd
```

| key          | required | meaning                                            |
|--------------|----------|----------------------------------------------------|
| `extensions` | yes      | space-separated file extensions (leading dot optional, matched case-insensitively) |
| `languageId` | yes      | the LSP languageId reported to the server           |
| `command`    | yes      | server executable, resolved against `$PATH`         |
| `args`       | no       | space-separated arguments (e.g. `--stdio`)          |

Parsing is deliberately minimal: lines split on the first `=`; whitespace
is trimmed; unknown keys are ignored (forward compatibility); inline
trailing comments are not parsed in this version, and an argument cannot
contain a space. A file with a missing or empty required field is invalid
and skipped with a warning — one bad file never breaks the rest.

## Where files live (load order)

Later tiers overwrite earlier ones for the same extension, so your own
configuration always wins:

1. **`DVIEW_PACKAGED_LANGUAGES_DIR`** (environment) — when set, scanned
   first. Development and test setups point it at a repository's
   `config/` directory.
2. **`/usr/local/share/dview/languages/`** — the system tier; `make
   install` plants the shipped defaults there (`cpp.conf`,
   `python.conf`, `markdown.conf`, `html.conf`), so every user of the
   machine gets them with no per-home setup. A missing directory is
   skipped silently.
3. **`~/.config/dview/languages/`** — your configuration (XDG:
   `$XDG_CONFIG_HOME` honored when set). Create it and drop files in;
   `DVIEW_LANGUAGES_DIR` overrides this tier for testing.

Configuration is read once per session — no hot reloading.

## Examples

Python (basedpyright needs `--stdio`):

```
extensions = .py
languageId = python
command    = basedpyright-langserver
args       = --stdio
```

A language with no packaged config — add it yourself:

```
extensions = .hs .lhs
languageId = haskell
command    = haskell-language-server
```

## How dispatch behaves

- **No config for the extension, or the command is not on `$PATH`, or
  the server fails** → the file renders as plain text. That is the
  designed fallback: a missing server never crashes the viewer and never
  guesses.
- **One process per distinct command+args**: two configs naming the same
  binary share one server process.
- **Highlighting is by legend name**: dview maps the token types a
  server's legend names (comment, string, keyword, number, type family,
  function/method) to theme colors; everything else stays plain. What a
  server does not send stays uncolored — clangd, for instance, emits no
  keyword/string/comment tokens, so C++ keywords render plain under it
  until a server that sends them is configured.
- **Conflicts within one directory** (two files claiming the same
  extension) are warned about; the winner is deterministic (sorted scan,
  last file alphabetically).

The repo's `config/` directory holds the four shipped defaults — read
them as examples, copy them into your own config directory to adapt.