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

"""Muse Gadget Guard: a three-valued check in front of the executor.

Every command Muse sends a Linux gadget passes through ``Guard.check``
before it runs (see ``GuardedService`` in ``service.py``):

1. Layer 1 (``policy``): deterministic rules that need no context.
2. Layer 2 (``scope``): whether the call stays inside what the user
   actually asked for. Only evaluated when a request is supplied; when
   it is not, the ledger records ``not_evaluated`` for this layer.

The combined decision is ``allow``, ``confirm`` or ``block`` (block beats
confirm beats allow). Every decision is appended to a tamper-evident
ledger (``ledger``).

**``check`` always returns a ``Decision`` and never raises.** If policy
evaluation, the scope check or the ledger append fails for any reason, the
error is turned into a ``block`` decision ("fail closed"), so the caller —
and therefore Muse — always receives an answer instead of an exception.
Failing closed on an internal error is deliberate: see ``README.md``.

This guard does not make an agent safe. It is one layer, alongside
least-privilege accounts, sandboxing and human confirmation, and it will
miss things — obfuscated shell commands in particular can slip past the
Layer 1 rules. What it adds is a decision point and evidence: every call,
its decision, and a chain that shows if the record changed.
"""

from __future__ import annotations

import logging
import os
from dataclasses import dataclass

from command_guard import policy as policy_module
from command_guard.ledger import Ledger, mask_secrets, summarize_params
from command_guard.policy import BLOCK, Policy, load_policy, worse
from command_guard.scope import ScopeChecker

log = logging.getLogger(__name__)

DEFAULT_LEDGER_PATH = "/var/lib/musegadget-guard/ledger.jsonl"


@dataclass(frozen=True)
class GuardContext:
    """Context a caller may attach to a check. ``request`` is the user's
    own wording, when the caller has it; the current gadget protocol does
    not pass it to the executor, so it is usually None."""
    request: str | None = None


@dataclass(frozen=True)
class Decision:
    action: str              # allow / confirm / block
    reason: str
    layer1: str              # layer 1 action
    layer2: str              # evaluated action, or "not_evaluated"


class Guard:
    def __init__(self, policy: Policy | None = None, ledger: Ledger | None = None,
                 home: str = "", scope_checker: ScopeChecker | None = None,
                 evaluate=None) -> None:
        self.home = home or os.path.expanduser("~")
        self.policy = policy or load_policy(home=self.home)
        self.ledger = ledger
        self.scope_checker = scope_checker or ScopeChecker(home=self.home)
        # Layer 1, in this process by default; the service runs it as the
        # account commands run as (service.AccountEvaluator).
        self.evaluate = evaluate

    def check(self, command: str, params: dict,
              request: str | None = None,
              context: GuardContext | None = None, evaluate=None) -> Decision:
        """Return a Decision for one command. Never raises: any internal
        failure becomes a ``block`` decision so Muse always gets an answer.
        ``evaluate`` runs Layer 1 for this check (default: the guard's)."""
        try:
            decision = self._decide(command, params, request, context, evaluate)
        except Exception as exc:  # noqa: BLE001 - deliberately catch everything
            log.exception("guard check failed; failing closed")
            return self._failed_closed(command, f"guard check error: {type(exc).__name__}")

        if self.ledger is not None:
            try:
                self.ledger.append(
                    command=command,
                    params_summary=summarize_params(command, params or {}),
                    layer1=decision.layer1,
                    layer2=decision.layer2,
                    final=decision.action,
                    reason=mask_secrets(decision.reason),   # it may quote the command
                )
            except Exception as exc:  # noqa: BLE001
                # The ledger is the guard's evidence. If we cannot record a
                # decision we cannot stand behind having allowed it, so we
                # fail closed rather than run an unrecorded command.
                log.exception("guard ledger append failed; failing closed")
                return self._failed_closed(command, f"ledger append error: {type(exc).__name__}")
        return decision

    def _decide(self, command: str, params: dict,
                request: str | None, context: GuardContext | None, evaluate=None) -> Decision:
        if request is None and context is not None:
            request = context.request
        params = params or {}

        layer1 = (evaluate or self.evaluate or policy_module.evaluate)(self.policy, command, params)
        scope = self.scope_checker.check(request, command, params)

        action = layer1.action
        reason = layer1.reason
        layer2_label = scope.status if scope.action is None else scope.action
        if scope.action is not None:
            combined = worse(action, scope.action)
            if combined != action:
                action = combined
                reason = scope.reason
            elif scope.action != "allow":
                reason = f"{reason}; scope: {scope.reason}"

        return Decision(action=action, reason=reason,
                        layer1=layer1.action, layer2=layer2_label)

    def _failed_closed(self, command: str, reason: str) -> Decision:
        decision = Decision(action=BLOCK, reason=reason, layer1=BLOCK, layer2="error")
        # Best-effort: try to leave a trace, but never let this raise either.
        if self.ledger is not None:
            try:
                self.ledger.append(
                    command=command, params_summary={}, layer1=BLOCK,
                    layer2="error", final=BLOCK, reason=reason,
                )
            except Exception:  # noqa: BLE001
                log.warning("could not record fail-closed decision for %s", command)
        return decision


def build_guard(home: str = "") -> Guard:
    """Build a guard from the environment, for the service entry point.

    MUSEGADGET_GUARD_POLICY: path to a policy.json (default: the one next
    to this package, or the built-in policy when there is none). A path to
    nothing raises FileNotFoundError. MUSEGADGET_GUARD_LEDGER: ledger path
    (default: /var/lib/musegadget-guard/ledger.jsonl).
    """
    home = home or os.path.expanduser("~")
    policy = load_policy(path=os.environ.get("MUSEGADGET_GUARD_POLICY") or None, home=home)
    ledger_path = os.environ.get("MUSEGADGET_GUARD_LEDGER") or DEFAULT_LEDGER_PATH
    return Guard(policy=policy, ledger=Ledger(ledger_path), home=home)
