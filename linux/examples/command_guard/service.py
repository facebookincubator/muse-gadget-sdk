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
through to the base implementation only on an ``allow``. Nothing in the
core SDK changes.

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
import asyncio
import dataclasses
import json
import logging
import os
import signal
import subprocess
import sys
from dataclasses import dataclass

from musegadget import __version__, commands, config, identity as identity_mod, reaper
from musegadget.executor import Account, Executor, error
from musegadget.service import Service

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
        # Layer 1 follows paths as the account commands run as, unless the
        # caller gave the guard an evaluator of its own.
        if self.guard is not None and self.guard.evaluate is None:
            self.guard.evaluate = AccountEvaluator(self.executor.account)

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
            decision = guard.check(name, params or {})
            if decision.action != "allow":
                return error(f"guard: {decision.action}: {decision.reason}")
            return super().run_command(name, params, timeout_ms)
        except Exception as exc:  # noqa: BLE001 - never surface an exception to Muse
            log.exception("guarded run_command failed; failing closed")
            return error(f"guard: block: internal error ({type(exc).__name__})")


class AccountEvaluator:
    """Run Layer 1 in a child process as the account commands run as.

    The guard follows paths (links, directories) to decide, and the service
    runs as root: in-process it would see what that account can't, and its
    answers would tell a Muse turn about files the account has no access to.
    As the account, it sees what the command would. The child runs Python
    isolated (-I), so nothing the account wrote (a .pth in its user
    site-packages, PYTHON* variables) runs in it, and only a clean exit
    with a decision and nothing else counts. Any failure is confirm.
    """

    def __init__(self, account: Account, timeout_s: float = 10.0) -> None:
        self.account = account
        self.timeout_s = timeout_s

    def __call__(self, policy, command: str, params: dict):
        if command not in ("system.run", "file.read", "file.write"):
            return policy_module.evaluate(policy, command, params)   # reads no files
        request = json.dumps({"policy": dataclasses.asdict(policy), "command": command,
                              "params": params})
        examples = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
        launch = ("import sys; sys.path.insert(0, %r); "
                  "from command_guard.policy import main; sys.exit(main())" % examples)
        env = {"PATH": "/usr/bin:/bin", "LANG": "C.UTF-8"}
        options: dict = {}
        if os.geteuid() == 0 and self.account.uid != 0:
            options = dict(user=self.account.uid, group=self.account.gid,
                           extra_groups=os.getgrouplist(self.account.name, self.account.gid))
        try:
            proc = reaper.run([sys.executable, "-I", "-c", launch], input=request.encode(),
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
    """Run a :class:`GuardedService` the way ``service.run_service`` runs a
    plain one: install signal handlers, start the local socket, serve."""

    async def _main() -> None:
        service = GuardedService(identity=identity, executor=executor,
                                 guard=guard, sdk_token=sdk_token)
        loop = asyncio.get_running_loop()
        for signum in (signal.SIGTERM, signal.SIGINT):
            loop.add_signal_handler(signum, service.stop)
        server = await service.serve_local(config.socket_path())
        try:
            await service.run()
        finally:
            server.close()

    asyncio.run(_main())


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

    guard = build_guard(home=account.home)
    log.info("musegadget %s (command guard enabled): commands run as %s",
             __version__, account.name)
    drop_ins = commands.load(config.commands_dir())
    run_guarded_service(identity_mod.load_or_create(), Executor(account, drop_ins),
                        guard, sdk_token)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
