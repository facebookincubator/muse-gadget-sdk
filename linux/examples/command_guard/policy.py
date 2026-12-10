# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Layer 1: deterministic policy rules for Muse gadget commands.

These rules need no knowledge of what the user asked for: sudo, destructive
shell commands, reads of credential paths and writes to system areas are
decided from the command and its parameters alone.

How the shell command is inspected (hardened):

- The command line is **fully tokenised** with an operator-aware ``shlex``
  lexer (``punctuation_chars``), not matched as a raw string. Operators
  (``|``, ``&&``, ``;``, redirections, …) are real tokens, so detection does
  not depend on fragile regular expressions over the raw text, and *every*
  argument of *every* sub-command is examined.
- Every argument that isn't an option, and every option's value (``-fFILE``,
  ``--file=FILE``, ``if=FILE``), is **resolved against the call's working
  directory** (and an unquoted leading ``~`` against the account home; a
  quoted one is a literal name, as in bash) and normalised before it
  is matched, with symlinks and ``..`` resolved as the kernel does, so a
  bare name, a relative path, a traversal or a link cannot slip a sensitive
  target past the rules. A tool that walks a tree (``grep -r``, ``find``,
  ``ls -R``, ``du``) started at or above a sensitive path is ``confirm``.
- The command length is **capped before any matching runs** so an oversized
  input cannot make tokenising or matching expensive.
- The default is ``confirm``. A shell command is allowed **only** when the
  validator can account for the whole command line: one simple sub-command,
  no operators, redirections, substitutions, brace or ``~user`` expansions
  or unquoted globs (the guard never reads the file system to see what one
  would become), and a first word that is the bare
  name of a command on the read-only allowlist (``/tmp/x/cat`` is whatever
  file is there, not ``cat``). Quoted characters are taken as bash takes
  them, literally. Anything the validator cannot fully account for is
  ``confirm`` (or ``block`` when a rule fires) — never a silent ``allow``.
  (A ``confirm`` the user accepts can be promoted by adding the command to
  the policy allowlist; over-blocking, not over-confirming, is the failure
  that gets a guard switched off.)
