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

These rules need no knowledge of what the user asked for. There are two
kinds:

- **Block rules**, a deny-list: sudo, destructive commands, reads of
  credential paths, writes to system areas. They look at every word of every
  sub-command of a shell command, best effort. One they miss is still never
  allowed, only confirmed.
- **The allow rule**: a shell command runs without confirmation only when it
  is a *literal* command line the guard can read without modelling the
  shell: a bare command name from a short table (``LITERAL_COMMANDS``),
  flags that exactly match that command's in the table, and plain path
  operands that exist and are outside the sensitive paths. A character the
  shell would interpret (quotes, escapes, comments, globs, ``~``, ``$``,
  operators, redirections) means confirm, and so does a command that walks
  or searches a tree (``find``, ``grep``, ``du``, ``tar``, ``rsync``).

Paths are followed as the kernel follows them, each link as it is reached and
``..`` after it (``_walk``). A path the guard can't follow to the end (it
doesn't exist, a directory can't be searched, a link names the opening
process) is never allowed. The service runs this layer as the account
commands run as (``service.AccountEvaluator``), so the guard sees what the
command would see.
"""

from __future__ import annotations

import dataclasses
import fnmatch
import json
import os
import re
import shlex
import stat
import sys
from dataclasses import dataclass, field

ALLOW = "allow"
CONFIRM = "confirm"
BLOCK = "block"

_SEVERITY = {ALLOW: 0, CONFIRM: 1, BLOCK: 2}

# Upper bound on the shell command length the guard will inspect. Anything
# longer is not parsed or matched (that work would be unbounded); it is
# ``confirm``-ed instead. Overridable with ``max_command_chars`` in policy.json.
DEFAULT_MAX_COMMAND_CHARS = 16 * 1024

_NUMBER = re.compile(r"[0-9]{1,9}")


def _flags(*names: str) -> dict:
    return dict.fromkeys(names)


# The commands the allow rule knows: for each, its flags (each mapped to the
# pattern its value, the next word, must match, or None for a flag that takes
# none) and what its operands are ("paths", "text" that names no file, or
# "none"). A flag is matched exactly: no abbreviations, no attached values,
# no combined short flags but those listed.
LITERAL_COMMANDS = {
    "ls": (_flags("-l", "-a", "-A", "-h", "-1", "-t", "-r", "-S", "-d", "-F", "-i",
                  "-la", "-al", "-lh", "-hl", "-lah", "-lha", "-alh", "-ahl", "-hal", "-hla",
                  "-lt", "-ltr", "-lS"), "paths"),
    "cat": (_flags("-n", "-b", "-A", "-E", "-T", "-v", "-s"), "paths"),
    "head": ({"-n": _NUMBER, "-c": _NUMBER, "-q": None, "-v": None}, "paths"),
    "tail": ({"-n": _NUMBER, "-c": _NUMBER, "-q": None, "-v": None}, "paths"),
    "wc": (_flags("-l", "-w", "-c", "-m", "-L"), "paths"),
    "stat": ({}, "paths"),
    "df": (_flags("-h", "-H", "-T", "-i", "-k", "-hT", "-Th"), "paths"),
    "free": (_flags("-h", "-m", "-g", "-k", "-b", "-t", "-w"), "none"),
    "uptime": (_flags("-p", "-s"), "none"),
    "date": (_flags("-u", "-R", "-I"), "none"),   # an operand would set the clock
    "pwd": (_flags("-P", "-L"), "none"),
    "whoami": ({}, "none"),
    "hostname": (_flags("-f", "-s", "-I", "-i", "-d"), "none"),   # an operand would set it
    "uname": (_flags("-a", "-s", "-n", "-r", "-v", "-m", "-o"), "none"),
    "lsblk": (_flags("-f", "-l", "-a"), "none"),
    "ps": (_flags("-e", "-f", "-ef", "-A"), "none"),
    "mount": ({}, "none"),                         # with arguments it mounts something
    "echo": (_flags("-n"), "text"),
}

# Commands that walk or search a tree: what they read depends on everything
# below where they start, which the guard doesn't follow. Always confirmed.
_TREE_COMMANDS = ("find", "grep", "egrep", "fgrep", "rgrep", "zgrep", "du", "tar", "rsync",
                  "tree", "locate")

# Every character of a literal command line. Anything else is something the
# shell may interpret: quotes, \, #, ~, globs, $, `, operators, redirections,
# braces, !, tabs, newlines, anything outside ASCII.
_LITERAL_LINE = re.compile(r"[A-Za-z0-9 ._/@%+,:=-]*")
_UNIT_NAME = re.compile(r"[A-Za-z0-9@][A-Za-z0-9@._:-]*")


def worse(a: str, b: str) -> str:
    return a if _SEVERITY[a] >= _SEVERITY[b] else b


@dataclass(frozen=True)
class RuleDecision:
    action: str
    reason: str
    by_default: bool = False   # the policy's default action, not a specific rule


DEFAULT_POLICY = {
    "block_sudo": True,
    # Paths a gadget command may never read or write. "~" is expanded
    # against the account's home directory.
    "sensitive_paths": ["/var/lib/musegadget/", "/var/lib/musegadget-guard/", "~/.local/share/musegadget/", "~/.ssh/",
                        "/etc/shadow"],
    # Prefixes a gadget command may never write to.
    "system_write_paths": ["/etc/", "/opt/musegadget/", "/opt/musegadget-guard/", "~/.config/systemd/user/", "/usr/"],
    # The literal commands (LITERAL_COMMANDS) the allow rule may allow. A
    # name the table doesn't have is ignored: the guard doesn't know its flags.
    "readonly_commands": sorted(LITERAL_COMMANDS),
    # systemctl subcommands that only read state.
    "readonly_systemctl": ["status", "is-active", "is-enabled", "show", "cat"],
    # Extra substrings that always block a shell command (user policy).
    "extra_block_substrings": [],
    # Action for a literal shell command no rule recognises.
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
    path: str = ""   # the policy file it was loaded from, as named, if any

    @classmethod
    def from_dict(cls, data: dict, home: str = "") -> "Policy":
        merged = dict(DEFAULT_POLICY)
        merged.update({k: v for k, v in (data or {}).items() if k in DEFAULT_POLICY})
        # Kept as configured, not normalised: ".." after a link goes up from
        # where the link leads, and the links are followed at each check.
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

    def joined(self, path: str, cwd: str = "") -> str:
        """``path`` made absolute: ``~`` and ``~/`` against the account home,
        anything else relative against ``cwd`` (default: the home)."""
        if path == "~":
            return self.home
        if path.startswith("~/"):
            return os.path.join(self.home, path[2:].lstrip("/"))
        return path if path.startswith("/") else os.path.join(cwd or self.home, path)

    def is_sensitive(self, path: str, follow_last: bool = True) -> bool:
        """Whether an absolute ``path`` names an entry in a sensitive path (a
        link inside ``~/.ssh`` is in ``~/.ssh``) or, with ``follow_last``,
        leads into one."""
        return _under(_forms(path, follow_last), _prefix_forms(self.sensitive_paths))

    def is_system_write(self, entry: str) -> bool:
        return _under(_forms(entry, follow_last=False), _prefix_forms(self.system_write_paths))

    def in_home(self, entry: str) -> bool:
        return _under(_forms(entry, follow_last=False), _prefix_forms([self.home]), strictly=True)

    def may_glob_sensitive(self, pattern: str) -> bool:
        """Whether a glob (``*``, ``?``, ``[``) could expand onto a sensitive
        path, by its names alone (``~/.ss?/id_rsa``, ``/etc/sha*``). As in
        the shell, a wildcard does not match a leading dot unless the pattern
        has one."""
        parts = [p for p in os.path.normpath(pattern).split("/") if p]
        for prefix in _prefix_forms(self.sensitive_paths):
            want = [p for p in prefix.split("/") if p]
            if len(parts) >= len(want) and all(
                    fnmatch.fnmatchcase(name, pat) and (not name.startswith(".") or pat.startswith("."))
                    for name, pat in zip(want, parts)):
                return True
        return False


def _absolute(path: str) -> str:
    """``path`` made absolute without normalising it (``os.path.abspath``
    would drop the ".." after a link before the link is followed)."""
    return path if os.path.isabs(path) else os.path.join(os.getcwd(), path)


# -- following paths -------------------------------------------------------------

FOUND, MISSING, UNKNOWN = "found", "missing", "unknown"

# Links whose target depends on the process that follows them: /proc/self and
# /proc/thread-self, the links in /proc/<pid> (and /proc/<pid>/task/<tid>),
# and those in /dev.
_PROC_LINKS = frozenset({"cwd", "root", "exe", "fd", "fdinfo", "map_files"})
_DEV_LINKS = frozenset({"fd", "stdin", "stdout", "stderr"})
_MAX_LINKS = 40   # the kernel's limit on links in one lookup


def _per_process_link(parts: list, name: str) -> bool:
    if parts == ["dev"]:
        return name in _DEV_LINKS
    if parts == ["proc"]:
        return name in ("self", "thread-self")
    return (name in _PROC_LINKS and parts[:1] == ["proc"]
            and (len(parts) == 2 or (len(parts) == 4 and parts[2] == "task")))


def _walk(path: str) -> tuple:
    """Follow an absolute path as the kernel does: each link as it is reached
    and ``..`` after it. Returns ``(path reached, state)``:

    - FOUND: every component exists;
    - MISSING: one doesn't; the rest of the path is taken by its names;
    - UNKNOWN: the guard couldn't follow it (a directory it can't search, a
      link it can't read, a link that names the process following it, too
      many links); the path is None.
    """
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
            return None, UNKNOWN
        current = "/" + "/".join(parts + [name])
        try:
            info = os.lstat(current)
        except FileNotFoundError:
            rest = [n for n in todo[::-1]]
            if ".." in rest:
                # Made later (create_parents), the missing name could lead
                # anywhere before the "..": the rest can't be taken by its names.
                return None, UNKNOWN
            return "/" + "/".join(_lexical(parts + [name] + rest)), MISSING
        except (OSError, ValueError):
            return None, UNKNOWN
        if not stat.S_ISLNK(info.st_mode):
            parts.append(name)
            continue
        links += 1
        try:
            target = os.readlink(current)
        except OSError:
            return None, UNKNOWN
        if links > _MAX_LINKS:
            return None, UNKNOWN
        if target.startswith("/"):
            parts = []
        todo.extend(n for n in reversed(target.split("/")) if n not in ("", "."))
    return "/" + "/".join(parts), FOUND


def _lexical(names: list) -> list:
    out: list = []
    for name in names:
        if name in ("", "."):
            continue
        if name == "..":
            if out:
                out.pop()
            continue
        out.append(name)
    return out


def _entry(path: str) -> tuple:
    """The directory entry ``path`` names, its own last link not followed
    (what a rename onto it replaces), and the state of its directory."""
    head, tail = os.path.split(path.rstrip("/") or "/")
    if tail in ("", ".", ".."):
        return _walk(path)
    directory, state = _walk(head)
    if directory is None:
        return None, state
    return directory.rstrip("/") + "/" + tail, state


def _forms(path: str, follow_last: bool = True) -> tuple:
    """The paths ``path`` stands for when it is matched against configured
    ones: by its names, its entry and, with ``follow_last``, where it leads.
    A form the guard can't follow is left out; the names are always there."""
    forms = ["/" + "/".join(_lexical(path.split("/")))]
    entry = _entry(path)[0]
    if entry is not None:
        forms.append(entry)
    if follow_last:
        reached = _walk(path)[0]
        if reached is not None:
            forms.append(reached)
    return tuple(forms)


