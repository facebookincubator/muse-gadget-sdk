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
  credential paths, writes to system areas and to places code runs from
  (``CODE_PATHS``). They look at every word of every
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

import contextvars
import dataclasses
import fnmatch
import itertools
import json
import os
import pwd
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

# Where the account's own sessions load code from, in its home: what its
# shells and logins run when they start, systemd's and the desktop's
# autostart, the commands on its PATH and the keys that let a login in. A
# command may read these but never write them, whatever policy.json says
# (Policy.loads_code). By name, wherever they are: Python's site
# directories and the modules it imports at start from any directory on its
# path (the home is the default working directory), desktop launchers, and
# the bin directories of the home (~/bin, and one level down: ~/go/bin,
# ~/venv/bin), not a project's deeper ones (src/bin). Any other hidden file
# or directory of the home, at any depth (a project's .git), is confirmed
# (Policy.in_hidden).
CODE_PATHS = (
    "~/.profile", "~/.bash_profile", "~/.bash_login", "~/.bashrc", "~/.bash_aliases", "~/.bash_logout",
    "~/.zshenv", "~/.zprofile", "~/.zshrc", "~/.zlogin", "~/.zlogout",
    "~/.xinitrc", "~/.xsession", "~/.xsessionrc", "~/.xprofile", "~/.pam_environment",
    "~/.ssh/", "~/bin/", "~/.local/bin/",   # followed too: a link there protects where it leads
)
# The same, under the XDG base directories: ~/.config and ~/.local/share,
# and wherever the service's environment moves them (configured_code_paths).
XDG_CONFIG_CODE = ("systemd/", "environment.d/", "autostart/", "lxsession/", "labwc/", "wayfire.ini", "fish/")
XDG_DATA_CODE = ("systemd/",)
_SITE_DIRS = ("site-packages", "dist-packages")   # .pth files, usercustomize, sitecustomize
_CODE_STEMS = ("sitecustomize", "usercustomize")


def _loads_by_name(name: str, directory: str = "") -> bool:
    """Whether a file named ``name`` (in a directory of that name) is code
    by its name: a desktop launcher or a module Python imports when it starts."""
    return name.endswith(".desktop") or _imports_at_start(name, directory)


_PYC_TAG = re.compile(r"[a-z]+-?[0-9]+(\.opt-[0-9]+)?\.pyc")             # cpython-39.pyc, .opt-1.pyc
_EXTENSION_TAG = re.compile(r"(cpython-[0-9]+[a-z]*-[A-Za-z0-9_-]+|abi3)\.so")   # cpython-311-x86_64-linux-gnu.so


def _imports_at_start(name: str, directory: str = "") -> bool:
    """Whether ``name`` is a module Python imports when it starts: a
    _CODE_STEMS package, source, bytecode (tagged, in __pycache__) or
    extension module."""
    stem, _, suffix = name.partition(".")
    if stem not in _CODE_STEMS:
        return False
    return (suffix in ("", "py", "pyc", "so") or bool(_EXTENSION_TAG.fullmatch(suffix))
            or (directory == "__pycache__" and bool(_PYC_TAG.fullmatch(suffix))))


def worse(a: str, b: str) -> str:
    return a if _SEVERITY[a] >= _SEVERITY[b] else b


@dataclass(frozen=True)
class RuleDecision:
    action: str
    reason: str
    by_default: bool = False   # the policy's default action, not a specific rule