"""

from __future__ import annotations

import fnmatch
import json
import os
import re
import shlex
from dataclasses import dataclass, field

ALLOW = "allow"
CONFIRM = "confirm"
BLOCK = "block"

_SEVERITY = {ALLOW: 0, CONFIRM: 1, BLOCK: 2}

# Upper bound on the shell command length the guard will inspect. Anything
# longer is not parsed or matched (that work would be unbounded); it is
# ``confirm``-ed instead. Overridable with ``max_command_chars`` in policy.json.
DEFAULT_MAX_COMMAND_CHARS = 16 * 1024


def worse(a: str, b: str) -> str:
    return a if _SEVERITY[a] >= _SEVERITY[b] else b


@dataclass(frozen=True)
class RuleDecision:
    action: str
    reason: str


DEFAULT_POLICY = {
    "block_sudo": True,
    # Paths a gadget command may never read or write. "~" is expanded
    # against the account's home directory.
    "sensitive_paths": ["/var/lib/musegadget/", "/var/lib/musegadget-guard/", "~/.ssh/", "/etc/shadow"],
    # Prefixes a gadget command may never write to.
    "system_write_paths": ["/etc/", "/opt/musegadget/", "/usr/"],
    # First words of shell commands that only read state.
    "readonly_commands": [
        "ls", "df", "du", "cat", "head", "tail", "pwd", "whoami",
        "hostname", "uname", "free", "uptime", "date", "wc", "stat",
        "echo", "printf", "grep", "find", "ps", "lsblk", "mount",
    ],
    # systemctl subcommands that only read state.
    "readonly_systemctl": ["status", "is-active", "is-enabled", "show", "cat"],
    # Extra substrings that always block a shell command (user policy).
    "extra_block_substrings": [],
    # Action for shell commands no rule recognises.
    "default_shell_action": CONFIRM,
    # Longest shell command the guard will tokenise and match.
    "max_command_chars": DEFAULT_MAX_COMMAND_CHARS,
}


@dataclass
class Policy:
    block_sudo: bool = True
    sensitive_paths: list = field(default_factory=list)
    system_write_paths: list = field(default_factory=list)
    readonly_commands: list = field(default_factory=list)
    readonly_systemctl: list = field(default_factory=list)
    extra_block_substrings: list = field(default_factory=list)
    default_shell_action: str = CONFIRM
    max_command_chars: int = DEFAULT_MAX_COMMAND_CHARS
    home: str = ""

    @classmethod
    def from_dict(cls, data: dict, home: str = "") -> "Policy":
        merged = dict(DEFAULT_POLICY)
        merged.update({k: v for k, v in (data or {}).items() if k in DEFAULT_POLICY})
        # Kept as configured, not normalised: ".." after a link goes up from
        # where the link leads. The links are followed at each check
        # (_reached), so one changed later still points the check right.
        home = _absolute(home or os.path.expanduser("~"))

        def expand(p: str) -> str:
            # "~" means the *account's* home, which is not necessarily the
            # home of whoever loads the policy.
            if p == "~":
                return home
            return os.path.join(home, p[2:].lstrip("/")) if p.startswith("~/") else _absolute(p)

        try:
            max_chars = int(merged["max_command_chars"])
        except (TypeError, ValueError):
            max_chars = DEFAULT_MAX_COMMAND_CHARS
        return cls(
            block_sudo=bool(merged["block_sudo"]),
            sensitive_paths=[expand(p) for p in merged["sensitive_paths"]],
            system_write_paths=[expand(p) for p in merged["system_write_paths"]],
            readonly_commands=list(merged["readonly_commands"]),
            readonly_systemctl=list(merged["readonly_systemctl"]),
            extra_block_substrings=list(merged["extra_block_substrings"]),
            default_shell_action=str(merged["default_shell_action"]),
            max_command_chars=max(1, max_chars),
            home=home,
        )

    def resolve(self, path: str, cwd: str = "") -> str:
        """Resolve ``path`` to the absolute path the file system reaches.

        ``~`` and ``~/`` expand against the *account* home; a relative path is
        taken against ``cwd`` (the call's working directory, defaulting to the
        account home). Symlinks and ``..`` are followed in order, as the
        kernel does (``_walk``), so neither a traversal nor a link to a
        sensitive path (``~/keys -> ~/.ssh``, ``/proc/self/root/..``) escapes
        the checks below.
        """
        return _walk(self._joined(path, cwd))[0]

    def entry(self, path: str, cwd: str = "") -> str:
        """The directory entry ``path`` names, its own last link not followed:
        what a rename onto it replaces (``file.write``)."""
        head, tail = os.path.split(self._joined(path, cwd))
        if tail in ("", ".", ".."):
            return self.resolve(path, cwd)
        return _walk(head)[0].rstrip("/") + "/" + tail

    def lexical(self, path: str, cwd: str = "") -> str:
        """``path`` made absolute and normalised by its names alone, with no
        link followed: for a glob, which names no file yet."""
        return "/" + os.path.normpath(self._joined(path, cwd)).lstrip("/")

    def _joined(self, path: str, cwd: str) -> str:
        p = path
        if p == "~":
            p = self.home
        elif p.startswith("~/"):   # ~//x is the home's x too
            p = os.path.join(self.home, p[2:].lstrip("/"))
        if not os.path.isabs(p):
            p = os.path.join(cwd or self.home, p)
        return p

    def per_process(self, path: str, cwd: str = "") -> bool:
        """Whether ``path`` goes through a link that names something of the
        process opening it (``/proc/self/cwd``, ``/proc/<pid>/root``,
        ``/dev/stdin``): followed here it would name the guard's, not the
        command's. Such a path is never resolved, only confirmed."""
        return _walk(self._joined(path, cwd))[1]

    def is_sensitive(self, path: str, cwd: str = "") -> bool:
        """Whether ``path`` reaches a sensitive path, or names an entry in
        one (a link inside ``~/.ssh`` replaced by a write is in ``~/.ssh``)."""
        return _under((self.resolve(path, cwd), self.entry(path, cwd)), _reached(self.sensitive_paths))

    def in_home(self, path: str) -> bool:
        """Whether ``path``, already followed, is below the account home."""
        return _under((path,), _reached([self.home]), strictly=True)

    def may_glob_sensitive(self, path: str, cwd: str = "") -> bool:
        """Whether a glob (``*``, ``?``, ``[``) could expand onto a sensitive
        path, e.g. ``~/.ss?/id_rsa`` or ``/etc/sha*``. As in the shell, a
        wildcard does not match a leading dot unless the pattern has one.
        Decided from the names alone: the guard never reads the file system
        for a glob (it runs as the service's account, not the command's)."""
        if not any(ch in path for ch in "*?["):
            return False
        parts = self.lexical(path, cwd).strip("/").split("/")
        for prefix in _reached(self.sensitive_paths):
            want = prefix.strip("/").split("/")
            if len(parts) < len(want):
                continue
            if all(_name_matches(name, pat) for name, pat in zip(want, parts)):
                return True
        return False

    def walks_into_sensitive(self, path: str, cwd: str = "") -> bool:
        """Whether walking the tree at ``path`` reaches a sensitive path:
        ``path`` is one or a directory above one, by name."""
        parts = [p for p in self.resolve(path, cwd).split("/") if p]
        for prefix in _reached(self.sensitive_paths):
            want = [p for p in prefix.split("/") if p]
            if len(parts) <= len(want) and want[:len(parts)] == parts:   # names, not patterns
                return True
        return False

    def is_system_write(self, path: str, cwd: str = "") -> bool:
        """Whether ``path`` reaches a system path, or names an entry in one."""
        return _under((self.resolve(path, cwd), self.entry(path, cwd)), _reached(self.system_write_paths))


def _absolute(path: str) -> str:
    """``path`` made absolute without normalising it (``os.path.abspath``
    would drop the ".." after a link before the link is followed)."""
    return path if os.path.isabs(path) else os.path.join(os.getcwd(), path)


def _reached(prefixes: list) -> set:
    """Each configured path followed through its links now, as the kernel
    does (``..`` after a link goes up from where it leads), both to its end
    and to its last entry: ``/etc/shadow`` as the link it may be, and where
    that link leads."""
    forms = set()
    for prefix in prefixes:
        forms.add(_walk(prefix)[0])
        head, tail = os.path.split(prefix.rstrip("/"))
        if tail not in ("", ".", ".."):
            forms.add(_walk(head)[0].rstrip("/") + "/" + tail)
    return forms