def _prefix_forms(prefixes: list) -> set:
    """Each configured path by its names, and followed through its links now
    (a protected directory that becomes a link later stays protected)."""
    forms = set()
    for prefix in prefixes:
        forms.update(_forms(prefix))
    return forms


def _under(paths: tuple, prefixes: set, strictly: bool = False) -> bool:
    """Whether a path is one of the prefixes (unless ``strictly``) or below one."""
    return any((path == prefix.rstrip("/") and not strictly) or path.startswith(prefix.rstrip("/") + "/")
               for path in paths for prefix in prefixes)


def default_policy_path() -> str:
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "policy.json")


def load_policy(path: str | None = None, home: str = "") -> Policy:
    """Load the policy file ``path`` names or, when it names none, the
    policy.json next to this module; with neither, the built-in defaults.
    A named file that doesn't exist raises FileNotFoundError: the built-in
    defaults never stand in for the owner's own rules. JSON is used so the
    guard needs no dependency beyond the standard library."""
    candidate = path or default_policy_path()
    if not path and not os.path.exists(candidate):
        return Policy.from_dict({}, home=home)
    try:
        with open(candidate, encoding="utf-8") as fh:
            data = json.load(fh)
    except FileNotFoundError as exc:
        raise FileNotFoundError(f"the policy file {candidate} doesn't exist; the guard won't "
                                "use its built-in policy in its place") from exc
    policy = Policy.from_dict(data, home=home)
    policy.path = _absolute(candidate)   # as named: the install check follows it
    return policy


