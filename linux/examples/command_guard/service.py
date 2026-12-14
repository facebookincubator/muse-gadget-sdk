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

"""A ``Service`` subclass that guards every command Muse invokes.

This is the whole integration. The ``musegadget`` package exposes exactly
the seam a gadget needs (see "Building a gadget" in ``linux/AGENTS.md``):
``Service.run_command(name, params, timeout_ms)`` handles each command from
Muse and, by default, calls the ``Executor``. ``GuardedService`` overrides
only that one method — it runs the guard first, and lets the command
through to the base implementation only on an ``allow``.
``service.run_service`` runs it as it runs the plain ``Service``.

``run_command`` runs in a worker thread and commands can run concurrently;
the guard's ledger is locked accordingly (see ``ledger.py``).

Run it exactly like ``musegadget run``, but through this example:

    sudo PYTHONPATH=linux/examples \\
    MUSEGADGET_GUARD_POLICY=/path/policy.json \\
    MUSEGADGET_GUARD_LEDGER=/var/lib/musegadget-guard/ledger.jsonl \\
    /opt/musegadget/venv/bin/python -m command_guard.service run --run-as pi

or from your own code:

    from command_guard.service import GuardedService
    from command_guard.guard import build_guard
    service = GuardedService(identity=..., executor=..., guard=build_guard(home))
    await service.run()
"""

from __future__ import annotations

import argparse
import dataclasses
import functools
import itertools
import json
import logging
import os
import stat
import subprocess
import sys
from dataclasses import dataclass

from musegadget import __version__, commands, config, identity as identity_mod, reaper
from musegadget.executor import Account, Executor, error
from musegadget.service import Service, run_service

from command_guard import policy as policy_module
from command_guard.guard import Guard, build_guard

log = logging.getLogger("command_guard")


@dataclass
class GuardedService(Service):
    """A ``Service`` that checks every command through a ``Guard`` first.

    ``guard=None`` behaves exactly like the base ``Service`` — the guard is
    opt-in. Being a dataclass subclass, it just adds one field with a
    default; everything else (reconnect loop, token rotation, local socket)
    is inherited unchanged.
    """

    guard: Guard | None = None

    def __post_init__(self) -> None:
        super_post_init = getattr(super(), "__post_init__", None)
        if super_post_init is not None:
            super_post_init()
        account = self.executor.account
        if self.guard is None:
            return
        for home in (self.guard.home, self.guard.policy.home):
            if os.path.normpath(home) != os.path.normpath(account.home):
                raise ValueError(f"the guard was built for the home {home}, but commands run "
                                 f"as {account.name}, whose home is {account.home}")
        # Commands, and the guard's checks, run as that account only when
        # this process can switch to it (as root) or already is it.
        if os.geteuid() not in (0, account.uid):
            raise ValueError(f"commands would run as {account.name}, but this service runs as "
                             f"uid {os.geteuid()} and can't switch to it: run it as root or as "
                             f"{account.name}")
        self.guard.policy = _with_own_files(self.guard.policy, self.guard.ledger, account)
        # Layer 1 follows paths as this service's command account, unless
        # the caller gave the guard an evaluator of its own (and with it, the
        # responsibility for what that account can change).
        self._evaluate = None
        if self.guard.evaluate is None:
            if os.geteuid() == 0:
                problems = install_problems(account, self.guard.policy.path or None)
                if problems:
                    raise ValueError(_install_message(problems, account))
            else:
                log.warning("not running as root, so commands run as %s, who can change the "
                            "guard's own files: the install check needs a root service",
                            account.name)
            self._evaluate = AccountEvaluator(account)

    def run_command(self, name: str, params: dict, timeout_ms: int | None = None) -> dict:
        """Guard one command, then delegate to the base executor on allow.

        The guard never raises (see ``Guard.check``); the extra try/except
        here is a final belt-and-braces guarantee that Muse always receives
        a result dict and never an exception from this thread.
        """
        guard = self.guard
        if guard is None:
            return super().run_command(name, params, timeout_ms)
        try:
            decision = guard.check(name, params or {}, evaluate=guard.evaluate or self._evaluate)
            if decision.action != "allow":
                return error(f"guard: {decision.action}: {decision.reason}")
            return super().run_command(name, params, timeout_ms)
        except Exception as exc:  # noqa: BLE001 - never surface an exception to Muse
            log.exception("guarded run_command failed; failing closed")
            return error(f"guard: block: internal error ({type(exc).__name__})")