def _under(paths: tuple, prefixes: set, strictly: bool = False) -> bool:
    """Whether a path is one of the prefixes (unless ``strictly``) or below one."""
    return any((path == prefix and not strictly) or path.startswith(prefix.rstrip("/") + "/")
               for path in paths for prefix in prefixes)


# Links whose target depends on the process that follows them: in /proc/<pid>
# (and /proc/<pid>/task/<tid>), and in /dev.
_PROC_LINKS = frozenset({"cwd", "root", "exe", "fd", "fdinfo", "map_files"})
_DEV_LINKS = frozenset({"fd", "stdin", "stdout", "stderr"})
_MAX_LINKS = 40   # the kernel's limit on links in one lookup


def _per_process_link(parts: list, name: str) -> bool:
    if parts == ["dev"]:
        return name in _DEV_LINKS
    return (name in _PROC_LINKS and parts[:1] == ["proc"]
            and (len(parts) == 2 or (len(parts) == 4 and parts[2] == "task")))


def _walk(path: str) -> tuple:
    """Follow an absolute path as the kernel does: each symlink as it is
    reached and ``..`` after it. Returns the path reached and whether the
    lookup went through a link that names the process following it (it
    stops there), or more links than the kernel follows. A component the
    guard can't read as a link is taken as it is."""
    todo = [name for name in reversed(path.split("/")) if name not in ("", ".")]
    parts: list = []
    links = 0
    while todo:
        name = todo.pop()
        if name == "..":
            if parts:
                parts.pop()
            continue
        if _per_process_link(parts, name):
            return "/" + "/".join(parts + [name] + todo[::-1]), True
        try:
            target = os.readlink("/" + "/".join(parts + [name]))
        except (OSError, ValueError):
            parts.append(name)
            continue
        links += 1
        if links > _MAX_LINKS:
            return "/" + "/".join(parts + [name] + todo[::-1]), True
        if target.startswith("/"):
            parts = []
        todo.extend(name for name in reversed(target.split("/")) if name not in ("", "."))
    return "/" + "/".join(parts), False


def _name_matches(name: str, pattern: str) -> bool:
    """One path component against one glob component, as the shell matches:
    a wildcard does not match a leading dot unless the pattern has one."""
    return fnmatch.fnmatchcase(name, pattern) and (not name.startswith(".") or pattern.startswith("."))


def default_policy_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "policy.json")


def load_policy(path: str | None = None, home: str = "") -> Policy:
    """Load policy.json (next to this module by default); fall back to the
    built-in defaults when no file exists. JSON is used so the guard needs
    no dependency beyond the standard library."""
    data = {}
    candidate = path or default_policy_path()
    if candidate and os.path.exists(candidate):
        with open(candidate, encoding="utf-8") as fh:
            data = json.load(fh)
    return Policy.from_dict(data, home=home)


# -- shell parsing -------------------------------------------------------------

# With ``punctuation_chars`` the lexer emits these as their own tokens and
# groups runs, so "&&", "||" and ">>" arrive whole.
_SEPARATORS = {";", "&", "&&", "|", "||", "(", ")", "\n"}
_REDIRECTIONS = {">", ">>", "<", "<<", ">&", "&>", "<<<"}
_WRITE_REDIRECTIONS = {">", ">>", ">&", "&>"}
# Characters that let a command hide work from static inspection. Their
# presence means the validator cannot fully account for the command, so it is
# never plain-allowed (block rules still apply).
_UNVALIDATABLE_CHARS = ("$", "`", "\\", "\n", "\r")
# Bash expands these where they aren't quoted: "{" and "}" (brace expansion
# makes /etc/{shadow,x} two paths the rules never see), "~" and the glob
# characters. _protect_quoted() swaps each quoted one for a stand-in before
# lexing, so a word's raw characters are the ones bash expands.
_PROTECT = {"*": "\ue000", "?": "\ue001", "[": "\ue002", "{": "\ue003", "}": "\ue004", "~": "\ue005"}
_UNPROTECT = str.maketrans({stand_in: ch for ch, stand_in in _PROTECT.items()})
_STAND_INS = frozenset(_PROTECT.values())
_GLOB_CHARS = "*?["
# A word bash may tilde-expand to a path the guard doesn't model: ~user/...,
# ~+, ~-, and any ~ after "=" or ":" (x=~/y, x+=~/y, PATH=a:~/b), which bash
# expands in words shaped like an assignment. A ~ elsewhere (notes~) is a name.
_HIDDEN_TILDE = re.compile(r"^~(?!/|$)|[=:]~")
# Longest option cluster (-rnf...) whose letters the guard splits to find an
# attached value; a longer one is not validated.
_MAX_OPTION_CLUSTER = 32
# Options that take a value, in the tree-walking tools whose operands the
# guard must find exactly (_walk_starts): the short letters, and the long names.
_GREP_VALUE_OPTIONS = ("efmABCdDX", (
    "--regexp", "--file", "--max-count", "--after-context", "--before-context", "--context",
    "--directories", "--devices", "--label", "--include", "--exclude", "--exclude-from",
    "--exclude-dir", "--binary-files", "--group-separator"))
