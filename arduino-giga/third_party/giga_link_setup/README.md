# giga_link_setup: the GIGA's Link setup core (optional Wi-Fi)

A target-only fork of the public SDK's portable Muse Link setup core,
`portable/mg_link_setup` at PR539 `ae7869d53db45a860c6761396badafea0423f388`,
with one extension: optional Wi-Fi (`protocols/README.md`, Gadget setup over
Muse Link: `device_info.wifi` `"optional"`, a nonempty `ssid` runs the Wi-Fi
flow). The portable core, the ESP32 and Zephyr firmware and the phone apps
are unchanged. With `wifi_mode = MGLS_WIFI_NONE` (the default) it behaves as
the portable core.

## Provenance

| Fork file | From (PR539) | Upstream sha256 |
|---|---|---|
| `include/mg_link_setup.h` | `portable/mg_link_setup/include/mg_link_setup.h` | `d1af76eb724d8e479d8534d3b2399dd9df9fadc3e4394fab85b87401691e9257` |
| `include/mgls_config.h` | `portable/mg_link_setup/include/mgls_config.h` | `56eee1b26ea677e967f647608d97cba829a7276338185eab855027dd71e91060` |
| `src/mg_link_setup.c` | `portable/mg_link_setup/src/mg_link_setup.c` | `21829faf06241246e7ed13d0151a69010810f1efe5a74a00168ac0990fb115fd` |

`PORTABLE.diff` is the whole change against those files. Apache-2.0, as the
originals. The JSON / base64 helpers (`mgls_util.c`), the token proof, the
store and the crypto backends are the SDK's, unmodified, compiled against
this header (`src/shared/sdk_link_setup.c`).

## Build

- `src/shared/sdk_link_setup.c` includes this header first, then the fork's
  core and the SDK's helpers: inside that translation unit the header is this
  one whatever the include order.
- Every other translation unit that uses `mgls_*` (GigaPairing) must see this
  header too: put `-I.../arduino-giga/third_party/giga_link_setup/include`
  **before** `-I.../portable/mg_link_setup/include`. The header defines
  `MGLS_GIGA_TARGET_EXTENSION`; the fork's core `#error`s without it, and a
  board file can check it the same way.
- The lent workspace is `sizeof(mgls_workspace_t)` = 9,816 B on 32-bit and
  64-bit hosts (portable: ~4.4 KB): TX 2,640 (a 1 KiB scan result sealed),
  RX 3,624 (unchanged), the join's hold 3,172. Lent only while setup runs.

## API (additions)

`mgls_config_t` (at the end; everything before is unchanged):

| Field | |
|---|---|
| `uint8_t wifi_mode` | `MGLS_WIFI_NONE` (0) or `MGLS_WIFI_OPTIONAL` |
| `const char *build_sha` | `device_info.build_sha` (NULL: `""`) |
| `int (*wifi_validate)(ctx, ssid, ssid_len, password, password_len)` | optional; the board's rules; nonzero: `error_missing_credentials` |
| `int (*wifi_join)(ctx, start, ssid, ssid_len, password, password_len)` | optional; start: queue a join (`MGLS_OK` / < 0); poll: `MGLS_AGAIN` / `MGLS_OK` / < 0 |
| `int (*wifi_scan)(ctx, start, out, cap)` | optional; start: queue a scan; poll: `MGLS_AGAIN`, > 0 bytes of a JSON array in `out` (cap 1024), < 0 |
| `void (*wifi_cancel)(ctx)` | optional; drops a queued scan or join |

`mgls_credentials_t` (at the end): `ssid`, `ssid_len`, `password`,
`password_len`, `wifi_supplied`. Decoded strings (JSON escapes undone), not
NUL-terminated, valid only during `commit()`. Token-only: `wifi_supplied`
false, NULL / 0, `MGLS_CRED_WIFI_SKIPPED` set (keep the stored Wi-Fi). The
core zeroes the struct before filling it and wipes it after `commit()`.

The hooks get decoded strings, never the message: the core's JSON reader
parses a message in place (it unescapes and NUL-terminates inside the
buffer), so no raw JSON survives it.

## Behavior

`device_info.wifi` is `"optional"` in `MGLS_WIFI_OPTIONAL`, else `"none"`.
`version` (device_info) and `firmware_version` (pairing_ready, the
transcript) are both `firmware_version`. The handshake, the transcript, the
keys, the confirm, the identity strings and the token proof are unchanged.

`provision_v2` (a confirmed session, as before):

| Request | `NONE` | `OPTIONAL` |
|---|---|---|
| tokens, `ssid` / `password` absent or empty | token-only, `auth_ok` | the same |
| `password` without `ssid` | `error_wifi_unsupported` | `error_missing_credentials` |
| `ssid` 1..32 B, `password` absent / null / 0..64 B | `error_wifi_unsupported` | the Wi-Fi flow |
| `ssid` empty-or-absent-but-password, longer `ssid` or `password`, a non-string | `error_wifi_unsupported` | `error_missing_credentials` |

The Wi-Fi flow, as the reference firmware runs it (`esp32/main/app.c`
`provision_task`, `ble_server.c`):

1. `wifi_validate()` (if set): nonzero is `error_missing_credentials`;
   nothing changes; the session may try again.
2. With `wifi_join`: `wifi_connecting`; the core holds the pair and the Wi-Fi
   in the lent workspace and polls the join from `mgls_poll()` while TX is
   idle. Joined: `wifi_connected`, then the commit, then `auth_ok`. Failed,
   refused at start, or `MGLS_WIFI_JOIN_MS` (45 s): `wifi_failed`, nothing
   stored, the held set wiped, the session may try again (within its
   provisioning deadline). While a join or its commit runs, any other
   encrypted message gets `error_operation_in_progress`.
3. Without `wifi_join`: the commit right after `wifi_validate()`, then
   `auth_ok`; no `wifi_*` status (the core never reports a join it didn't
   see).

A session end of any kind (disconnect, a new hello, a deadline, an error,
`mgls_abort()`) calls `wifi_cancel()` for a queued scan or join and wipes the
held set. A commit failure is `error_storage`, the old set kept, as before.

`wifi_scan` (a confirmed session): `NONE` or no hook: an empty list, as
before. `OPTIONAL`: the scan is queued; its result (valid UTF-8, a JSON
array, no raw control characters, at most `MGLS_WIFI_SCAN_MAX` = 1024 B) goes
out as `{"type":"wifi_scan_result","networks":<array>}`, sealed to the
session that asked. A failure, a malformed result or `MGLS_WIFI_SCAN_MS`
(20 s; `wifi_cancel()`) answers an empty list. A repeat while one is queued
gets the one answer; a provision with Wi-Fi drops it; a consumed or ended
session never gets it.

### Differences from the reference firmware

- An open network (empty or absent `password`) passes the core; the
  reference requires a nonempty password with an ssid. The board's
  `wifi_validate()` decides (the GIGA: empty for open, else 8..63 ASCII).
- The reference connects to its VM before `auth_ok` on the Wi-Fi path; this
  core commits after the join and leaves the VM to the firmware, as
  token-only provisioning does.

## Tests

`tests/wifi_setup/run_tests.sh`: a strict `-Werror` release build of the
fork in both include orders, and `test_wifi_setup.c` (plain, ASan + UBSan,
`-m32` where a 32-bit toolchain exists). The test is a native phone in C
running the real protocol (P-256 ECDH, HKDF-SHA256, AES-256-GCM, the
transcript hash) against the real core, with synthetic tokens and networks.