def _with_own_files(policy, ledger, account: Account):
    """``policy`` protecting the gadget's own files wherever they are
    configured: its state (the pairing's tokens) and the guard's ledger,
    never read or written; what it loads (the owner's drop-in commands, the
    guard's policy, and the import roots of the guard and musegadget, where
    a sitecustomize.py would run too) and the places code runs from that
    this environment moves (policy.configured_code_paths), never written. A state directory
    that holds the home can't be protected without the home: refused."""
    state = _own_state_dir(policy, account)
    secret = [state.rstrip("/") + "/"]
    if ledger is not None:
        secret.append(policy_module._absolute(ledger.path))
    roots = (os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
             os.path.dirname(os.path.dirname(os.path.abspath(sys.modules["musegadget"].__file__))))
    code = [policy_module._absolute(str(config.commands_dir())).rstrip("/") + "/",
            *(root.rstrip("/") + "/" for root in roots),
            policy.path or policy_module.default_policy_path(),
            *policy_module.configured_code_paths(policy.home, os.environ)]
    return dataclasses.replace(
        policy,
        sensitive_paths=policy.sensitive_paths + [p for p in secret if p not in policy.sensitive_paths],
        code_paths=policy.code_paths + [p for p in code if p not in policy.code_paths])


def _own_state_dir(policy, account: Account) -> str:
    """The client's state directory, refused when it holds the account's home."""
    state = policy_module._absolute(str(config.state_dir()))
    states = {os.path.normpath(state), os.path.realpath(state)}
    homes = {os.path.normpath(policy.home), os.path.realpath(policy.home)}
    if any(home == held or home.startswith(held.rstrip("/") + "/") for home in homes for held in states):
        raise ValueError(f"the client's state directory {state} holds {account.name}'s home {policy.home}, so "
                         f"the guard can't keep the pairing from its commands: point {config.STATE_DIR_ENV} at a "
                         "directory of its own")
    return state


# The evaluator child: runs the policy code it is given on the request.
_LAUNCH = """
import json, sys, types
payload = json.load(sys.stdin)
module = types.ModuleType("command_guard_policy")
sys.modules[module.__name__] = module
exec(compile(payload["source"], "command_guard/policy.py", "exec"), module.__dict__)
json.dump(module.answer(payload["request"]), sys.stdout)
"""


def install_problems(account: Account, policy_path: str | None = None) -> list:
    """What the command account could change that the guard runs or reads:
    its code, the musegadget package, the Python running it, its policy.
    A guard whose code the guarded account can rewrite (one file.write away)
    guards nothing, so a root service won't start on one. (A service that
    isn't root runs as that account, which can change all of it anyway.)"""
    uid, groups = account.uid, set(os.getgrouplist(account.name, account.gid))
    here = os.path.dirname(os.path.abspath(__file__))
    package = os.path.dirname(os.path.abspath(sys.modules["musegadget"].__file__))
    # The interpreter as launched (with each link it goes through; the
    # evaluator runs where they lead, _python()), the standard library it
    # imports, and the policy file as named (configured or packaged).
    roots = [here, package, sys.executable, _python(),
             os.path.dirname(os.path.abspath(os.__file__)),
             policy_path or policy_module.default_policy_path()]
    problems = []
    for root in roots:
        tree = _tree(root) if os.path.isdir(root) and root in (here, package) else ()
        for path in itertools.chain([root], tree):
            if path is None or _changeable_by(path, uid, groups):
                problems.append(path or root)
                break
    return problems


def _tree(root: str):
    """Every path below ``root`` as an import can reach it: a linked
    directory is entered too, each real directory once. None for a
    directory that can't be listed."""
    seen, todo = set(), [root]
    while todo:
        top = todo.pop()
        real = os.path.realpath(top)
        if real in seen:
            continue
        seen.add(real)
        try:
            names = sorted(os.listdir(top))
        except OSError:
            yield None
            return
        for name in names:
            path = os.path.join(top, name)
            yield path
            if os.path.isdir(path):
                todo.append(path)


