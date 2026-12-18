# Reviewing Pull Requests

Guidance for anyone reviewing a pull request here, human or automated. Keep reviews short, concrete, and focused on things that matter to people building and running Muse gadgets.

## Scope first

- If a PR is clearly out of scope for this repository (ESP32, Linux, and Zephyr SDKs, `xplat/`, web flasher, test apps, protocols, and skills), say so at the top and keep the rest short.

## What blocks a merge

- **Realistic bugs** a user or attacker can actually hit. Spell out the path: input or state -> code path -> wrong result.
- **Security bugs**: unauthenticated BLE or LAN input handling, token or pairing leaks, trust-boundary breaks, and memory safety issues.
- **Defect-prone code**: broken ownership, race conditions, unchecked error paths, or brittle logic that will cause real failures.
- Style, naming preferences, and taste are never blockers.

## Evidence and patterns

- **Cite `file:line` at the PR head** for every finding. No evidence, no finding.
- **Flag patterns, not just single instances.** When a bug class shows up once, name the sibling locations (other boards, codecs, transports, or the Linux/Zephyr twins) so every case gets fixed in one pass.

## Skip what CI already checks

Don't re-run or re-litigate checks covered by `.github/workflows/`:

- ESP32 board-matrix firmware builds, host tests, UI simulator (Linux with sanitizers, macOS), Android/iOS test app host tests, and web flasher assembly (`esp32.yml`).
- Linux client `pytest` suite (Python 3.9 and latest, installer, wake-word) and `shellcheck` on `linux/install.sh` (`linux.yml`).
- Zephyr host C tests (`zephyr.yml`), `xplat` library and codec host/target/fuzz tests with `-Werror` and ASan/UBSan (`xplat-libraries.yml`, `xplat.yml`), and `android/lc3-kotlin` conformance tests (`lc3-kotlin.yml`).
- Web flasher Node tests and vendored package checks (`web-flasher-tests.yml`), `avatar_pixel` `black`/`flake8`/tests (`avatar-pixel.yml`), and credential prefix checks via `tools/check_token_prefixes.py` (`token-prefixes.yml`).

## Nits

- Leave at most **5 nits** per review.
- Skip any nit that changes nothing for the user.

## Follow-up reviews

- First check whether each earlier finding is fixed at the new head.
- Then look only at what changed since the earlier review; don't restart from scratch.