DEFAULT_POLICY = {
    "block_sudo": True,
    # Paths a gadget command may never read or write: the gadget's own
    # state, SSH keys and the credentials other tools keep in the home. "~"
    # is expanded against the account's home directory.
    "sensitive_paths": ["/var/lib/musegadget/", "/var/lib/musegadget-guard/", "~/.ssh/", "/etc/shadow",
                        "~/.git-credentials", "~/.config/git/credentials", "~/.netrc", "~/.pgpass",
                        "~/.aws/", "~/.config/gh/", "~/.docker/config.json", "~/.gnupg/",
                        "~/.config/gcloud/", "~/.kube/"],
    # Prefixes a gadget command may never write to.
    "system_write_paths": ["/etc/", "/opt/musegadget/", "/usr/"],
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
    # Besides CODE_PATHS, what the gadget itself loads, wherever it is
    # configured (service.GuardedService adds it): never written.
    code_paths: list = field(default_factory=list)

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
        """``path`` made absolute: a leading ``~`` as the shell expands it
        (``~``, ``~user``, ``~+``), anything else relative against ``cwd``
        (default: the home)."""
        if path.startswith("~"):
            name, slash, rest = path[1:].partition("/")
            base = self._tilde(name, cwd)
            if base is not None:
                return os.path.join(base, rest.lstrip("/")) if slash else base
        return path if path.startswith("/") else os.path.join(cwd or self.home, path)

    def _tilde(self, name: str, cwd: str):
        """What ``~name`` stands for, or None where the shell leaves it as written."""
        if not name:
            return self.home
        if name in ("+", "0", "+0"):   # $PWD, the top of an empty directory stack
            return cwd or self.home
        try:
            return pwd.getpwnam(name).pw_dir or None
        except (KeyError, ValueError):
            return None

    def is_sensitive(self, path: str, follow_last: bool = True) -> bool:
        """Whether an absolute ``path`` names an entry in a sensitive path (a
        link inside ``~/.ssh`` is in ``~/.ssh``) or, with ``follow_last``,
        leads into one."""
        return _under(_forms(path, follow_last), _prefix_forms(self.sensitive_paths))

    def is_system_write(self, entry: str) -> bool:
        return _under(_forms(entry, follow_last=False), _prefix_forms(self.system_write_paths))

    def loads_code(self, entry: str) -> bool:
        """Whether a write to ``entry`` changes code the account or the
        gadget runs later: CODE_PATHS, ``code_paths``, or a name that loads
        code wherever it is (CODE_PATHS' comment), by its names or where its
        directory leads."""
        forms = _forms(entry, follow_last=False)
        if any(name in _SITE_DIRS or name in _CODE_STEMS for form in forms for name in form.split("/")):
            return True
        if any(_loads_by_name(*reversed(form.rsplit("/", 2)[-2:])) for form in forms):
            return True
        homes = [home.rstrip("/") + "/" for home in _prefix_forms([self.home])]
        if any(form.startswith(home) and _in_bin(form, form[len(home):].split("/"))
               for form in forms for home in homes):
            return True
        return _under(forms, _prefix_forms(self._code_prefixes()))

    def _code_prefixes(self) -> list:
        return ([self.joined(p) for p in CODE_PATHS]
                + [self.joined(f"~/.config/{p}") for p in XDG_CONFIG_CODE]
                + [self.joined(f"~/.local/share/{p}") for p in XDG_DATA_CODE] + list(self.code_paths))

    def holds_protected(self, path: str) -> bool:
        """Whether ``path`` is a directory above a protected path (a place
        code runs from, a system or a sensitive path): what lands in it by
        name can be one."""
        prefixes = _prefix_forms(self._code_prefixes() + list(self.system_write_paths) + list(self.sensitive_paths))
        forms = _forms(path)
        if any(prefix.startswith(form.rstrip("/") + "/") for form in forms for prefix in prefixes):
            return True
        # The home's bin directories are known by name (loads_code): ~/go above ~/go/bin.
        homes = [home.rstrip("/") + "/" for home in _prefix_forms([self.home])]
        if any(form.startswith(home) and "/" not in form[len(home):].strip("/")
               and os.path.isdir(form.rstrip("/") + "/bin") for form in forms for home in homes):
            return True
        # And so are launchers and startup modules: a home directory holding one.
        return any(form.startswith(home) and _holds_by_name(form) for form in forms for home in homes)

    def in_hidden(self, entry: str) -> bool:
        """Whether ``entry`` is a hidden file of the home or in a hidden
        directory there, at any depth (``~/.config/...``, a project's
        ``.git``), by its names or where its directory leads: where programs
        keep their startup, settings and hooks."""
        homes = [home.rstrip("/") + "/" for home in _prefix_forms([self.home])]
        return any(form.startswith(home) and any(name.startswith(".") for name in form[len(home):].split("/"))
                   for form in _forms(entry, follow_last=False) for home in homes)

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


def _in_bin(path: str, parts: list) -> bool:
    """Whether ``path`` (``parts`` below the home) is in or is a home bin
    directory, up to two levels down (~/bin, ~/go/bin): a directory named
    bin, not a file of that name."""
    return any(part == "bin" and (k < len(parts) - 1 or os.path.isdir(path)) for k, part in enumerate(parts[:2]))


def _holds_by_name(directory: str) -> bool:
    """Whether ``directory`` may hold code by its name (_loads_by_name, or
    a site directory): one is among its entries, or they couldn't all be
    read (more than _MAX_LISTED, or an error)."""
    try:
        with os.scandir(directory) as entries:
            names = [entry.name for entry in itertools.islice(entries, _MAX_LISTED + 1)]
    except NotADirectoryError:
        return False
    except OSError:
        return os.path.isdir(directory)
    here = os.path.basename(directory.rstrip("/"))
    return len(names) > _MAX_LISTED or any(_loads_by_name(name, here) or name in _SITE_DIRS for name in names)


_MAX_LISTED = 256


def _absolute(path: str) -> str:
    """``path`` made absolute without normalising it (``os.path.abspath``
    would drop the ".." after a link before the link is followed)."""
    return path if os.path.isabs(path) else os.path.join(os.getcwd(), path)


def configured_code_paths(home: str, environ) -> list:
    """The places code runs from that an environment moves: its
    PYTHONSTARTUP (relative to the home, where sessions start) and the
    XDG_CONFIG_CODE and XDG_DATA_CODE entries under its XDG_CONFIG_HOME and
    XDG_DATA_HOME (which only count when absolute)."""
    found = []
    startup = environ.get("PYTHONSTARTUP") or ""
    if startup:
        found.append(os.path.join(home, startup))
    for variable, names in (("XDG_CONFIG_HOME", XDG_CONFIG_CODE), ("XDG_DATA_HOME", XDG_DATA_CODE)):
        root = environ.get(variable) or ""
        if root.startswith("/"):
            found += [os.path.join(root, name) for name in names]
    return found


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


# The configured paths' forms, followed once per decision (evaluate): one
# check sees one file system, and a long command doesn't follow them again
# for each of its words. A word's brace expansion is kept there too.
_FOLLOWED: contextvars.ContextVar = contextvars.ContextVar("command_guard_followed", default=None)


def _prefix_forms(prefixes: list) -> set:
    """Each configured path by its names, and followed through its links now
    (a protected directory that becomes a link later stays protected)."""
    followed = _FOLLOWED.get()
    key = tuple(prefixes)
    if followed is not None and key in followed:
        return followed[key]
    forms = set()
    for prefix in prefixes:
        forms.update(_forms(prefix))
    if followed is not None:
        followed[key] = forms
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

_POWER = ("shutdown", "reboot", "poweroff", "halt", "kexec")
# Commands that power off or restart the machine with one of these verbs (loginctl reboot, telinit 0).
_POWER_VERBS = ("reboot", "poweroff", "halt", "kexec", "soft-reboot")
_SYSTEMD_VALUED = frozenset("-H --host -M --machine -p --property -P -s --signal -n --lines -o --output -t --type "
                            "--state --kill-whom --root --image --job-mode --when --timestamp --message "
                            "--drop-in --what --boot-loader-entry --boot-loader-menu --reboot-argument".split())
# loginctl's verbs are elogind's; init and telinit take a runlevel.
_POWER_WORDS = {"loginctl": (_POWER_VERBS, _SYSTEMD_VALUED), "systemctl": (_POWER_VERBS, _SYSTEMD_VALUED),
                "init": (("0", "6"), frozenset({"-t", "-e"})), "telinit": (("0", "6"), frozenset({"-t", "-e"}))}
_SUDO = ("sudo", "doas", "pkexec", "run0")   # run a command as another account
# find actions that run, delete or write rather than only list.
_FIND_ACTIONS = ("-exec", "-execdir", "-ok", "-okdir", "-delete",
                 "-fprint", "-fprint0", "-fprintf", "-fls")
_SHELLS = ("sh", "bash", "zsh", "dash", "ksh", "fish", "ash", "mksh", "yash", "csh", "tcsh", "rbash")
# What runs the shell code it reads, from a file or its input.
_SHELL_READERS = _SHELLS + (".", "source")
# Interpreters: the options that hand them code inline, the options that
# take a value, and those that name a module to run instead of code.
_INTERPRETERS = {
    "python": (("-c",), ("-W", "-X", "--check-hash-based-pycs"), ("-m",)),
    "perl": (("-e", "-E"), ("-I", "-M", "-m", "-x"), ()),
    "ruby": (("-e",), ("-I", "-r", "-C", "-E", "-F"), ()),
    "lua": (("-e",), ("-l",), ()),
    "php": (("-r",), ("-c", "-d", "-z"), ()),
    "node": (("-e", "-p", "--eval", "--print"), ("-r", "--require", "--import", "--loader", "--input-type",
                                                 "-C", "--conditions"), ()),
}
_INTERPRETERS["nodejs"] = _INTERPRETERS["node"]
_PYTHON = re.compile(r"python[0-9.]*")
_DOWNLOADERS = ("curl", "wget", "fetch")
_PKG_MANAGERS = ("apt", "apt-get", "dnf", "yum", "pacman", "pip", "pip3",
                 "npm", "pnpm", "yarn", "brew", "snap", "gem", "cargo")

# What can come before the command a sub-command runs (_runs): assignments,
# the shell's reserved words, and commands that run the rest of their words
# as a command, each with its options that take the next word as their
# value, its options that take none, and the operands it takes before that
# command (a duration, a mask, a directory, a host, ...).
_ASSIGNMENT = re.compile(r"[A-Za-z_][A-Za-z0-9_]*(\[[^]]*\])?\+?=.*", re.S)
_RESERVED = frozenset({"!", "{", "if", "then", "elif", "else", "while", "until", "do", "coproc"})


def _table(valued: str = "", flags: str = "", operands: int = 0) -> tuple:
    return frozenset(valued.split()), frozenset(flags.split()), operands


_WRAPPERS = {
    "env": _table("-u --unset -C --chdir -S --split-string -a --argv0", "-i -0 -v --ignore-environment --null --debug"),
    "nice": _table("-n --adjustment"),
    "nohup": _table(),
    "command": _table("", "-p -v -V"),
    "builtin": _table(),
    "exec": _table("-a", "-c -l"),
    "time": _table("-f --format -o --output", "-a --append -p --portability -q --quiet -v --verbose"),
    "timeout": _table("-s --signal -k --kill-after", "--foreground --preserve-status -v --verbose", 1),
    "stdbuf": _table("-i --input -o --output -e --error"),
    "setsid": _table("", "-c --ctty -f --fork -w --wait"),
    "ionice": _table("-c --class -n --classdata", "-t --ignore"),
    "chrt": _table("-T --sched-runtime -P --sched-period -D --sched-deadline",
                   "-a --all-tasks -b --batch -d --deadline -e --ext -f --fifo -i --idle -o --other -r --rr "
                   "-R --reset-on-fork -m --max -p --pid -v --verbose", 1),
    "taskset": _table("", "-a --all-tasks -c --cpu-list -p --pid", 1),
    "flock": _table("-w --timeout -E --conflict-exit-code -c --command",
                    "-s --shared -e -x --exclusive -n --nb --nonblock -o --close -F --no-fork -u --unlock "
                    "--verbose", 1),
    # -e, -i and -l take a value only attached to them.
    "xargs": _table("-a --arg-file -d --delimiter -E -I -L --max-lines -n --max-args -P --max-procs -s --max-chars "
                    "--process-slot-var",
                    "-0 --null -r --no-run-if-empty -t --verbose -p --interactive -x --exit -o --open-tty "
                    "-e --eof -i --replace -l"),
    "doas": _table("-u -C", "-n -s -L"),
    "busybox": _table(),
    "unbuffer": _table("", "-p"),
    "watch": _table("-n --interval -q --equexit",
                    "-b --beep -c --color -d --differences -e --errexit -g --chgexit -t --no-title -x --exec "
                    "-p --precise -w --no-wrap"),   # runs the rest as a script
    "pkexec": _table("--user", "--keep-cwd --disable-internal-agent"),
    "run0": _table("-u --user -g --group -D --chdir --setenv --unit --property --description --slice --nice "
                   "--machine", "--no-ask-password"),
    "strace": _table("-e -o -p -s -u -E -a -b -I -O -S -P -X -U --output --attach --user --env --string-limit "
                     "--trace --signal --columns --summary-columns",
                     "-f -c -C -d -D -h -i -k -n -q -r -t -T -v -V -w -x -y -z -Z -A --follow-forks "
                     "--summary-only --summary --quiet --relative-timestamps --syscall-times --verbose"),
    "ltrace": _table("-e -o -p -s -u -a -n -A -D -F -l -x -w --output --library --align --indent --where",
                     "-b -c -C -f -h -i -L -r -S -t -T -V --demangle"),
    "chroot": _table("--userspec --groups", "--skip-chdir", 1),
    "unshare": _table("-S --setuid -G --setgid -R --root -w --wd --propagation --setgroups --map-user --map-group "
                      "--map-users --map-groups",
                      "-m -u -i -n -p -U -C -T -f --fork -r --map-root-user -c --map-current-user --mount-proc "
                      "--kill-child --keep-caps --mount --uts --ipc --net --pid --user --cgroup --time"),
    "nsenter": _table("-t --target -S --setuid -G --setgid",
                      "-a --all -m -u -i -n -p -U -C -T -r --root -w --wd -F --no-fork -Z --follow-context "
                      "--preserve-credentials --mount --uts --ipc --net --pid --user --cgroup --time"),
    "setpriv": _table("--reuid --regid --groups --inh-caps --ambient-caps --bounding-set --securebits --pdeathsig "
                      "--selinux-label --apparmor-profile",
                      "--nnp --no-new-privs --keep-groups --clear-groups --init-groups --reset-env -d --dump"),
    "systemd-inhibit": _table("--what --who --why --mode", "--no-pager --no-legend"),
    "systemd-run": _table("-u --unit -p --property --description --slice -E --setenv --uid --gid --nice -M --machine "
                          "-H --host --working-directory --service-type --on-active --on-boot --on-startup "
                          "--on-unit-active --on-unit-inactive --on-calendar --timer-property --path-property "
                          "--socket-property",
                          "--user --system --scope -r --remain-after-exit --send-sighup -t --pty -P --pipe -G "
                          "--collect -q --quiet --wait -S --shell --no-ask-password --no-block -d --same-dir"),
    "setarch": _table("", "-v --verbose -3 --3gb -B --32bit -F --fdpic-funcptrs -I --short-inode -L "
                          "--addr-compat-layout -R --addr-no-randomize -S --whole-seconds -T --sticky-timeouts "
                          "-X --read-implies-exec -Z --mmap-page-zero --uname-2.6"),   # after its architecture
    "runcon": _table("-u --user -r --role -t --type -l --range", "-c --compute", 1),   # a context only without options
    "dbus-run-session": _table("--config-file --dbus-daemon"),
    "firejail": _table(),
    "fakeroot": _table("-l --lib --faked -s -i -b", "-u --unknown-is-real"),
    "valgrind": _table(),
    "script": _table("-c --command -E --echo -I --log-in -O --log-out -B --log-io -T --log-timing -m "
                     "--logging-format -o --output-limit",
                     "-a --append -e --return -f --flush -q --quiet -t --timing"),   # its operand is a file
    "sg": _table("", "", 1),          # a group, then a command it hands sh -c
    "ssh": _table("-B -b -c -D -E -e -F -I -i -J -L -l -m -O -o -p -Q -R -S -W -w",
                  "-4 -6 -A -a -C -f -G -g -K -k -M -N -n -q -s -T -t -V -v -X -x -Y -y", 1),   # a host's shell
}
for _alias in ("linux32", "linux64", "i386", "i686", "x86_64", "uname26"):   # setarch by its architecture's name
    _WRAPPERS[_alias] = _WRAPPERS["setarch"]
# Options whose value is a script a shell runs, and env's whose value is split into the words of its command.
_SCRIPT_OPTIONS = {("flock", "-c"), ("flock", "--command"), ("script", "-c"), ("script", "--command"),
                   ("su", "-c"), ("su", "--command"), ("runuser", "-c"), ("runuser", "--command")}
_SPLIT_OPTIONS = {("env", "-S"), ("env", "--split-string")}
_SU_VALUED = {"-c", "--command", "-s", "--shell", "-g", "--group", "-G", "--supp-group",
              "-w", "--whitelist-environment"}
_FIND_RUNS = ("-exec", "-execdir", "-ok", "-okdir")
_MAX_NESTING = 8
_MAX_READINGS = 16
# Wrappers whose options take a value only after "=" (an unknown one takes no other word).
_EQUALS_ONLY = ("firejail", "valgrind")
# The readings and nested scripts one decision may resolve; past it, confirm.
_MAX_WORK = 4096
_WORK: contextvars.ContextVar = contextvars.ContextVar("command_guard_work", default=None)


def _spend() -> bool:
    """Take one unit of this decision's resolver work (evaluate); False when
    none is left."""
    work = _WORK.get()
    if work is None:
        return True
    if work[0] <= 0:
        return False
    work[0] -= 1
    return True


_TOO_DEEP = object()   # a nested command past _MAX_NESTING, in place of its script


_INERT = "\x00"   # marks a substitution's opening inside single quotes: text, not run


def _spelled(command: str) -> str:
    """The command line as the rules read it: a backtick substitution the
    shell runs spelled ``$(...)`` (so the lexer splits it like one), and one
    inside single quotes, which the shell keeps as text, marked so no rule
    reads it as a substitution (``$(`` as ``$\x00(``, a backtick as
    ``\x00``), as one escaped with a backslash. A script handed on (sh -c,
    eval, ...) is read again from its own text (_unspelled)."""
    if _INERT in command:
        return command   # (a NUL in the line: every substitution counts)
    out, quote, tick, i = [], "", False, 0
    while i < len(command):
        ch = command[i]
        if quote == "'":
            quote = "" if ch == "'" else quote
            out.append(_INERT if ch == "`" else ch + _INERT if command.startswith(("$(", "<(", ">("), i) else ch)
        elif ch == "\\" and i + 1 < len(command):
            if tick:
                out.append(command[i:i + 2])   # inside `...`, read again as its own script
            elif command.startswith("$(", i + 1):
                out.append("\\$" + _INERT)   # an escaped substitution is text, as in single quotes
            elif command[i + 1] == "`":
                out.append(_INERT)
            else:
                out.append(command[i:i + 2])
            i += 1
        elif ch == "`":
            out.append(")" if tick else "$(")
            tick = not tick
        else:
            if ch == "'" and not quote:
                quote = "'"
            elif ch == '"':
                quote = "" if quote else '"'
            out.append(ch)
        i += 1
    return "".join(out)


def _unspelled(script: str) -> str:
    """A word's own text again, as a shell it is handed to reads it."""
    return script.replace("$" + _INERT + "(", "$(").replace("<" + _INERT + "(", "<(").replace(
        ">" + _INERT + "(", ">(").replace(_INERT, "`")


def _lex(command: str) -> list:
    """Operator-aware tokenisation for the block rules, of the line as the
    rules read it (_spelled). Raises ValueError on unbalanced quotes."""
    command = _spelled(_unspelled(command))
    # shlex treats a newline as whitespace, but the shell runs each line as
    # its own command; split on it like ";" so every line is looked at.
    command = command.replace("\r", "\n").replace("\n", " ; ")
    lexer = shlex.shlex(command, posix=True, punctuation_chars=True)
    lexer.whitespace_split = True
    lexer.commenters = ""   # look at commented-out words too
    return list(lexer)


def _is_operator(token: str) -> bool:
    return bool(token) and all(ch in "();<>|&" for ch in token)


def _operators(tokens: list) -> list:
    """Tokens with each parenthesis of an operator token apart (the lexer
    joins ``);``, ``)|``, ``))``), keeping ``<(`` and ``>(`` whole."""
    out = []
    for tok in tokens:
        if len(tok) < 2 or not _is_operator(tok) or tok in ("<(", ">(") or not ("(" in tok or ")" in tok):
            out.append(tok)
            continue
        part = ""
        for ch in tok:
            if ch == ")":
                out.extend([part, ")"] if part else [")"])
                part = ""
            elif ch == "(":
                if part[-1:] in ("<", ">"):
                    out.extend([part[:-1], part[-1] + "("] if part[:-1] else [part[-1] + "("])
                else:
                    out.extend([part, "("] if part else ["("])
                part = ""
            else:
                part += ch
        if part:
            out.append(part)
    return out


_OPENERS = ("while", "until", "for", "if", "case", "select", "{")   # compound commands: a group until
_CLOSERS = ("done", "fi", "esac", "}")                               # their closing word


_PROCESS_FILE = "/dev/fd/63"   # the word a process substitution is in its command's words


def _segmentize(tokens: list) -> tuple:
    """Split tokens into sub-command word lists, redirections (each with
    the index of its sub-command), and where each sub-command's output goes:
    the pipes, each from a span of sub-commands to the span reading it (a
    group or compound command in a pipeline is one span; a newline after
    ``|`` goes on), and for each sub-command in a substitution, the command
    it is in (``$(...)`` and ``<(...)`` feed it, ``>(...)`` reads from it,
    ``< <(...)`` is its input). A command's words go on after a
    substitution in them (``echo $(date) x`` is one command); a process
    substitution is a file name in them (_PROCESS_FILE), but as a
    redirection's. Operators are consumed, not kept as words."""
    tokens = _operators(tokens)
    segments: list = []
    redirs: list = []
    current: list = []
    pipes: list = []       # ((first, last) writing, (first, last) reading)
    feeds: list = []       # per sub-command in a substitution: (its command, kind "$"/"<"/">", word there, order)
    pending: list = []     # substitutions closed in the words being read: (their sub-commands, kind, word)
    waiting: list = []     # the redirections of the command being read: (operator, target)
    # Open groups: [kind, first sub-command, pipe before it, words and pending before it, spelling, word, the
    # sub-commands directly in it (a substitution's)].
    groups: list = []
    inside: list = []      # the open substitutions, innermost last
    state = {"left": None, "last": None, "closing": False}

    def finished(span):
        if state["left"] is not None and span[0] <= span[1]:
            pipes.append((state["left"], span))
        state["left"] = None
        state["last"] = span

    def close():
        nonlocal current, pending, waiting
        redirs.extend((op, target, len(segments)) for op, target in waiting)   # its own, whatever closed before
        waiting = []
        if not current:
            return
        segments.append(current)
        feeds.append(None)
        index = len(segments) - 1
        if inside:
            inside[-1][6].append(index)
        for direct, kind, word in pending:   # the substitutions in its words, now it has an index
            for k in direct:
                feeds[k] = (index, kind, word)
        current, pending = [], []
        if state["closing"] and groups and groups[-1][0] in _OPENERS:
            state["closing"] = False
            first, left = groups.pop()[1:3]
            state["left"] = left
            finished((first, index))
        else:
            state["closing"] = False
            finished((index, index))

    i = 0
    previous = None
    redirected = ""   # "<" or ">" before a process substitution: its command's input or output
    target = ""       # a redirection's target is a $(...): "i" (a here-string: its input), else "n" (a name)
    while i < len(tokens):
        tok = tokens[i]
        substitutes = (tok in ("<(", ">(") or bool(target and tok == "(")
                       or (tok == "(" and bool(current) and current[-1].endswith("$")))
        spelling = tok[0] if tok in ("<(", ">(") else target or "$"
        if spelling == "<" and redirected == "<":
            spelling = "i"   # its command's input, not a file among its words
        redirected = target = ""
        if tok in ("<(", ">("):
            tok = "("
        if tok not in _SEPARATORS and tok not in _REDIRECTIONS and _is_operator(tok):
            # An operator spelling not listed above (">|", "&>>", "<>", "|&",
            # ";;" ...): a redirection if it has < or >, else a separator.
            if "<" in tok or ">" in tok:
                waiting.append((">" if ">" in tok else "<", tokens[i + 1] if i + 1 < len(tokens) else ""))
                i += 2
                continue
            tok = "|" if "|" in tok else ";"
        if tok == "(" and substitutes:   # the command's words wait for it
            words = current + ([_PROCESS_FILE] if spelling == "<" else [])
            groups.append(["$", len(segments), state["left"], (words, pending, waiting), spelling, len(words) - 1, []])
            inside.append(groups[-1])
            current, pending, waiting = [], [], []
            state["left"] = None
            previous = tok
            i += 1
            continue
        if tok in _SEPARATORS:
            if tok == ";" and previous == "|":
                i += 1   # a pipe continues on the next line
                continue
            close()
            if tok == "(":
                groups.append(["(", len(segments), state["left"], None, "", 0, None])
                state["left"] = None
            elif tok == ")":
                group = groups.pop() if groups and groups[-1][0] in ("$", "(") else None
                if group is not None and group[0] == "$":
                    inside.pop()
                    current, pending, waiting = group[3]
                    if group[6]:
                        pending = pending + [(group[6], group[4], group[5])]
                    state["left"] = group[2]
                elif group is not None:
                    state["left"] = group[2]
                    finished((group[1], len(segments) - 1))
            elif tok == "|":
                state["left"] = state["last"]
            else:
                state["left"] = None
            previous = tok
            i += 1
            continue
        if tok in _REDIRECTIONS:
            if tokens[i + 1:i + 2] in (["<("], [">("]):
                previous = redirected = tok   # from or to a process substitution: read as one
                i += 1
                continue
            waiting.append((tok, tokens[i + 1] if i + 1 < len(tokens) else ""))
            if tokens[i + 1:i + 2] and tokens[i + 1].endswith("$") and tokens[i + 2:i + 3] == ["("]:
                target = "i" if tok == "<<<" else "n"   # its target a substitution
            previous = tok
            i += 2
            continue
        if tok in _OPENERS and all(word in _RESERVED for word in current):   # (then while ..., do if ...)
            groups.append([tok, len(segments), state["left"], None, "", 0, None])
            state["left"] = None
        elif not current and tok in _CLOSERS:
            state["closing"] = True
        current.append(tok)
        previous = tok
        i += 1
    while inside:   # an unclosed substitution: its command's words go on
        group = inside.pop()
        while groups and groups[-1] is not group:
            groups.pop()
        groups.pop()
        close()
        current, pending, waiting = group[3]
        if group[6]:
            pending = pending + [(group[6], group[4], group[5])]
    close()
    return segments, redirs, (pipes, feeds)


def _substitutions(word: str) -> list:
    """What the substitutions in one word run (``$(...)``, backticks,
    ``<(...)``, ``>(...)``), even inside an assignment or quotes: each a
    script of its own."""
    bodies, i = [], 0
    while i < len(word):
        if word.startswith(("$(", "<(", ">("), i) and not word.startswith("$((", i):
            depth, j = 0, i + 1
            while j < len(word):
                if word[j] in "'\"":   # a quoted parenthesis doesn't count
                    end = word.find(word[j], j + 1)
                    j = len(word) if end < 0 else end + 1
                    continue
                depth += {"(": 1, ")": -1}.get(word[j], 0)
                if depth == 0:
                    break
                j += 1
            bodies.append(word[i + 2:j])
            i = j + 1
        elif word[i] == "`":
            j = word.find("`", i + 1)
            j = len(word) if j < 0 else j
            bodies.append(word[i + 1:j])
            i = j + 1
        else:
            i += 1
    return bodies


def _runs(words: list, depth: int = 0) -> tuple:
    """What one sub-command runs, by one resolver for every rule: the word
    lists of the commands it runs (its own first, past what comes before it;
    then what find -exec runs) and the scripts it hands a shell (sh -c,
    eval, env -S, ...), and last the commands it went through (``nice``,
    ``pkexec``). Its own list is empty when it runs nothing. Where an
    option of a command before it may or may not take a value (one its table
    doesn't know), each reading counts."""
    runs: list = []
    scripts: list = []
    wrappers: list = []
    todo = [(list(words), 0, None)]   # each reading: its words, where it is, the command before it
    readings = 0
    while todo:
        words, i, wrapper = todo.pop(0)
        while i < len(words) and (words[i] in _RESERVED or _ASSIGNMENT.fullmatch(words[i])):
            i += 1
        base = os.path.basename(words[i]) if i < len(words) else ""
        if base in _WRAPPERS:
            if [words[i]] not in wrappers:
                wrappers.append([words[i]])
            nexts, found = _wrapped(base, words, i + 1)
            scripts.extend(found)
            readings += len(nexts)
            if readings > _MAX_READINGS:
                scripts.append(_TOO_DEEP)
                nexts = nexts[:1]
            todo.extend((w, j, base) for w, j in nexts)
            continue
        own = words[i:]
        runs.append(own)
        if own:
            _own_runs(own, wrapper, depth, runs, scripts)
    return runs + wrappers, scripts   # the commands it went through last, each once


def _wrapped(base: str, words: list, i: int) -> tuple:
    """The readings of the words after a command that runs another, from
    ``i``: each ``(words, where the command it runs starts)``, and the
    scripts it hands a shell. An option its table doesn't know may take the
    next word or not, and may have carried an operand: every reading counts."""
    valued, flags, operands = _WRAPPERS[base]
    scripts: list = []
    ended: list = []
    arch = base == "setarch" and words[i:i + 1] != [] and not words[i].startswith("-")   # optional
    todo = [(words, 0, i + arch, False)]   # words, their version, where, unsure
    seen = set()
    versions = 0
    spent = False
    while todo:
        w, version, j, unsure = todo.pop()
        if (version, j, unsure) in seen:
            continue
        if len(seen) >= 4 * len(w) + 64:   # the first reading is walked first (last pushed, first popped)
            spent = True
            break
        seen.add((version, j, unsure))
        word = w[j] if j < len(w) else ""
        if word == "--" or not (word.startswith("-") and (len(word) > 1 or base == "env")):
            ended.append((w, j + (word == "--"), unsure))
            continue
        if word == "-":   # env's "-" is -i
            todo.append((w, version, j + 1, unsure))
            continue
        options, k, known = _options(w, j, valued, flags)
        for option, value in options:
            if base == "command" and option in ("-v", "-V"):
                return [(w, len(w))], scripts   # only says what the name is
            if (base, option) in _SCRIPT_OPTIONS:
                scripts.append(value)
            if (base, option) in _SPLIT_OPTIONS:
                scripts.append(value)   # its words are a command line, checked as one
                try:
                    split = shlex.split(value)
                except ValueError:
                    split = [value]
                w = w[:k] + split + w[k:]
                versions += 1
                version = versions
        if not known and "=" not in word and k < len(w) and base not in _EQUALS_ONLY:
            if _spend():
                todo.append((w, version, k + 1, True))
            else:
                spent = True
        todo.append((w, version, k, unsure or not known))   # taken first: the reading with no value
    if spent:
        scripts.append(_TOO_DEEP)
    found = []
    for w, j, unsure in ended:
        count = 0 if base == "runcon" and j > i else operands
        for skip in (range(count, -1, -1) if unsure else (count,)):
            found.append((w, min(j + skip, len(w))))
    readings = []
    for w, j in found:
        rest = w[j:]
        if base == "flock" and rest[:1] in (["-c"], ["--command"]):
            scripts.append(" ".join(rest[1:2]))
        elif base == "sg" and rest:
            scripts.append(rest[1] if rest[0] == "-c" and len(rest) > 1 else " ".join(rest))
        elif base == "ssh" and rest:
            scripts.append(" ".join(rest))   # the host's shell runs it
        elif base not in ("script", "sg", "ssh"):
            readings.append((w, j))
            continue
        readings.append((w, len(w)))
    return readings, scripts


def _own_runs(own: list, wrapper, depth: int, runs: list, scripts: list) -> None:
    """What a command runs with its own arguments: a shell's -c script, eval's,
    su's, find's actions."""
    if wrapper == "watch":
        scripts.append(" ".join(own))   # its shell resolves the rest
        return
    base, args = os.path.basename(own[0]), own[1:]
    if base in _SHELLS:
        script = _shell_script(args)
        if script is not None:
            scripts.append(script)
    elif base == "eval":
        scripts.append(" ".join(args))
    elif base in ("su", "runuser"):
        j = 0
        while j < len(args):   # options may follow the user too: they go to its shell
            if len(args[j]) > 1 and args[j].startswith("-"):
                options, j, _ = _options(args, j, _SU_VALUED)
                scripts.extend(value for option, value in options if (base, option) in _SCRIPT_OPTIONS)
            else:
                j += 1
    elif base == "find":
        j = 0
        while j < len(args):   # each action's words once: a nested find's own are its call's
            if args[j] not in _FIND_RUNS:
                j += 1
                continue
            end = next((k for k in range(j + 1, len(args)) if args[k] in ("+", ";")), len(args))
            if depth >= _MAX_NESTING:
                scripts.append(_TOO_DEEP)
            else:
                nested, nested_scripts = _runs(args[j + 1:end], depth + 1)
                runs.extend(nested)
                scripts.extend(nested_scripts)
            j = end + 1


def _options(words: list, i: int, valued, flags=()) -> tuple:
    """The options in ``words[i]`` as ``(option, value)`` pairs, where the
    next word is, and whether ``valued`` or ``flags`` names each of them:
    ``--name=value``, ``--name value``, or a cluster of short options where
    one that takes a value takes the rest of the word or the next one
    (``-n5``, ``-iS cmd``)."""
    word = words[i]
    i += 1
    names = set(valued) | set(flags)
    if word.startswith("--"):
        option, eq, value = word.partition("=")
        # An unambiguous abbreviation is the option (--sig is --signal).
        longer = [name for name in names if name.startswith(option) and name.startswith("--")]
        if option not in names and len(longer) == 1:
            option = longer[0]
        if option in valued and not eq:
            value = words[i] if i < len(words) else ""
            i += 1
        return [(option, value)], i, option in names
    options = []
    known = True
    for k, letter in enumerate(word[1:], 2):
        option = "-" + letter
        known = known and option in names
        if option in valued:
            value = word[k:]
            if not value:
                value = words[i] if i < len(words) else ""
                i += 1
            options.append((option, value))
            break
        options.append((option, ""))
    return options, i, known


def _verb(args: list, valued) -> str:
    """The first word of ``args`` that is not an option or an option's value."""
    i = 0
    while i < len(args):
        if args[i] == "--":
            return args[i + 1] if i + 1 < len(args) else ""
        if not args[i].startswith("-") or args[i] == "-":
            return args[i]
        i = _options(args, i, valued)[1]
    return ""


def _interpreter(name: str):
    return "python" if _PYTHON.fullmatch(name) else (name if name in _INTERPRETERS else None)


def _interpreter_reading(name: str, args: list) -> tuple:
    """How an interpreter takes the code it runs, and which argument holds
    it: ("inline", i) (an option hands it code; i None when none follows),
    ("input", None) ("-", also after "--", or no script or module named),
    ("file", i) (a script; i None for --version or --help), ("module",
    None); ("", None) for a command that is no interpreter."""
    interpreter = _interpreter(name)
    if interpreter is None:
        return "", None
    inline, valued, modules = _INTERPRETERS[interpreter]
    i = 0
    while i < len(args):
        arg = args[i]
        i += 1
        if arg == "-":
            return "input", None
        if arg == "--":
            return ("input", None) if args[i:i + 1] in ([], ["-"]) else ("file", i)
        if arg in ("-V", "-VV", "--version", "-h", "--help"):
            return "file", None
        if not arg.startswith("-"):
            return "file", i - 1
        if arg.startswith("--"):
            option = arg.partition("=")[0]
            if option in inline:
                at = i - 1 if "=" in arg else i
                return "inline", at if at < len(args) else None
            if option in valued and "=" not in arg:
                i += 1
            continue
        for k, letter in enumerate(arg[1:], 2):
            option = "-" + letter
            if option in inline:
                at = i - 1 if k < len(arg) else i
                return "inline", at if at < len(args) else None
            if option in modules:
                return "module", None
            if option in valued:
                i += k == len(arg)   # its value is the next word
                break
    return "input", None


def _code_source(name: str, args: list) -> str:
    """Where an interpreter takes the code it runs (_interpreter_reading)."""
    return _interpreter_reading(name, args)[0]


def _code_words(name: str, args: list) -> tuple:
    """Which of a command's arguments it runs as code, by index: the code
    it is handed (an interpreter's inline code, a shell's -c script, eval's
    words) and the script file it runs (a shell's, an interpreter's, the one
    ``.`` and ``source`` read)."""
    if name == "eval":
        return set(range(len(args))), set()
    if name in (".", "source"):
        return set(), {0} if args else set()
    if name in _SHELLS:
        script, stdin, i = _shell_options(args)
        at = {i} if i < len(args) else set()
        if script:
            return at, set()
        return set(), set() if stdin else at   # with -s its program comes from its input
    source, at = _interpreter_reading(name, args)
    if at is None:
        return set(), set()
    return ({at}, set()) if source == "inline" else (set(), {at})


def _reached(index: int, pipes: list, feeds: list) -> list:
    """Where sub-command ``index``'s output goes, directly or on: each
    ``(sub-command, how)``, ``how`` None for its input by a pipe, "input"
    for a substitution it reads as its input (``< <(...)``, ``<<< $(...)``),
    else ``(kind, word)`` for a substitution in its words (_segmentize).
    Bounded by the decision's work."""
    found, seen, todo = [], set(), [index]
    while todo and _spend():
        k = todo.pop()
        nexts = [(t, None) for (first, last), (start, end) in pipes if first <= k <= last
                 for t in range(start, end + 1)]
        if feeds[k] is not None and feeds[k][1] not in (">", "n"):   # into the command it is in
            into, kind, word = feeds[k]
            nexts.append((into, "input" if kind == "i" else (kind, word)))
        nexts += [(t, None) for t, feed in enumerate(feeds)
                  if feed is not None and feed[0] == k and feed[1] == ">"]   # a >(...) in its words reads it
        for target, how in nexts:
            if (target, how) not in seen:
                seen.add((target, how))
                found.append((target, how))
                todo.append(target)
    return found


def _feeds_code(words: list, kind: str, depth: int) -> bool:
    """Whether a substitution, the last of ``words`` (``$(...)``: a word
    ending in "$"; ``<(...)``: _PROCESS_FILE), is where a command they run
    takes code from: code it is handed, or for a file, a script it runs."""
    for run in _runs(words, depth)[0]:
        if run == ["$"]:
            return True   # in the command's place: its words are the command
        if len(run) < 2 or run[-1] != words[-1]:
            continue
        code, script = _code_words(os.path.basename(run[0]), run[1:])
        if len(run) - 2 in code or (kind != "$" and len(run) - 2 in script):
            return True
    return False


def _downloads(word: str, depth: int) -> bool:
    """Whether a substitution inside ``word`` runs a downloader."""
    for body in _substitutions(word):
        try:
            segments = _segmentize(_lex(body))[0]
        except ValueError:
            return True
        if any(run[0] in _DOWNLOADERS for seg in segments for run in _commands(seg, depth + 1)):
            return True
    return False


def _takes_code(run: list, depth: int = 0) -> bool:
    """Whether a command runs code its input hands it: a shell (given a -c
    script, when a command of that script does), eval, ``.``, ``source``,
    or an interpreter reading its code from its input (not one given code
    inline, a script or a module, for which the input is data)."""
    if run[0] in _SHELLS:
        script = _shell_script(run[1:])
        if script is None or depth >= _MAX_NESTING:
            return True   # its program from its input, or a script that may read it
        try:
            segments = _segmentize(_lex(script))[0]
        except ValueError:
            return True
        return any(_takes_code(inner, depth + 1) for seg in segments for inner in _commands(seg, depth + 1))
    return run[0] in _SHELL_READERS or run[0] == "eval" or _code_source(run[0], run[1:]) == "input"


def _delegates(words: list) -> bool:
    """Whether a sub-command runs another command: something before it, a
    script or nested command it hands on, a shell (whatever it reads its
    commands from, ``.`` and ``source`` included), or an interpreter handed
    code inline."""
    runs, scripts = _runs(words)
    own = runs[0] if runs else []
    name = os.path.basename(own[0]) if own else ""
    return (len(own) < len(words) or len(runs) > 1 or bool(scripts)
            or name in _SHELL_READERS + ("eval", "su", "runuser") or _code_source(name, own[1:]) == "inline")


def _commands(words: list, depth: int = 0) -> list:
    """The commands a sub-command runs, by their names (each a word list),
    its scripts' and substitutions' included (``eval sh`` runs ``sh``)."""
    runs, scripts = _runs(words, depth)
    found = [[os.path.basename(run[0])] + run[1:] for run in runs if run]
    for script in dict.fromkeys(scripts + [body for word in words for body in _substitutions(word)]):
        if script is _TOO_DEEP or depth >= _MAX_NESTING or not _spend():
            continue
        try:
            segments = _segmentize(_lex(script))[0]
        except ValueError:
            continue
        found += [run for seg in segments for run in _commands(seg, depth + 1)]
    return found


_SHELL_LONG = ("debugger", "dump-po-strings", "dump-strings", "help", "login", "noediting", "noprofile", "norc",
               "posix", "pretty-print", "restricted", "verbose", "version", "init-file", "rcfile")


def _shell_options(args: list) -> tuple:
    """How a shell reads its arguments: whether -c and -s are given, and
    where its operands start. Short options may be clustered (``-co
    errexit``: each o or O takes the next word); long ones take one dash or
    two (``-login``); "-" or "--" ends them."""
    script = stdin = False
    i = 0
    while i < len(args) and args[i][:1] in ("-", "+"):
        arg = args[i]
        i += 1
        if arg in ("-", "+", "--"):
            break
        name = arg.lstrip("-")
        if arg.startswith("--") or (arg[0] == "-" and name in _SHELL_LONG):
            i += name in ("init-file", "rcfile")
            continue
        if arg[0] == "-":
            script = script or "c" in arg[1:]
            stdin = stdin or "s" in arg[1:]
        i += arg.count("o") + arg.count("O")
    return script, stdin, i


def _program_from_input(run: list) -> bool:
    """Whether a command reads the shell program it runs from its input: a
    shell given no -c script and no script file (or -s), or ``.``/``source``
    of the input itself."""
    name, args = run[0], run[1:]
    if name in (".", "source"):
        return args[:1] in (["/dev/stdin"], ["/dev/fd/0"], ["/proc/self/fd/0"])
    if name not in _SHELLS:
        return False
    script, stdin, i = _shell_options(args)
    return not script and (stdin or i >= len(args))


def _shell_script(args: list):
    """The script a shell's arguments give it with -c, or None
    (_shell_options)."""
    script, _, i = _shell_options(args)
    return args[i] if script and i < len(args) else None


_MAX_CLUSTER = 64   # a longer option word isn't read for an attached path (permissive: confirmed)


def _candidates(word: str) -> list:
    """The paths one word may name, for the block rules: the word, the value
    after "=" in it, and what follows the option letters of an option word
    (``-f/etc/shadow``, ``-o.bashrc``, ``-afvt.ssh``)."""
    found = [word]
    if "=" in word:
        found.append(word.split("=", 1)[1])
    if word.startswith("-"):
        for mark in ("/", "~"):
            if mark in word:
                found.append(word[word.index(mark):])
        if not word.startswith("--"):
            # After any letter of a cluster (-afvt.ssh is -a -f -v -t .ssh), up to _MAX_CLUSTER.
            k = 2
            while k < min(len(word), _MAX_CLUSTER) and word[k - 1].isalnum():
                found.append(word[k:])
                k += 1
    return list(dict.fromkeys(c for c in found if c))


_RANGE = re.compile(r"(-?[0-9]{1,9}|[A-Za-z])\.\.(-?[0-9]{1,9}|[A-Za-z])(?:\.\.(-?[0-9]{1,9}))?")
_MAX_BRACES = 64


def _braces(word: str) -> list:
    """The words the shell's brace expansion makes of ``word``
    (``{a,b}``, ``{1..3}``, nested); past _MAX_BRACES, the word with each
    outermost group as a glob. Once per word and decision."""
    followed = _FOLLOWED.get()
    if followed is not None and ("braces", word) in followed:
        return followed[("braces", word)]
    words = _expanded(word)
    if followed is not None:
        followed[("braces", word)] = words
    return words


def _expanded(word: str) -> list:
    done, todo = [], [word]
    steps = 0
    while todo:
        current = todo.pop()
        group = _brace_group(current)
        if group is None:
            done.append(current)
            continue
        start, end, items = group
        todo += [current[:start] + item + current[end + 1:] for item in items]
        steps += 1   # each a scan of the word: as bounded as the words it makes
        if len(done) + len(todo) > _MAX_BRACES or steps > _MAX_BRACES:
            # Once more with a leading dot where an alternative has one.
            return [_globbed(word, "")] + ([_globbed(word, ".")] if re.search(r"[{,]\.", word) else [])
    return done


def _brace_group(word: str):
    """The first brace group the shell expands in ``word``: ``(start, end,
    items)``, at most _MAX_BRACES + 1 items, or None. One pass finds every
    group (``${...}`` is not one)."""
    open_groups, groups = [], []
    for i, ch in enumerate(word):
        if ch == "{":
            open_groups.append((i, None if word[i - 1:i] == "$" else []))
        elif ch == "," and open_groups and open_groups[-1][1] is not None:
            open_groups[-1][1].append(i)
        elif ch == "}" and open_groups:
            start, commas = open_groups.pop()
            if commas is not None:
                groups.append((start, i, commas))
    for start, end, commas in sorted(groups):
        if commas:
            bounds = [start] + commas + [end]
            return start, end, [word[a + 1:b] for a, b in zip(bounds, bounds[1:])][:_MAX_BRACES + 1]
        sequence = _RANGE.fullmatch(word[start + 1:end])
        if not sequence:
            continue
        first, last, step = sequence.group(1), sequence.group(2), abs(int(sequence.group(3) or 1)) or 1
        if first.lstrip("-").isdigit() and last.lstrip("-").isdigit():
            low, high, name = int(first), int(last), str
        elif first.isalpha() and last.isalpha():
            low, high, name = ord(first), ord(last), chr
        else:
            continue
        way = 1 if high >= low else -1
        values = range(low, high + way, step * way)[:_MAX_BRACES + 1]
        return start, end, [name(v) for v in values]
    return None


def _globbed(word: str, lead: str) -> str:
    """``word`` with each outermost brace group as ``lead`` and ``*`` (a
    glob's ``*`` alone never matches a leading dot)."""
    out, depth = [], 0
    for i, ch in enumerate(word):
        if ch == "{" and (depth or word[i - 1:i] != "$"):
            out.append(lead + "*" if not depth else "")
            depth += 1
        elif ch == "}" and depth:
            depth -= 1
        elif not depth:
            out.append(ch)
    return "".join(out)


def _touches_sensitive(policy: Policy, word: str, cwd: str, known: bool = False) -> bool:
    """Whether a word may name a sensitive path; ``known`` for a flag the
    command's table lists, which carries no path."""
    for expanded in dict.fromkeys([word] + _braces(word)):   # quoted, the shell keeps it as it is
        for candidate in [expanded] if known else _candidates(expanded):
            path = policy.joined(candidate, cwd)
            if any(ch in candidate for ch in "*?["):
                if policy.may_glob_sensitive(path):
                    return True
            elif policy.is_sensitive(path):
                return True
    return False


def _segment_rules(policy: Policy, tokens: list, cwd: str, depth: int = 0):
    """The block (and specific confirm) rules for one sub-command, for each
    command it runs (_runs), and the scripts it hands a shell or runs in a
    substitution."""
    words = [os.path.basename(t) for t in tokens]
    runs, scripts = _runs(tokens, depth)
    scripts = scripts + [body for token in tokens for body in _substitutions(token)]
    runs = [[os.path.basename(t) for t in run] for run in runs if run]
    for run in runs:
        if run[0] in _POWER:
            return RuleDecision(BLOCK, f"{run[0]} is blocked")
        if run[0] in _POWER_WORDS:
            verbs, valued = _POWER_WORDS[run[0]]
            verb = _verb(run[1:], valued)
            if verb in verbs:
                return RuleDecision(BLOCK, f"{run[0]} {verb} is blocked")
    if any(w == "mkfs" or w.startswith("mkfs.") for w in words):
        return RuleDecision(BLOCK, "mkfs is blocked")
    if "dd" in words and any(t.startswith("of=/dev/") for t in tokens):
        return RuleDecision(BLOCK, "dd writing to a device is blocked")
    flags = LITERAL_COMMANDS.get(runs[0][0], ({},))[0] if runs else {}
    for token in tokens:
        if _touches_sensitive(policy, token, cwd, known=token in flags):
            return RuleDecision(BLOCK, f"command touches sensitive path {token}")
    nested = None
    for script in dict.fromkeys(scripts):   # each once
        decision = (_block_rules(policy, script, cwd, depth + 1)
                    if depth < _MAX_NESTING and script is not _TOO_DEEP and _spend()
                    else RuleDecision(CONFIRM, "commands nested too deep to check; confirmation required"))
        if decision is not None and decision.action == BLOCK:
            return decision
        nested = nested or decision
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
    for run in runs:
        first = run[0]
        if first in _PKG_MANAGERS and ("install" in run or (first in ("npm", "pnpm", "yarn") and "i" in run)):
            return RuleDecision(CONFIRM, "package installation changes the system; confirmation required")
        if first == "systemctl" and (len(run) < 2 or run[1] not in policy.readonly_systemctl):
            sub = run[1] if len(run) > 1 else ""
            return RuleDecision(CONFIRM, f"systemctl {sub} may change the system; confirmation required")
        if first == "find" and any(t in _FIND_ACTIONS for t in run):
            return RuleDecision(CONFIRM, "find that runs, deletes or writes; confirmation required")
    return nested


def _block_rules(policy: Policy, command: str, cwd: str, depth: int = 0):
    """BLOCK, a specific CONFIRM, or None when no rule fires."""
    try:
        tokens = _lex(command)
    except ValueError:
        return RuleDecision(CONFIRM, "command could not be parsed (unbalanced quotes); "
                                     "confirmation required")
    segments, redirs, links = _segmentize(tokens)
    if policy.block_sudo:
        # Each of them as a command run; sudo also as any word (or its last
        # name), but in the path operands of a table command, which only reads them.
        named: set = set()
        for seg in segments:
            runs = [run for run in _runs(seg, depth)[0] if run]
            named |= {os.path.basename(run[0]) for run in runs}
            first = runs[0][0] if runs else ""
            if "sudo" in {os.path.basename(t) for t in seg} and LITERAL_COMMANDS.get(first, (None, ""))[1] != "paths":
                named.add("sudo")
        for name in _SUDO:
            if name in named:
                return RuleDecision(BLOCK, f"{name} is blocked by the default policy")
    # A download reaching where a command takes code: its input (by a pipe,
    # or a process substitution it reads or writes), or a substitution in
    # that place of its words.
    pipes, feeds = links
    redirected = {index for op, target, index in redirs if op in ("<", "<<", "<<<", "<>")}   # its input a file
    for index, seg in enumerate(segments):
        raw = [run for run in _runs(seg, depth)[0] if run]
        for run in raw:   # a quoted substitution in a word it runs as code, or as the command
            base = os.path.basename(run[0])
            words = [run[0]] + [run[1 + k] for k in sorted(_code_words(base, run[1:])[0]) if k < len(run) - 1]
            if any(("$(" in w or "`" in w) and _downloads(w, depth) for w in words):
                return RuleDecision(BLOCK, "running a remote download as code is blocked")
    for index, seg in enumerate(segments):
        if not any(run[0] in _DOWNLOADERS for run in _commands(seg, depth)):
            continue
        for target, how in _reached(index, pipes, feeds):
            if how is None or how == "input":   # its input (by a pipe, unless a file replaces it)
                if (how == "input" or target not in redirected) and any(
                        _takes_code([os.path.basename(run[0])] + run[1:], depth)
                        for run in _runs(segments[target], depth)[0] if run):
                    return RuleDecision(BLOCK, "running a remote download as code is blocked")
            elif _feeds_code(segments[target][:how[1] + 1], how[0], depth):
                return RuleDecision(BLOCK, "running a remote download as code is blocked")
    for op, target, index in redirs:
        if not target or (op in (">&", "<&") and re.fullmatch(r"[0-9]+|-", target)):
            continue   # none, or another file descriptor (2>&1)
        # Reading (<, <<<, <>) as much as writing.
        if _touches_sensitive(policy, target, cwd):
            return RuleDecision(BLOCK, f"redirection touches sensitive path {target}")
        if op == "<<<" and index < len(segments) and any(
                _program_from_input(run) for run in _commands(segments[index], depth)):
            # A shell reads its commands from it.
            decision = (_block_rules(policy, target, cwd, depth + 1) if depth < _MAX_NESTING
                        else RuleDecision(CONFIRM, "commands nested too deep to check; confirmation required"))
            if decision is not None and decision.action == BLOCK:
                return decision
        if op in _WRITE_REDIRECTIONS:
            # The shell opens it through a link at its end, as a write by name doesn't; each brace alternative.
            for name in dict.fromkeys([target] + _braces(target)):
                joined = policy.joined(name, cwd)
                for path in (joined, _walk(joined)[0]):
                    refused = _refused_write(policy, path, target, "redirection writes to") if path else None
                    if refused is not None:
                        return refused
    found = None
    for seg in segments:
        decision = _segment_rules(policy, seg, cwd, depth)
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
    if _delegates(words):
        return _prefixed(policy, words[0])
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
        named = _names_protected(policy, args, cwd) if policy.default_shell_action == ALLOW else None
        if named is not None:
            # What it does with them the guard doesn't know: never allowed by default.
            return RuleDecision(CONFIRM, f"{name} names {named}: a place code runs from, a system or a "
                                         "sensitive path, or a directory above one; confirmation required",
                                by_default=True)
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


def _names_protected(policy: Policy, words: list, cwd: str | None):
    """The first of a command's words that names a protected path, or None:
    a place code runs from, a system or a sensitive path, by where it leads
    too, or a directory above one (what lands in it by name can be one);
    or whose last name would be one in the working directory (a download
    there keeps its name); or one of _SUDO or _POWER, by name or absolute
    path. A relative word without a working directory the guard can follow
    counts."""
    seen = set()
    for word in words:
        if word.startswith("-") and not word.startswith("--") and len(word) > _MAX_CLUSTER:
            return word   # too long to read every value it may carry
        if os.path.basename(word) in _SUDO + _POWER and (word.startswith("/") or "/" not in word):
            return word   # a program it may run
        for candidate in _candidates(word):
            if candidate in seen:
                continue
            seen.add(candidate)
            if cwd is None and not candidate.startswith(("/", "~")):
                return word
            joined = policy.joined(candidate, cwd or policy.home)
            for path in (joined, _walk(joined)[0]):
                if path and (policy.is_sensitive(path) or policy.is_system_write(path) or policy.loads_code(path)
                             or policy.holds_protected(path)):
                    return word
            name = os.path.basename(candidate.rstrip("/"))
            here = os.path.join(cwd or policy.home, name)
            if name and (policy.is_sensitive(here) or policy.is_system_write(here) or policy.loads_code(here)):
                return word
    return None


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


def _prefixed(policy: Policy, word: str) -> RuleDecision:
    """A command run through another (an assignment, env, nice, eval,
    sh -c, find -exec, ...), which the guard doesn't read as the table's:
    never allowed by a permissive default, still blocked by a strict one."""
    action = worse(policy.default_shell_action, CONFIRM)
    return RuleDecision(action, f"{word} runs another command"
                                + ("" if action == BLOCK else "; confirmation required"), by_default=True)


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
        if decision is None and _delegates(words):
            decision = _prefixed(policy, words[0])
        elif decision is None and kind == "unlisted":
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
        for target in (path, reached):
            refused = _refused_write(policy, target, raw) if target else None
            if refused is not None:
                return refused
        return RuleDecision(CONFIRM, f"{raw} names a directory, not a file; confirmation required")
    if command == "file.read":
        if _walk(path)[1] == UNKNOWN:
            return RuleDecision(CONFIRM, f"{raw} is not a path the guard can follow; "
                                         "confirmation required")
        return RuleDecision(ALLOW, "file read on a non-sensitive path")
    # A system path or code by its own spelling stays one, wherever a link
    # in it leads (main's rule), as does an entry a link leads into one.
    refused = _refused_write(policy, path, raw)
    if refused is not None:
        return refused
    entry, state = _entry(path)
    if state == UNKNOWN:
        return RuleDecision(CONFIRM, f"{raw} is not a path the guard can follow; "
                                     "confirmation required")
    refused = _refused_write(policy, entry, raw)
    if refused is not None:
        return refused
    # Inside the home as spelled, against the home as configured (main's
    # rule), and as the entry it resolves to: a spelling outside it can be
    # pointed elsewhere after the check.
    spelled = "/" + "/".join(_lexical(path.split("/")))
    home = "/" + "/".join(_lexical(policy.home.split("/")))
    if policy.in_home(entry) and _under((spelled,), {home}, strictly=True):
        if policy.in_hidden(path) or policy.in_hidden(entry):
            return RuleDecision(CONFIRM, f"{raw} is a hidden file of the home, where programs keep their "
                                         "startup, settings and hooks; confirmation required")
        runs = _runs_later(policy, entry) or (_runs_later(policy, path) if path != entry else "")
        if runs:
            return RuleDecision(CONFIRM, f"{raw} {runs}; confirmation required")
        return RuleDecision(ALLOW, "single file write inside the account home")
    return RuleDecision(CONFIRM, f"write outside the account home ({raw}); confirmation required")


_VENV_DIRS = ("bin", "lib", "lib64", "include", "Scripts")


def _runs_later(policy: Policy, entry: str) -> str:
    """Why a write to ``entry`` in the home may change what runs, or "": it
    leaves an executable file (the write keeps the mode of what the entry
    leads to, as fileops does, so a link to a program or a directory counts),
    or it is part of a Python virtual environment: its pyvenv.cfg, beside
    one (in a directory up to and including the home) or in its bin, lib or
    include directories."""
    try:
        if os.stat(entry).st_mode & 0o111:
            return "would be left executable (the write keeps the mode of what it replaces)"
    except OSError:
        pass
    if os.path.basename(entry) == "pyvenv.cfg":
        return "would make its directory a Python virtual environment"
    home = _walk(policy.home)[0] or policy.home
    directory = os.path.dirname(entry)
    while _under((directory,), {home}):
        if os.path.lexists(os.path.join(directory, "pyvenv.cfg")):
            first = os.path.relpath(entry, directory).split("/")[0]
            if "/" not in os.path.relpath(entry, directory) or first in _VENV_DIRS:
                return "is part of a Python virtual environment"
            # (a project that is also an environment's root: its other files are its own; an outer one's still count)
        parent = os.path.dirname(directory)
        if parent == directory:
            break
        directory = parent
    return ""


def _refused_write(policy: Policy, path: str, raw: str, how: str = "write to"):
    """BLOCK for a write into a system path or a place code runs from, else None."""
    if policy.is_system_write(path):
        return RuleDecision(BLOCK, f"{how} system path {raw} is blocked")
    if policy.loads_code(path):
        return RuleDecision(BLOCK, f"{how} {raw} is blocked: code runs from there later")
    return None


def evaluate(policy: Policy, command: str, params: dict) -> RuleDecision:
    """Layer 1 decision for one gadget command."""
    followed, work = _FOLLOWED.set({}), _WORK.set([_MAX_WORK])
    try:
        return _evaluate(policy, command, params or {})
    finally:
        _WORK.reset(work)
        _FOLLOWED.reset(followed)


def _evaluate(policy: Policy, command: str, params: dict) -> RuleDecision:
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