def _changeable_by(path: str, uid: int, groups: set) -> bool:
    """Whether ``uid`` could change what opening ``path`` finds: the file,
    or a link on the way to it (the name as written, each link and where it
    leads), is the account's own or writable by it, or a directory above
    one is (a sticky one protects the entries that aren't the account's).
    Where a name on the way doesn't exist: whether it could make it there."""
    entries = _entries(path)
    return entries is None or any(_chain_changeable(entry, uid, groups, leaf)
                                  for entry, leaf in entries)


def _entries(path: str):
    """What the kernel reaches opening ``path``, each where it really is, as
    ``(entry, leaf)``: every link on the way (its own entry), every directory
    it enters and leaves again with ``..`` (only its entry counts, not what
    it holds: leaf False), then the file, or, where a name doesn't exist,
    the directory it would be made in. Every other directory it looks a
    name up in is above one of these. None when it can't be followed (a
    link loop, a name under a file, an error)."""
    todo = [name for name in reversed(policy_module._absolute(path).split("/"))
            if name not in ("", ".")]
    here, entries, hops = "/", [], 0
    while todo:
        name = todo.pop()
        if name == "..":
            if here != "/":
                entries.append((here, False))
            here = os.path.dirname(here)
            continue
        entry = os.path.join(here, name)
        try:
            info = os.lstat(entry)
        except FileNotFoundError:
            return entries + [(here, True)]
        except OSError:
            return None
        if not stat.S_ISLNK(info.st_mode):
            here = entry
            continue
        hops += 1
        if hops > 40:
            return None
        try:
            target = os.readlink(entry)
        except OSError:
            return None
        entries.append((entry, True))
        if target.startswith("/"):
            here = "/"
        todo += [name for name in reversed(target.split("/")) if name not in ("", ".")]
    return entries + [(here, True)]


def _python() -> str:
    """The interpreter the evaluator runs: where sys.executable's links lead,
    taken once, so no link hop can be swapped after it was checked."""
    return os.path.realpath(sys.executable)


def _install_message(problems: list, account: Account) -> str:
    return (f"{', '.join(problems)} can be changed by {account.name}, whose commands the guard "
            f"checks. Install the guard and its policy where {account.name} can't write (as "
            f"install.sh installs musegadget under /opt/musegadget).")


def _chain_changeable(path: str, uid: int, groups: set, leaf: bool = True) -> bool:
    """Whether ``uid`` could change the entry ``path`` names: it, or a
    directory above it, is the account's own; it is writable by the account;
    or a directory above it is (a sticky one protects the entries that
    aren't the account's). Below a directory the account can't search it
    reaches nothing, so nothing there counts, but a file with other names."""
    path = "/" + os.path.normpath(path).lstrip("/")   # "//x" is "/x"
    chain = []
    while True:
        try:
            chain.append((path, os.lstat(path)))
        except OSError:
            return True   # can't tell: count it
        parent = os.path.dirname(path)
        if parent == path:
            break
        path = parent
    # From the root down, the first directory the account can't search.
    reach = next((i for i in range(len(chain) - 1, 0, -1)
                  if not _searchable(*chain[i], uid, groups)), 0)
    for i, (path, info) in enumerate(chain):
        if i < reach and not (i == 0 and stat.S_ISREG(info.st_mode) and info.st_nlink > 1):
            continue
        if info.st_uid == uid:
            return True
        writable = bool(info.st_mode & stat.S_IWOTH) or (
            bool(info.st_mode & stat.S_IWGRP) and info.st_gid in groups)
        # A directory's entries change only for an account that may also
        # look names up in it.
        if stat.S_ISDIR(info.st_mode):
            writable = writable and _searchable(path, info, uid, groups)
        if writable and not stat.S_ISLNK(info.st_mode) and (
                (i == 0 and leaf) or not info.st_mode & stat.S_ISVTX):
            return True
    return False


def _searchable(path: str, info, uid: int, groups: set) -> bool:
    """Whether ``uid`` may look names up in ``path`` (anything but a
    directory, or an access ACL that may grant more than the mode bits,
    counts as yes)."""
    if uid == 0 or not stat.S_ISDIR(info.st_mode):
        return True
    if info.st_uid == uid:
        bit = stat.S_IXUSR
    elif info.st_gid in groups:
        bit = stat.S_IXGRP
    else:
        bit = stat.S_IXOTH
    if info.st_mode & bit:
        return True
    listxattr = getattr(os, "listxattr", None)
    try:
        return listxattr is None or "system.posix_acl_access" in listxattr(
            path, follow_symlinks=False)
    except OSError:
        return True