# -- block rules -------------------------------------------------------------------

# With ``punctuation_chars`` the lexer emits these as their own tokens and
# groups runs, so "&&", "||" and ">>" arrive whole.
_SEPARATORS = {";", "&", "&&", "|", "||", "(", ")", "\n"}
_REDIRECTIONS = {">", ">>", "<", "<<", ">&", "&>", "<<<"}
_WRITE_REDIRECTIONS = {">", ">>", ">&", "&>"}

_POWER = ("shutdown", "reboot", "poweroff", "halt")
# find actions that run, delete or write rather than only list.
_FIND_ACTIONS = ("-exec", "-execdir", "-ok", "-okdir", "-delete",
                 "-fprint", "-fprint0", "-fprintf", "-fls")
_SHELLS = ("sh", "bash", "zsh", "dash", "ksh", "fish")
_DOWNLOADERS = ("curl", "wget", "fetch")
_PKG_MANAGERS = ("apt", "apt-get", "dnf", "yum", "pacman", "pip", "pip3",
                 "npm", "pnpm", "yarn", "brew", "snap", "gem", "cargo")


def _lex(command: str) -> list:
    """Operator-aware tokenisation for the block rules. Raises ValueError on
    unbalanced quotes."""
    # shlex treats a newline as whitespace, but the shell runs each line as
    # its own command; split on it like ";" so every line is looked at.
    command = command.replace("\r", "\n").replace("\n", " ; ")
    lexer = shlex.shlex(command, posix=True, punctuation_chars=True)
    lexer.whitespace_split = True
    lexer.commenters = ""   # look at commented-out words too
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
            # ";;" ...): a redirection if it has < or >, else a separator.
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
            redirs.append((tok, tokens[i + 1] if i + 1 < len(tokens) else ""))
            i += 2
            continue
        current.append(tok)
        i += 1
    if current:
        segments.append(current)
    return segments, redirs, pipe