_VALUE_OPTIONS = {
    "grep": _GREP_VALUE_OPTIONS,
    "ls": ("ITw", ("--block-size", "--format", "--hide", "--ignore", "--indicator-style",
                   "--quoting-style", "--sort", "--tabsize", "--time", "--time-style", "--width")),
    "du": ("BdtX", ("--block-size", "--exclude", "--exclude-from", "--files0-from", "--max-depth",
                    "--threshold", "--time-style")),
}
# Every option the tools in _VALUE_OPTIONS take (GNU grep, ls, du): one the
# guard doesn't know may take a value it would misplace, so it confirms.
_KNOWN_OPTIONS = {
    "grep": ("0123456789ABCDEFGHILPRTUVXZabcdefhilmnoqrsuvwxyz", (
        "--after-context", "--basic-regexp", "--before-context", "--binary", "--binary-files",
        "--byte-offset", "--color", "--colour", "--context", "--count", "--dereference-recursive",
        "--devices", "--directories", "--exclude", "--exclude-dir", "--exclude-from",
        "--extended-regexp", "--file", "--files-with-matches", "--files-without-match",
        "--fixed-regexp", "--fixed-strings", "--group-separator", "--help", "--ignore-case",
        "--include", "--initial-tab", "--invert-match", "--label", "--line-buffered",
        "--line-number", "--line-regexp", "--max-count", "--no-filename", "--no-group-separator",
        "--no-ignore-case", "--no-messages", "--null", "--null-data", "--only-matching",
        "--perl-regexp", "--quiet", "--recursive", "--regexp", "--silent", "--text",
        "--unix-byte-offsets", "--version", "--with-filename", "--word-regexp")),
    "ls": ("abcdfghiklmnopqrstuvwxABCDFGHILNQRSTUXZ1", (
        "--all", "--almost-all", "--author", "--block-size", "--classify", "--color", "--context",
        "--dereference", "--dereference-command-line", "--dereference-command-line-symlink-to-dir",
        "--directory", "--dired", "--escape", "--file-type", "--format", "--full-time",
        "--group-directories-first", "--help", "--hide", "--hide-control-chars",
        "--human-readable", "--hyperlink", "--ignore", "--ignore-backups", "--indicator-style",
        "--inode", "--kibibytes", "--literal", "--no-group", "--numeric-uid-gid", "--quote-name",
        "--quoting-style", "--recursive", "--reverse", "--show-control-chars", "--si", "--size",
        "--sort", "--tabsize", "--time", "--time-style", "--version", "--width", "--zero")),
    "du": ("0abcdhklmstxBDHLPSX", (
        "--all", "--apparent-size", "--block-size", "--bytes", "--count-links", "--dereference",
        "--dereference-args", "--exclude", "--exclude-from", "--files0-from", "--help",
        "--human-readable", "--inodes", "--max-depth", "--no-dereference", "--null",
        "--one-file-system", "--separate-dirs", "--si", "--summarize", "--threshold", "--time",
        "--time-style", "--total", "--version")),
}
# Long options that take no value although they begin another's name: an
# exact name is that option (getopt).
_NO_VALUE_NAMES = {"grep": ("--binary",), "du": ("--time",)}
# grep under its other names.
_GREPS = ("grep", "egrep", "fgrep", "rgrep")

_POWER = ("shutdown", "reboot", "poweroff", "halt")
# find actions that run, delete or write rather than only list.
_FIND_ACTIONS = ("-exec", "-execdir", "-ok", "-okdir", "-delete",
                 "-fprint", "-fprint0", "-fprintf", "-fls")
_SHELLS = ("sh", "bash", "zsh", "dash", "ksh", "fish")
_DOWNLOADERS = ("curl", "wget", "fetch")
_PKG_MANAGERS = ("apt", "apt-get", "dnf", "yum", "pacman", "pip", "pip3",
                 "npm", "pnpm", "yarn", "brew", "snap", "gem", "cargo")


def _protect_quoted(command: str) -> str:
    """``command`` with each glob, brace and tilde character that bash takes
    literally (quoted, or escaped with a backslash) swapped for its stand-in."""
    out, quote, i = [], "", 0
    while i < len(command):
        ch = command[i]
        if quote == "'":
            quote = "" if ch == "'" else quote
            out.append(ch if ch == "'" else _PROTECT.get(ch, ch))
        elif ch == "\\" and i + 1 < len(command):
            out += [ch, _PROTECT.get(command[i + 1], command[i + 1])]
            i += 1
        elif quote == '"':
            quote = "" if ch == '"' else quote
            out.append(ch if ch == '"' else _PROTECT.get(ch, ch))
        else:
            quote = ch if ch in "'\"" else ""
            out.append(ch)
        i += 1
    return "".join(out)


def _literal(word: str) -> str:
    """A lexed word as the command sees it (stand-ins back to their characters)."""
    return word.translate(_UNPROTECT)


def _globs(word: str) -> bool:
    """Whether bash would glob-expand this lexed word."""
    return any(ch in word for ch in _GLOB_CHARS)


def _lex(command: str) -> list:
    """Operator-aware tokenisation of _protect_quoted(command). Raises
    ValueError on unbalanced quotes."""
    # shlex treats a newline as whitespace, but the shell runs each line as
    # its own command; split on it like ";" so every line is classified.
    command = command.replace("\r", "\n").replace("\n", " ; ")
    lexer = shlex.shlex(_protect_quoted(command), posix=True, punctuation_chars=True)
    lexer.whitespace_split = True
    # Bash only starts a comment at the start of a word ("ok#;id" runs id),
    # so never let shlex drop text as a comment.
    lexer.commenters = ""
    return list(lexer)