class AccountEvaluator:
    """Run Layer 1 in a child process as the account commands run as.

    The guard follows paths (links, directories) to decide, and the service
    runs as root: in-process it would see what that account can't, and its
    answers would tell a Muse turn about files the account has no access to.
    As the account, it sees what the command would. The child runs Python
    isolated and without site (-I -S), on the policy code this process read
    when it started, passed in: nothing the account can write (a module file,
    a .pth, PYTHON* variables) runs in it. Only a clean exit with exactly a
    decision counts; any failure is confirm.
    """

    def __init__(self, account: Account, timeout_s: float = 10.0) -> None:
        self.account = account
        self.timeout_s = timeout_s
        self.python = _python()
        with open(policy_module.__file__, encoding="utf-8") as fh:
            self.source = fh.read()

    def __call__(self, policy, command: str, params: dict):
        if command not in ("system.run", "file.read", "file.write"):
            return policy_module.evaluate(policy, command, params)   # reads no files
        request = json.dumps({"source": self.source, "request": {
            "policy": dataclasses.asdict(policy), "command": command, "params": params}})
        env = {"PATH": "/usr/bin:/bin", "LANG": "C.UTF-8"}
        options: dict = {}
        if os.geteuid() == 0 and self.account.uid != 0:
            options = dict(user=self.account.uid, group=self.account.gid,
                           extra_groups=os.getgrouplist(self.account.name, self.account.gid))
        try:
            proc = reaper.run([self.python, "-I", "-S", "-c", _LAUNCH], input=request.encode(),
                              capture_output=True, timeout=self.timeout_s, cwd="/", env=env,
                              start_new_session=True, **options)
            answer = json.loads(proc.stdout)
            if (proc.returncode == 0 and isinstance(answer, dict) and set(answer) == {"action", "reason"}
                    and answer["action"] in (policy_module.ALLOW, policy_module.CONFIRM, policy_module.BLOCK)):
                return policy_module.RuleDecision(answer["action"], str(answer["reason"]))
        except (OSError, ValueError, subprocess.SubprocessError, AttributeError):
            pass
        return policy_module.RuleDecision(
            policy_module.CONFIRM, f"the guard could not check this command as {self.account.name}; "
                                   "confirmation required")


def run_guarded_service(identity, executor: Executor, guard: Guard | None,
                        sdk_token: str | None = None) -> None:
    """Run a :class:`GuardedService` through ``service.run_service``, as a
    plain one runs."""
    run_service(identity, executor, sdk_token, make_service=functools.partial(GuardedService, guard=guard))


def _resolve_account(run_as: str | None) -> Account:
    if os.geteuid() == 0:
        if not run_as:
            raise SystemExit("Pass --run-as ACCOUNT (the account whose permissions "
                             "commands get).")
        try:
            return Account.lookup(run_as)
        except KeyError:
            raise SystemExit(f"Account {run_as!r} does not exist.")
    return Account.current()


def main(argv: list | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="command_guard.service",
        description="Run the Muse gadget service with the command guard in front.")
    parser.add_argument("command", nargs="?", default="run", choices=["run"])
    parser.add_argument(
        "--run-as",
        default=os.environ.get("MUSEGADGET_RUN_AS") or os.environ.get("SUDO_USER"),
        help="account whose permissions commands run with (default: the account that ran sudo)")
    parser.add_argument("-v", "--verbose", action="store_true")
    args = parser.parse_args(argv)
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s")

    account = _resolve_account(args.run_as)
    try:
        sdk_token = config.sdk_token()
    except ValueError as exc:
        log.warning("running without an SDK token: %s", exc)
        sdk_token = None

    try:
        guard = build_guard(home=account.home)
    except (OSError, ValueError) as exc:
        raise SystemExit(f"Can't load the guard's policy: {exc}")
    try:
        _own_state_dir(guard.policy, account)
    except ValueError as exc:
        raise SystemExit(str(exc))
    problems = install_problems(account, guard.policy.path or None) if os.geteuid() == 0 else []
    if problems:
        raise SystemExit(_install_message(problems, account))
    log.info("musegadget %s (command guard enabled): commands run as %s",
             __version__, account.name)
    drop_ins = commands.load(config.commands_dir())
    run_guarded_service(identity_mod.load_or_create(), Executor(account, drop_ins),
                        guard, sdk_token)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