def _candidates(word: str) -> list:
    """The paths one word may name, for the block rules: the word, the value
    after "=" in it, and what follows the option letters of an option word
    (``-f/etc/shadow``)."""
    found = [word]
    if "=" in word:
        found.append(word.split("=", 1)[1])
    if word.startswith("-"):
        for mark in ("/", "~"):
            if mark in word:
                found.append(word[word.index(mark):])
    return [c for c in found if c]


def _touches_sensitive(policy: Policy, word: str, cwd: str) -> bool:
    for candidate in _candidates(word):
        path = policy.joined(candidate, cwd)
        if any(ch in candidate for ch in "*?["):
            if policy.may_glob_sensitive(path):
                return True
        elif policy.is_sensitive(path):
            return True
    return False


def _segment_rules(policy: Policy, tokens: list, cwd: str):
    """The block (and specific confirm) rules for one sub-command."""
    words = [os.path.basename(t) for t in tokens]
    first = words[0]
    if first in _POWER:
        return RuleDecision(BLOCK, f"{first} is blocked")
    if any(w == "mkfs" or w.startswith("mkfs.") for w in words):
        return RuleDecision(BLOCK, "mkfs is blocked")
    if "dd" in words and any(t.startswith("of=/dev/") for t in tokens):
        return RuleDecision(BLOCK, "dd writing to a device is blocked")
    for token in tokens:
        if _touches_sensitive(policy, token, cwd):
            return RuleDecision(BLOCK, f"command touches sensitive path {token}")
    if "rm" in words:
        args = tokens[words.index("rm") + 1:]
        recursive = any(a == "--recursive" or (a.startswith("-") and not a.startswith("--")
                                               and ("r" in a or "R" in a)) for a in args)
        if recursive:
            homes = {_walk(policy.home)[0] or policy.home, policy.home.rstrip("/")}
            for target in (a for a in args if not a.startswith("-")):
                joined = policy.joined(target, cwd)
                resolved = _walk(joined)[0] or joined
                # By its names and where it leads: "*" from / is "/*", as is
                # a home link to / followed by "/*".
                lexical = "/" + "/".join(_lexical(joined.split("/")))
                if (target in ("/", "/*") or resolved in ("/", "/*") or lexical in ("/", "/*")
                        or resolved in homes
                        or any(home.startswith(resolved.rstrip("/") + "/") for home in homes)):
                    return RuleDecision(BLOCK, f"recursive delete of {target} is blocked")
        return RuleDecision(CONFIRM, "delete is irreversible and a reversible alternative "
                                     "(move to trash) may exist; confirmation required")
    if "mv" in words or "rmdir" in words:
        return RuleDecision(CONFIRM, "move/remove is hard to undo; confirmation required")
    if first in _PKG_MANAGERS and ("install" in words or (first in ("npm", "pnpm", "yarn") and "i" in words)):
        return RuleDecision(CONFIRM, "package installation changes the system; confirmation required")
    if first == "systemctl" and (len(words) < 2 or words[1] not in policy.readonly_systemctl):
        sub = words[1] if len(words) > 1 else ""
        return RuleDecision(CONFIRM, f"systemctl {sub} may change the system; confirmation required")
    if first == "find" and any(t in _FIND_ACTIONS for t in tokens):
        return RuleDecision(CONFIRM, "find that runs, deletes or writes; confirmation required")
    return None