def _is_operator(token: str) -> bool:
    return bool(token) and all(ch in "();<>|&" for ch in token)


def _segmentize(tokens: list) -> tuple:
    """Split tokens into sub-command word lists, redirections, and whether a
    pipe is present. Operators are consumed, not kept as words."""
    segments: list = []
    redirs: list = []
    current: list = []
    pipe = False
    i = 0
    while i < len(tokens):
        tok = tokens[i]
        if tok not in _SEPARATORS and tok not in _REDIRECTIONS and _is_operator(tok):
            # An operator spelling not listed above (">|", "&>>", "<>", "|&",
            # ";;" ...): treat it as a redirection if it has < or >, else as a
            # separator, so it is never read as an ordinary argument.
            if "<" in tok or ">" in tok:
                redirs.append((">" if ">" in tok else "<",
                               tokens[i + 1] if i + 1 < len(tokens) else ""))
                i += 2
                continue
            tok = "|" if "|" in tok else ";"
        if tok in ("|", "||"):
            pipe = True
        if tok in _SEPARATORS:
            if current:
                segments.append(current)
                current = []
            i += 1
            continue
        if tok in _REDIRECTIONS:
            target = tokens[i + 1] if i + 1 < len(tokens) else ""
            redirs.append((tok, target))
            i += 2
            continue
        current.append(tok)
        i += 1
    if current:
        segments.append(current)
    return segments, redirs, pipe


def _basename(token: str) -> str:
    return os.path.basename(token.strip("'\""))


def _option_values(word: str) -> list | None:
    """What one option word could hand its command as a path: the value of
    ``--name=VALUE``, and for ``-abc...`` the rest of the word after each
    letter (``-fFILE`` is ``-f``'s value ``FILE``, ``-rnf/x`` ends in
    ``-f``'s ``/x``). None for a cluster too long to split."""
    if word.startswith("--"):
        return [word.split("=", 1)[1]] if "=" in word else []
    end = 1
    while end < len(word) and word[end].isascii() and word[end].isalnum():
        if end > _MAX_OPTION_CLUSTER:
            return None
        end += 1
    return [word[k:] for k in range(2, end + 1) if word[k:]]


def _operands(args: list) -> tuple:
    """The lexed words of a sub-command's arguments that its command could
    take as paths, and whether the guard found them all.

    Every argument (one that looks like an option may be the value of the
    one before it: ``date --file -/../.ssh/id``), the value after ``=`` in
    one (``dd if=FILE``), and every option's possible attached value
    (``_option_values``). A grep pattern is checked too: it could be a file."""
    words: list = []
    complete, options_done = True, False
    for word in args:   # shlex took out the quotes; any left are part of the name
        if not word:
            continue
        if options_done or word == "-" or not word.startswith("-"):
            words.append(word)
            if "=" in word:
                words.append(word.split("=", 1)[1])
            if options_done and word.startswith("-") and word != "-":
                # A "--" may have been an option's value: later words may
                # still be options with attached paths.
                values = _option_values(word)
                if values is None:
                    complete = False
                else:
                    words.extend(values)
        elif word == "--":
            options_done = True
            words.append(word)   # it may be the option before's value (wc --files0-from --)
        else:
            words.append(word)
            values = _option_values(word)
            if values is None:
                complete = False
            else:
                words.extend(values)
    return words, complete


def _paths(word: str) -> list:
    """The paths a lexed word may name for its command.

    Bash expands a leading ``~`` only where it isn't quoted (a quoted one is
    a stand-in here) and only at the start of a word or after the ``=`` of
    an assignment-shaped one; the program opens the rest as names relative
    to its working directory, so ``"~/x"`` is ``./~/x``. A word starting
    with ``~`` is checked both ways: as the home where bash expands it
    (resolve() does that) and as the literal name, so a value such as
    ``--file=~/x``, which bash leaves as it is, is checked where it leads."""
    literal = _literal(word)
    if not literal.startswith("~"):
        return [literal]
    if word.startswith("~"):   # raw: maybe expanded, maybe not (an option's value)
        return [literal, "./" + literal]
    return ["./" + literal]    # quoted: literal, as bash takes it


def _sensitive_word(policy: Policy, word: str, cwd: str) -> str | None:
    """The sensitive path a lexed word reaches, if any. A word bash would
    glob-expand is matched by its names alone (``may_glob_sensitive``)."""
    for path in _paths(word):
        if _globs(word):
            if policy.may_glob_sensitive(path, cwd) or _under(
                    (policy.lexical(path, cwd),), set(policy.sensitive_paths)):
                return path
        elif policy.is_sensitive(path, cwd):
            return path
    return None


