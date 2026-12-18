# Reviewing Pull Requests

Guidance for anyone reviewing a pull request here, human or automated. Keep reviews short, concrete, and focused on things that matter to people building and running Muse gadgets.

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

## Skip what CI already checks

Don't re-run or re-litigate checks covered by `.github/workflows/` — when that workflow ran and passed at the PR head (`avatar-pixel.yml`, `lc3-kotlin.yml`, and `xplat.yml` are path-filtered). Always review changes to workflows, tests, or checkers themselves:

- ESP32 board-matrix firmware builds, host tests, UI simulator (Linux with sanitizers, macOS), Android/iOS test app host tests, and web flasher assembly (`esp32.yml`).
- Linux client `pytest` suite (Python 3.9 and latest, installer, wake-word) and `shellcheck` on `linux/install.sh` (`linux.yml`).
- Zephyr host C tests (`zephyr.yml`), `xplat` library host tests with `-Werror` and ASan/UBSan (`xplat-libraries.yml`), and `android/lc3-kotlin` conformance tests (`lc3-kotlin.yml`).
- `xplat` audio codecs (`liblc3`/`lc3fx`/`libsbc`): host tests and decoder fuzzing under ASan/UBSan, plus compile-only Arm/RISC-V target builds (`xplat.yml`); video decoders (`tinyh264`, `libvpx_vp8`) get compile-only target builds there, not host or fuzz sanitizer runs.
- Web flasher Node tests and vendored package checks (`web-flasher-tests.yml`), `avatar_pixel` `black`/`flake8`/tests (`avatar-pixel.yml`), and identifier/file-name naming lint via `tools/check_token_prefixes.py` (`token-prefixes.yml` — skips string literals and Markdown; not a secret scanner).

## Nits

- Leave at most **5 nits** per review.
- Skip any nit that changes nothing for the user.

## Follow-up reviews

- First check whether each earlier finding is fixed at the new head.
- Then look only at what changed since the earlier review; don't restart from scratch.