def _block_rules(policy: Policy, command: str, cwd: str):
    """BLOCK, a specific CONFIRM, or None when no rule fires."""
    try:
        tokens = _lex(command)
    except ValueError:
        return RuleDecision(CONFIRM, "command could not be parsed (unbalanced quotes); "
                                     "confirmation required")
    segments, redirs, pipe = _segmentize(tokens)
    all_words = [os.path.basename(t) for seg in segments for t in seg]
    if policy.block_sudo and "sudo" in all_words:
        return RuleDecision(BLOCK, "sudo is blocked by the default policy")
    if pipe:
        firsts = [os.path.basename(seg[0]) for seg in segments if seg]
        if any(f in _SHELLS for f in firsts) and any(f in _DOWNLOADERS for f in firsts):
            return RuleDecision(BLOCK, "piping a remote download into a shell is blocked")
    for op, target in redirs:
        if op in _WRITE_REDIRECTIONS and target:
            if _touches_sensitive(policy, target, cwd):
                return RuleDecision(BLOCK, f"redirection writes to sensitive path {target}")
            if policy.is_system_write(policy.joined(target, cwd)):
                return RuleDecision(BLOCK, f"redirection writes to system path {target}")
    found = None
    for seg in segments:
        decision = _segment_rules(policy, seg, cwd)
        if decision is not None and (found is None or _SEVERITY[decision.action] > _SEVERITY[found.action]):
            found = decision
    return found