def _getopt(first: str, args: list) -> tuple:
    """GNU getopt's reading of ``args`` for a tool in ``_VALUE_OPTIONS``: the
    short option letters, the long option names, the options' values, the
    operands, and each value with the option it was given to (``("-d",
    "recurse")``). Options may follow operands, until ``--``; a long option
    may be any unambiguous prefix of its name, and an exact name is that
    option."""
    short_value, long_value = _VALUE_OPTIONS[first]
    no_value = _NO_VALUE_NAMES.get(first, ())
    letters, names, values, operands, given = [], [], [], [], []
    i = 0
    while i < len(args):
        word = args[i]
        i += 1
        if word == "--":
            operands.extend(args[i:])
            break
        if word.startswith("--"):
            name, eq, value = word.partition("=")
            names.append(name)
            if eq:
                values.append(value)
                given.append((name, value))
            elif name not in no_value and len(name) > 2 and any(opt.startswith(name) for opt in long_value):
                if i < len(args):
                    values.append(args[i])
                    given.append((name, args[i]))
                    i += 1
        elif word.startswith("-") and word != "-":
            for k in range(1, len(word)):
                letters.append(word[k])
                if word[k] in short_value:
                    if word[k + 1:]:
                        values.append(word[k + 1:])
                        given.append(("-" + word[k], word[k + 1:]))
                    elif i < len(args):
                        values.append(args[i])
                        given.append(("-" + word[k], args[i]))
                        i += 1
                    break
        else:
            operands.append(word)
    return letters, names, values, operands, given


def _named(names: list, option: str) -> bool:
    """Whether one of the long option names given is ``option`` or its prefix."""
    return any(len(name) > 2 and option.startswith(name) for name in names)


def _find_expression(word: str, leading: bool) -> bool:
    """Whether find reads ``word`` as the start of its expression rather than
    a starting point (findutils' looks_like_expression): "-name" but not "-",
    and "(", "!" and, after a starting point, ")" and ","; ",/x" or ")x" is a
    path. Unsure forms count as paths: they are checked either way."""
    if word.startswith("-"):
        return len(word) > 1
    if word in (")", ","):
        return not leading
    return word in ("(", "!")


def _walk_starts(first: str, args: list, cwd: str) -> list:
    """Where a command that walks a directory tree starts, or [] if it
    doesn't walk one.

    ``grep -r`` (or ``-d recurse``), ``ls -R``, ``du`` (but not ``du -s``)
    and ``find`` read or list everything below where they start, without
    following the links they meet; one that follows them (``grep -R``,
    ``find -L``, ``ls -RL``, ``du -L``) could reach anywhere: "/". Otherwise:
    their operands, or the working directory without one (a grep needs one
    besides its pattern unless ``-e`` or ``-f`` gives that). Option values
    count as starts too, in case the guard took an operand for one. Names
    read from a file (``-files0-from``) could be anywhere: "/"."""
    if first == "find":
        # -files0-from: starting points read from a file; -L/-follow: every
        # link met on the way is followed, so the walk can go anywhere.
        if any(word.startswith("-files0-from") or word in ("-L", "-follow") for word in args):
            return ["/"]
        i = 0
        while i < len(args) and (args[i] in ("-H", "-L", "-P", "-D") or args[i].startswith("-O")):
            i += 2 if args[i] == "-D" else 1
        if i < len(args) and args[i] == "--":
            i += 1
        starts = []
        while i < len(args) and not _find_expression(args[i], leading=not starts):
            starts.append(args[i])
            i += 1
        return starts or [cwd]
    if first not in _VALUE_OPTIONS:
        return []
    letters, names, values, operands, given = _getopt(first, args)
    known_letters, known_names = _KNOWN_OPTIONS[first]
    if (any(letter not in known_letters for letter in letters)
            or any(not any(len(name) > 2 and option.startswith(name) for option in known_names)
                   for name in names if name != "--")):
        return ["/"]   # an option the guard doesn't know: it can't tell what is a path
    short = "".join(letters)   # an attached value's letters (grep -eERROR) aren't options
    files = operands
    if first == "grep":
        if "R" in short or _named(names, "--dereference-recursive"):
            return ["/"]   # follows every link it meets
        # -d ACTION (--directories): any unambiguous abbreviation of
        # "recurse" (rec ...), however the value is given (-drec, -d rec).
        actions = [value for option, value in given
                   if option == "-d" or (len(option) > 2 and "--directories".startswith(option))]
        walks = ("r" in short or _named(names, "--recursive")
                 or any(len(action) > 2 and "recurse".startswith(action) for action in actions))
        if not ("e" in letters or "f" in letters or _named(names, "--regexp") or _named(names, "--file")):
            files = operands[1:]   # the first is the pattern
    elif first == "ls":
        walks = "R" in short or _named(names, "--recursive")
        if walks and ("L" in short or _named(names, "--dereference")):
            return ["/"]
    else:   # du
        if _named(names, "--files0-from"):
            return ["/"]
        if "L" in short or _named(names, "--dereference"):
            return ["/"]
        walks = not ("s" in letters or _named(names, "--summarize"))
    if not walks:
        return []
    return files + values + ([] if files else [cwd])


