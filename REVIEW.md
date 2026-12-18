# Reviewing Pull Requests

Maintainer guidance for reviewing pull requests in this repository. Keep reviews short, concrete, and focused on things that matter to people building and running Muse gadgets.

## Scope first

- If a PR is clearly out of scope for this repository (ESP32, Linux, and Zephyr SDKs, `xplat/`, `android/lc3-kotlin`, Android/iOS test apps, `avatar_pixel/`, `web-flasher/`, `protocols/`, `skills/`, `tools/`, and `.github/`), say so at the top and keep the rest short.

## What blocks a merge

- **Realistic bugs** a user or attacker can actually hit. Spell out the path: input or state -> code path -> wrong result.
- **Security bugs**: unauthenticated BLE or LAN input handling, token or pairing leaks, trust-boundary breaks, and memory safety issues.
- **Defect-prone code**: broken ownership, race conditions, unchecked error paths, or brittle logic that will cause real failures.
- Style, naming preferences, and taste are never blockers.

## Evidence and patterns

- **Cite `file:line` at the PR head** for every finding. No evidence, no finding.
- **Flag patterns, not just single instances.** When a bug class shows up once, name the sibling locations (other boards, codecs, transports, or the Linux/Zephyr twins) so every case gets fixed in one pass.

## CI checks

Don't repeat what CI already reports for the PR head; a failing, missing, or skipped check is still a finding. Review changes to workflows, tests, or checkers like any other code.

## Nits

- Leave at most **5 nits** per review, and omit any nit that changes nothing for the user.

## Follow-up reviews

- First check whether each earlier finding is fixed at the new head, then review the delta since the earlier review.