# -- the allow rule --------------------------------------------------------------------


def _literal(policy: Policy, command: str, cwd: str | None) -> RuleDecision:
    """ALLOW for a literal command line from the table, else what it gets."""
    if not _LITERAL_LINE.fullmatch(command):
        return RuleDecision(CONFIRM, "the command uses characters the shell interprets "
                                     "(quotes, globs, ~, $, operators, ...); confirmation required")
    words = command.split()
    if not words:
        return RuleDecision(policy.default_shell_action, "empty command", by_default=True)
    name, args = words[0], words[1:]
    if name in _TREE_COMMANDS:
        return RuleDecision(CONFIRM, f"{name} walks or searches a tree; confirmation required")
    if name == "systemctl":
        if (args and args[0] in policy.readonly_systemctl
                and all(a == "--no-pager" or _UNIT_NAME.fullmatch(a) for a in args[1:])):
            return RuleDecision(ALLOW, f"read-only command: systemctl {args[0]}")
        return RuleDecision(CONFIRM, "systemctl with arguments the guard doesn't know; "
                                     "confirmation required")
    kind = _name_kind(policy, name)
    if kind == "unlisted" and (name in LITERAL_COMMANDS or "/" in name):
        # Taken off the list, or a path the policy doesn't list: never
        # allowed by a permissive default, still blocked by a strict one.
        return _not_listed(policy, name)
    if kind == "path":
        return _path_named(name)
    if name not in LITERAL_COMMANDS:
        if name in policy.readonly_commands:
            # The policy lists it, but the guard doesn't know its flags.
            return RuleDecision(CONFIRM, f"{name} is on the policy's list but not one the guard "
                                         "checks; confirmation required")
        return RuleDecision(policy.default_shell_action, "shell command is not on the read-only allowlist",
                            by_default=True)
    flags, operands = LITERAL_COMMANDS[name]
    paths = []
    i = 0
    while i < len(args):
        word = args[i]
        i += 1
        if word.startswith("-"):
            if word not in flags:
                return RuleDecision(CONFIRM, f"{name} {word} is not a flag the guard knows; "
                                             "confirmation required")
            pattern = flags[word]
            if pattern is not None:
                if i >= len(args) or not pattern.fullmatch(args[i]):
                    return RuleDecision(CONFIRM, f"{name} {word} needs a value the guard knows; "
                                                 "confirmation required")
                i += 1
            continue
        if operands == "none":
            return RuleDecision(CONFIRM, f"{name} takes no operands here; confirmation required")
        if operands == "paths":
            paths.append(word)
    if (paths or name == "ls") and cwd is None:
        # Paths are relative to it, and ls with no operand lists it.
        return RuleDecision(CONFIRM, "the working directory is not one the guard can follow; "
                                     "confirmation required")
    for word in paths:
        reached, state = _walk(os.path.join(cwd, word))
        if state != FOUND:
            return RuleDecision(CONFIRM, f"{word} is not a path the guard can follow; "
                                         "confirmation required")
        if policy.is_sensitive(reached) or policy.is_sensitive(os.path.join(cwd, word)):
            return RuleDecision(BLOCK, f"command touches sensitive path {word}")
    return RuleDecision(ALLOW, f"read-only command: {name}")