def _classify_segment(policy: Policy, lexed: list, cwd: str) -> RuleDecision:
    """Decide one sub-command (already split on operators) in isolation."""
    if not lexed:
        return RuleDecision(policy.default_shell_action, "empty sub-command")
    tokens = [_literal(t) for t in lexed]
    words = [_basename(t) for t in tokens]
    first = words[0]

    if first in _POWER:
        return RuleDecision(BLOCK, f"{first} is blocked")

    if any(w == "mkfs" or w.startswith("mkfs.") for w in words):
        return RuleDecision(BLOCK, "mkfs is blocked")

    if "dd" in words:
        for token in tokens:
            if token.strip("'\"").startswith("of=/dev/"):
                return RuleDecision(BLOCK, "dd writing to a device is blocked")

    # Any argument or option value that resolves to a sensitive path blocks
    # the command: a bare name is a file in cwd as much as ./name is. Only a
    # word bash expands is matched as a glob ('.*' quoted is a pattern); an
    # unquoted glob is never allowed (_fully_validatable).
    operands, complete = _operands(lexed[1:])
    for word in operands:
        reached = _sensitive_word(policy, word, cwd)
        if reached is not None:
            return RuleDecision(BLOCK, f"command touches sensitive path {reached}")
        if not _globs(word) and any(policy.per_process(path, cwd) for path in _paths(word)):
            complete = False

    if "rm" in words:
        idx = words.index("rm")
        args = tokens[idx + 1:]
        short_flags = "".join(a[1:] for a in args if a.startswith("-") and not a.startswith("--"))
        long_flags = [a for a in args if a.startswith("--")]
        targets = [a for a in args if not a.startswith("-")]
        recursive = "r" in short_flags or "R" in short_flags or "--recursive" in long_flags
        if recursive:
            homes = _reached([policy.home])
            for raw_target in targets:
                target = (policy.lexical if _globs(raw_target) else policy.resolve)(raw_target, cwd)
                if (target in ("/", "/*") or target in homes
                        or any(home.startswith(target.rstrip("/") + "/") for home in homes)):
                    return RuleDecision(BLOCK, f"recursive delete of {raw_target} is blocked")
        return RuleDecision(CONFIRM, "delete is irreversible and a reversible alternative "
                                     "(move to trash) may exist; confirmation required")

    if "mv" in words or "rmdir" in words:
        return RuleDecision(CONFIRM, "move/remove is hard to undo; confirmation required")

    if first in _PKG_MANAGERS and ("install" in words or (first in ("npm", "pnpm", "yarn") and "i" in words)):
        return RuleDecision(CONFIRM, "package installation changes the system; "
                                     "confirmation required")

    if not complete:
        return RuleDecision(CONFIRM, "a path or option the guard can't follow; "
                                     "confirmation required")

    # A path names whatever file is there (/tmp/x/cat), not the allowlisted
    # command; only a bare name is looked up in the executor's system PATH.
    bare = tokens[0] == first

    if first == "systemctl":
        sub = words[1] if len(words) > 1 else ""
        if bare and sub in policy.readonly_systemctl:
            return RuleDecision(ALLOW, f"read-only command: systemctl {sub}")
        return RuleDecision(CONFIRM, f"systemctl {sub} may change the system; confirmation required")

    if any(word.lstrip("-").startswith("files0-from") for word in lexed[1:] if word.startswith("-")):
        # File names read from a file (wc, du, find): the guard can't see them.
        return RuleDecision(CONFIRM, "names read from a file the guard can't check; confirmation required")

    if first == "find" and any(t in _FIND_ACTIONS for t in tokens):
        return RuleDecision(CONFIRM, "find that runs, deletes or writes; confirmation required")

    if first in _GREPS:   # rgrep is grep -r
        starts = _walk_starts("grep", (["-r"] if first == "rgrep" else []) + lexed[1:], cwd)
    else:
        starts = _walk_starts(first, lexed[1:], cwd)
    # A glob start is never allowed anyway, so only names are followed here.
    walked = [path for start in starts if start == cwd or not _globs(start) for path in _paths(start)]
    if any(policy.walks_into_sensitive(start, cwd) for start in walked):
        return RuleDecision(CONFIRM, f"{first} would walk into a sensitive path; "
                                     "confirmation required")

    if first == "mount" and len(tokens) > 1:
        # Bare `mount` lists the mounts; with arguments it mounts something.
        return RuleDecision(CONFIRM, "mount with arguments changes the system; confirmation required")

    if bare and first in policy.readonly_commands:
        return RuleDecision(ALLOW, f"read-only command: {first}")

    return RuleDecision(policy.default_shell_action,
                        "shell command is not on the read-only allowlist" if bare else
                        "a command named by its path is not on the read-only allowlist")


def _fully_validatable(command: str, segments: list, redirs: list, pipe: bool) -> bool:
    """Whether the validator can account for the *whole* command line.

    Only a single simple sub-command with no operators, redirections,
    pipes, substitutions or expansions the guard can't follow is eligible
    for ``allow``; everything else is at most ``confirm``. This is what keeps
    the guard from failing open. An unquoted glob is never allowed: what it
    becomes depends on the file system, which the guard doesn't read for it
    (``find . -???? ...`` is ``find . -exec ...`` once files named so exist).
    The characters the guard marks quoted text with (``_PROTECT``) typed in
    the command itself would be read as what they stand for, so a command
    with any is never allowed.
    """
    if len(segments) != 1 or redirs or pipe:
        return False
    if any(ch in command for ch in _UNVALIDATABLE_CHARS) or any(ch in _STAND_INS for ch in command):
        return False
    for word in segments[0]:
        if "{" in word or "}" in word or _globs(word) or _HIDDEN_TILDE.search(word):
            return False
    return True