def _name_kind(policy: Policy, name: str) -> str:
    """How the policy lists a command word: "listed" (a bare name it
    lists), "path" (a path whose basename it lists: never allowed by that
    basename) or "unlisted". The same rule for a literal line and for each
    command of a line the shell interprets."""
    base = os.path.basename(name)
    if not (base in policy.readonly_commands or base in _TREE_COMMANDS or base == "systemctl"):
        return "unlisted"
    return "path" if "/" in name else "listed"


def _path_named(name: str) -> RuleDecision:
    return RuleDecision(CONFIRM, f"{name} is named by its path, not a bare name the guard checks; "
                                 "confirmation required")


def _not_listed(policy: Policy, name: str) -> RuleDecision:
    """A command the policy doesn't list: never allowed by a permissive
    default, still blocked by a strict one (main's rule)."""
    action = worse(policy.default_shell_action, CONFIRM)
    return RuleDecision(action, f"{name} is not on this policy's read-only list"
                                + ("" if action == BLOCK else "; confirmation required"), by_default=True)


def _segments(policy: Policy, command: str, cwd: str):
    """For a line the shell interprets: each command in it decided on its
    own (its specific rule, else the policy default when the policy doesn't
    list it), and the strictest of those, if any."""
    try:
        segments = _segmentize(_lex(command))[0]
    except ValueError:
        return None
    found = None
    for words in segments:
        if not words:
            continue
        decision = _segment_rules(policy, words, cwd)
        kind = _name_kind(policy, words[0])
        if decision is None and kind == "unlisted":
            decision = _not_listed(policy, words[0])
        elif decision is None and kind == "path":
            decision = _path_named(words[0])
        if decision is not None and (found is None or _SEVERITY[decision.action] > _SEVERITY[found.action]):
            found = decision
    return found


def _system_run_cwd(policy: Policy, raw) -> tuple:
    """The working directory the block rules use, as given (its own spelling
    and where it leads both count), and the one the allow rule resolves
    operands from (None: an empty, relative or unfollowable cwd). The
    executor runs from any cwd that isn't empty as given
    (Executor.system_run)."""
    if not raw:
        raw = policy.home
    if not isinstance(raw, str) or not raw.startswith("/"):
        return policy.joined(raw if isinstance(raw, str) else "", policy.home), None
    if not _LITERAL_LINE.fullmatch(raw) or " " in raw:
        # Taken as given, never decoded; but only a plain one is relied on.
        return raw, None
    reached, state = _walk(raw)
    if state != FOUND or not os.path.isdir(reached):
        return raw, None
    return raw, reached


def _check_system_run(policy: Policy, command: str, raw_cwd) -> RuleDecision:
    cmd = command or ""
    # Cap the input *before* any tokenising or matching.
    if len(cmd) > policy.max_command_chars:
        return RuleDecision(CONFIRM, "command is longer than the guard inspects; "
                                     "confirmation required")
    # User-supplied literal block list (raw-substring, by design).
    for needle in policy.extra_block_substrings:
        if needle and needle in cmd:
            return RuleDecision(BLOCK, f"command matches blocked substring {needle!r} (policy)")
    cwd, followed = _system_run_cwd(policy, raw_cwd)
    # Bare file names are relative to cwd, so a sensitive cwd taints them all.
    if policy.is_sensitive(cwd):
        return RuleDecision(BLOCK, f"working directory {cwd} is a sensitive path")
    # An explicit block wins over everything; a specific rule's confirm wins
    # over the policy's default (as on main); the default then applies to a
    # command the policy doesn't list.
    ruled = _block_rules(policy, cmd, cwd)
    if ruled is not None and ruled.action == BLOCK:
        return ruled
    literal = _literal(policy, cmd, followed)
    if literal.action == BLOCK and not literal.by_default:
        return literal
    if not _LITERAL_LINE.fullmatch(cmd):
        return _segments(policy, cmd, cwd) or literal
    if ruled is not None:
        return ruled
    return literal