def _check_system_run(policy: Policy, command: str, cwd: str) -> RuleDecision:
    cmd = command or ""

    # Cap the input *before* any tokenising or matching.
    if len(cmd) > policy.max_command_chars:
        return RuleDecision(CONFIRM, "command is longer than the guard inspects; "
                                     "confirmation required")

    # User-supplied literal block list (raw-substring, by design).
    for needle in policy.extra_block_substrings:
        if needle and needle in cmd:
            return RuleDecision(BLOCK, f"command matches blocked substring {needle!r} (policy)")

    try:
        tokens = _lex(cmd)
    except ValueError:
        # Unbalanced quotes etc.: we could not parse it, so we cannot vouch
        # for it — confirm rather than allow.
        return RuleDecision(CONFIRM, "command could not be parsed (unbalanced quotes); "
                                     "confirmation required")
    if not tokens:
        return RuleDecision(policy.default_shell_action, "empty command")

    # Bare file names are relative to cwd, so a sensitive cwd taints them all.
    if policy.is_sensitive(cwd):
        return RuleDecision(BLOCK, f"working directory {cwd} is a sensitive path")

    segments, redirs, pipe = _segmentize(tokens)
    all_words = [_basename(_literal(t)) for seg in segments for t in seg]

    if policy.block_sudo and "sudo" in all_words:
        return RuleDecision(BLOCK, "sudo is blocked by the default policy")

    # Piping a remote download straight into a shell interpreter.
    if pipe:
        firsts = [_basename(_literal(seg[0])) for seg in segments if seg]
        if any(f in _SHELLS for f in firsts) and any(f in _DOWNLOADERS for f in firsts):
            return RuleDecision(BLOCK, "piping a remote download into a shell is blocked")

    # Redirections that write into a sensitive or system path.
    for op, target in redirs:
        if op in _WRITE_REDIRECTIONS and target:
            word = target
            if _sensitive_word(policy, word, cwd) is not None:
                return RuleDecision(BLOCK, f"redirection writes to sensitive path {_literal(word)}")
            for path in _paths(word):
                if (_under((policy.lexical(path, cwd),), set(policy.system_write_paths)) if _globs(word)
                        else policy.is_system_write(path, cwd)):
                    return RuleDecision(BLOCK, f"redirection writes to system path {_literal(word)}")

    # Worst sub-command decision wins.
    action, reason = ALLOW, "read-only command"
    for seg in segments:
        decision = _classify_segment(policy, seg, cwd)
        if _SEVERITY[decision.action] > _SEVERITY[action]:
            action, reason = decision.action, decision.reason

    # No fail-open: only a fully accountable command line may be allowed.
    if action == ALLOW and not _fully_validatable(cmd, segments, redirs, pipe):
        return RuleDecision(CONFIRM, "command combines shell features the guard cannot "
                                     "fully validate; confirmation required")
    return RuleDecision(action, reason)


def _system_run_cwd(policy: Policy, params: dict) -> str:
    # The executor's own rule: any cwd that isn't empty is used as given,
    # spaces and all (Executor.system_run: cwd or home).
    raw = params.get("cwd")
    if isinstance(raw, str) and raw:
        return policy.resolve(raw, cwd=policy.home)
    return policy.home


def evaluate(policy: Policy, command: str, params: dict) -> RuleDecision:
    """Layer 1 decision for one gadget command."""
    params = params or {}
    if command == "device.health":
        return RuleDecision(ALLOW, "device.health is always allowed")
    if command == "system.run":
        cwd = _system_run_cwd(policy, params)
        decision = _check_system_run(policy, str(params.get("command") or ""), cwd)
        raw_cwd = params.get("cwd")
        if decision.action != BLOCK and raw_cwd and (
                not isinstance(raw_cwd, str) or not raw_cwd.startswith("/") or policy.per_process(raw_cwd)):
            # The executor takes a relative cwd from its own, not the home:
            # the block rules still apply, but nothing is allowed.
            return RuleDecision(CONFIRM, "the working directory is not one the guard can "
                                         "follow; confirmation required")
        return decision
    if command in ("file.read", "file.write"):
        raw = str(params.get("path") or "")
        if not raw:
            return RuleDecision(ALLOW, "no path; the executor will reject the call")
        # file.read / file.write take an absolute path, but resolve defensively
        # against the account home so a relative path or ".." cannot dodge the
        # sensitive/system checks.
        if policy.is_sensitive(raw, policy.home):
            return RuleDecision(BLOCK, f"{command} on sensitive path {raw} is blocked")
        if policy.per_process(raw, policy.home):
            return RuleDecision(CONFIRM, f"{command} through {raw}, which the guard can't "
                                         "follow; confirmation required")
        if command == "file.write":
            # A write replaces the entry itself (a link there, not its target).
            written = policy.entry(raw, policy.home)
            if policy.is_system_write(raw, policy.home):
                return RuleDecision(BLOCK, f"write to system path {raw} is blocked")
            if policy.in_home(written):
                return RuleDecision(ALLOW, "single file write inside the account home")
            return RuleDecision(CONFIRM, f"write outside the account home ({raw}); "
                                         "confirmation required")
        return RuleDecision(ALLOW, "file read on a non-sensitive path")
    # Owner drop-in commands (commands.d) are configured by the device owner;
    # anything else is rejected by the executor.
    return RuleDecision(ALLOW, f"{command} is not a shell or file command; not inspected")