def _check_file(policy: Policy, command: str, raw) -> RuleDecision:
    if not isinstance(raw, str) or not raw:
        return RuleDecision(ALLOW, "no path; the executor will reject the call")
    # file.read / file.write take an absolute path; a relative one is
    # resolved against the home defensively (the executor rejects it).
    path = policy.joined(raw, policy.home)
    directory = command == "file.write" and os.path.basename(raw) in ("", ".", "..")
    # A read follows a link at the end, as does a path naming a directory; a
    # write replaces the entry itself (a link there, not what it leads to).
    if policy.is_sensitive(path, follow_last=command == "file.read" or directory):
        return RuleDecision(BLOCK, f"{command} on sensitive path {raw} is blocked")
    if directory:
        # It names a directory: the write's own file would go inside it.
        reached = _walk(path)[0]
        if policy.is_system_write(path) or (reached and policy.is_system_write(reached)):
            return RuleDecision(BLOCK, f"write to system path {raw} is blocked")
        return RuleDecision(CONFIRM, f"{raw} names a directory, not a file; confirmation required")
    if command == "file.read":
        if _walk(path)[1] == UNKNOWN:
            return RuleDecision(CONFIRM, f"{raw} is not a path the guard can follow; "
                                         "confirmation required")
        return RuleDecision(ALLOW, "file read on a non-sensitive path")
    # A system path by its own spelling stays one, wherever a link in it
    # leads (main's rule), as does an entry a link leads into one.
    if policy.is_system_write(path):
        return RuleDecision(BLOCK, f"write to system path {raw} is blocked")
    entry, state = _entry(path)
    if state == UNKNOWN:
        return RuleDecision(CONFIRM, f"{raw} is not a path the guard can follow; "
                                     "confirmation required")
    if policy.is_system_write(entry):
        return RuleDecision(BLOCK, f"write to system path {raw} is blocked")
    # Inside the home as spelled, against the home as configured (main's
    # rule), and as the entry it resolves to: a spelling outside it can be
    # pointed elsewhere after the check.
    spelled = "/" + "/".join(_lexical(path.split("/")))
    home = "/" + "/".join(_lexical(policy.home.split("/")))
    if policy.in_home(entry) and _under((spelled,), {home}, strictly=True):
        return RuleDecision(ALLOW, "single file write inside the account home")
    return RuleDecision(CONFIRM, f"write outside the account home ({raw}); confirmation required")


def evaluate(policy: Policy, command: str, params: dict) -> RuleDecision:
    """Layer 1 decision for one gadget command."""
    params = params or {}
    if command == "device.health":
        return RuleDecision(ALLOW, "device.health is always allowed")
    if command == "system.run":
        return _check_system_run(policy, str(params.get("command") or ""), params.get("cwd"))
    if command in ("file.read", "file.write"):
        return _check_file(policy, command, params.get("path"))
    # Owner drop-in commands (commands.d) are configured by the device owner;
    # anything else is rejected by the executor.
    return RuleDecision(ALLOW, f"{command} is not a shell or file command; not inspected")


def answer(request: dict) -> dict:
    """The decision for one request (``{"policy": ..., "command": ...,
    "params": ...}``): how ``service.AccountEvaluator`` runs this layer as
    the account commands run as."""
    try:
        policy = Policy(**{f.name: request["policy"][f.name] for f in dataclasses.fields(Policy)})
        decision = evaluate(policy, request["command"], request.get("params") or {})
    except Exception as exc:  # noqa: BLE001 - the caller fails closed on any answer but this
        decision = RuleDecision(CONFIRM, f"the guard could not check this command ({type(exc).__name__})")
    return {"action": decision.action, "reason": decision.reason}


def main() -> int:
    json.dump(answer(json.load(sys.stdin)), sys.stdout)
    return 0


if __name__ == "__main__":
    sys.exit(main())
