<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Integrating the portable Muse Link setup core

How to put Muse Link setup v5 and the token proof into a gadget firmware
(Muse Gadget setup contract v2). Everything here is host-tested; the
"Hardware gates" section lists what only a device can prove.

## 1. What to compile

| Always | `src/mg_link_setup.c`, `src/mgls_util.c`, `src/mg_token_proof.c` |
|---|---|
| Crypto, one of | `src/crypto/mgls_crypto_builtin.c` + `src/crypto/mgls_uecc.c` (self-contained), or `src/crypto/mgls_crypto_psa.c` with `-DMGLS_CRYPTO_PSA` (an SDK that links mbedTLS / TF-PSA-Crypto) |
| Optional | `src/mgls_store.c` (the setup set on two raw flash slots) |
| Include paths | `include/`, `src/`, `src/crypto/`, and the repository's `protocols/` (for `mgcommands.h`; vendor it with the core) |
| Flags | C99; `-ffunction-sections -fdata-sections` and `--gc-sections` drop micro-ecc's unused signing code |

Defines (all default off unless noted): `MGLS_ENABLE_LOG` (1),
`MGLS_ENABLE_SIMULATED_PRESS` (bench builds only), `MGLS_AES_CT_SBOX`
(compute the AES S-box instead of a 256 B table, for parts whose table reads
are cache-timed), `MGLS_ENABLE_WIFI` (a gadget that joins Wi-Fi itself,
experimental, section 10) and with it `MGLS_CUSTOM_SERVER_HOSTS`
(development builds only: it needs `MGLS_RELEASE=0`), `MGLS_TEST_HOOKS`
(host tests only), and the limits in `include/mgls_config.h` (or a
`-DMGLS_USER_CONFIG_FILE='"cfg.h"'`). Give every source that includes
`mg_link_setup.h` the same `MGLS_ENABLE_WIFI` and limits (a
`MGLS_USER_CONFIG_FILE` does): they size `mgls_t`, `mgls_config_t` and the
workspace. A board built without `MGLS_ENABLE_WIFI` doesn't link against a
core built with it (`mgls_init()` is `mgls_init_wifi` there).

Every exported symbol starts with `mgls_`, `mgtp_`, `mglss_`, `mglsc_` or
`mgj_`, micro-ecc's included (`mgls_uECC_*`), so the core links beside a
vendor's own micro-ecc (some vendor SDKs' crypto libraries export the
plain `uECC_*` names). `tests/run.sh` fails on an unprefixed symbol. The core uses
`memcpy`, `memmove`, `memset`, `memcmp`, `strlen` and `strcmp`, no atomics,
no CSR or other privileged instructions, no floating point.

## 2. The calling contract

- **One context.** Every `mgls_*` and `mgtp_*` call runs to completion on
  the caller and none may run concurrently with another: call them all from
  the main loop (bare metal) or one task (RTOS). If the BLE stack delivers
  GATT writes in an interrupt or another thread, copy each write into a
  small queue there and call `mgls_rx()` from the loop, or take one mutex
  around every call. A key interrupt calls no `mgls_*` function
  either: it reads the board's own copy of the showing (section 5).
- **`mgls_rx()` is cheap**: it copies the write into the workspace. The
  message is handled in **`mgls_poll()`**, which is also where P-256 runs:
  a hello costs ~27 M rv32 instructions (~0.23-0.34 s at 120 MHz), the
  other steps 0.1-2.3 M. Feed the watchdog accordingly; the BLE controller
  keeps the link through it.
- Call `mgls_poll(now_ms)` at least every ~50 ms while `mgls_idle()` is
  false, and soon after `mgls_rx()`, `mgls_press()` and a TX-complete event
  (to resume notifications that found no buffer). When `mgls_idle()` is
  true nothing is pending and the loop may sleep until the next BLE event.
  `now_ms` is any monotonic millisecond clock (wraps are fine).
- **Callbacks must not call back into the core**, with these exceptions:
  `disconnect()` may deliver `mgls_disconnected()` synchronously, and with
  the Wi-Fi option (section 10) `wifi_join()` may report through
  `mgls_wifi_progress()` / `mgls_wifi_failed()` and `wifi_scan()` may
  answer through `mgls_wifi_scan_result()` from inside the call.
- `mgls_init()` once at boot. It returns `MGLS_E_CONFIG` when a required
  hook is missing: `set_up()` always, and `may_prompt()` in a release build
  (`MGLS_RELEASE`, the default). The core then fails closed: every hello
  gets `error_pairing_unavailable` and nothing shows, so stop the board's
  self-test on it. A test, bench or automation build (`MGLS_RELEASE=0`, the
  default with `MGLS_ENABLE_SIMULATED_PRESS`) may leave `may_prompt()` NULL
  or name `MGLS_HOOK_TEST_DEFAULT(set_up)` / `MGLS_HOOK_TEST_DEFAULT(may_prompt)`
  to stay hands-free; a release build can't (the names don't exist there).
  Where the config is a compile-time constant, `MGLS_STATIC_HOOKS(set_up_fn,
  may_prompt_fn)` beside it fails the build on NULL.
- `mgls_connected()` / `mgls_disconnected()` for
  every connection (the setup service is always registered, so any
  connection may use it); `mgls_mtu_changed()` after the MTU exchange.

## 3. Platform hooks (`mgls_config_t`, const, in flash)

| Hook | Contract |
|---|---|
| `bd_addr` | the identity address, most significant byte first. `node_id` (`gadget-` + the last 3 bytes, lowercase hex), `mac` (`aa:bb:..`) and `device_id` (`hatch-link:<mac>`) derive from it unless given as strings (each at most `MGLS_ID_MAX` = 32 bytes). The node id is also the proof key's HKDF info and the id the tokens were issued for, so a stored set is used only under its own id: the core names the id in the flags of every set it commits: `MGLS_CRED_GADGET_NODE` for the derived id, `MGLS_CRED_OWN_NODE` for the board's `node_id`. While the gadget holds a set, name it with `mgls_stored_node_id(cfg, flags, out)` (the device session's `node_id()` included): `mglss_flags()` with the store of section 7, or the flags byte your own store keeps with the set. The set's flag wins over what a later build configures. A set with neither, from a version before them (which derived `homelink-` or, later, `gadget-`, or took the board's id, with nothing to tell them apart), names no id: `mgls_stored_node_id()` returns -1, and the board erases the set at boot (`mglss_erase()`, or your own store's) so the gadget is set up again, never used under a guessed id. Only a set that loaded (`mglss_load()` 0): a store that couldn't be read (-2) names no id either, and keeps its set for the next load to read again. A new setup offers and commits the id `node_id` names, else `gadget-`. |
| `firmware_version` | `device_info.version` and the transcript's `firmware_version` |
| `mgcommands` | 1: `device_info.mgcommands: 1` (the gadget serves `MG_SERVICE_UUID`). `wifi` is `"none"`, unless the Wi-Fi option says otherwise (section 10) |
| `borrow(ctx, need)` / `release(ctx, ws)` | lend `need` (= `sizeof(mgls_workspace_t)`) bytes, 4-byte aligned, or NULL (the write is dropped; the phone times out). Called at the first setup write; the region comes back through `release()` already wiped (keys, tokens) once the session ends or the client disconnects (section 6) |
| `notify(ctx, data, len)` | one notification on TX, at most MTU - 3 bytes, except a bare plaintext error status (`error_encryption_required` and the three `error_pairing_*`, up to 27 bytes), which goes whole in one notification as on the ESP32 firmware; below MTU 30 the stack may cut or refuse it, and the status characteristic's read (`mgls_read_status()`) still has it whole. Copy the bytes before returning. `MGLS_OK` queued, `MGLS_AGAIN` no buffer now (the same chunk is retried at the next poll, for 120 s at most, or 240 s for a Wi-Fi step's report already in at its deadline, below; one still held back when its session times out goes with it, unsent, though a buffer frees before the poll that sees the deadline, and the link drops; after a dismiss it goes out first, then the sealed `pairing_confirm_timeout`; after a dismiss, or once a timeout's `pairing_confirm_timeout` is queued, the stack gets `MGLS_TIMEOUT_FLUSH_MS` (1 s) for what the ended session still sends, then the link drops with the rest unsent), < 0 failed (the message is dropped; a failed record ends its session, below) |
| `disconnect(ctx)` | end the connection (the reference's delayed disconnects after errors and timeouts) |
| `random(ctx, out, len)` | a CSPRNG (hardware TRNG, or a DRBG seeded from one). Device nonces, the token proof's nonces and, on the builtin backend, P-256 key generation and Z randomization. 0 on success |
| `commit(ctx, cred)` | atomically replace the stored set: `access_token`, `refresh_token`, K (32 B), flags `MGLS_CRED_SETUP_COMPLETE | MGLS_CRED_WIFI_SKIPPED`, with `MGLS_CRED_GADGET_NODE` (a derived node id) or `MGLS_CRED_OWN_NODE` (the board's `node_id`): keep them with the set, they name its id. With the Wi-Fi option, also what section 10 lists. Return 0 only once durable; on failure leave the previous set exactly as it was. `mglss_commit()` does this (section 7). With `xplat/mg_device_session`, reset every live device session (`mgds_reset(t, true)`) first: a sealed clear one has taken runs then, on the old set |
| `erase(ctx)` | erase the set (encrypted `unpair` on a confirmed session); NULL answers `error_storage` |
| `sdk_token(ctx, &len)` | the SDK token (`mgst_...`, at most `MGLS_SDK_TOKEN_MAX` = 96 chars) or NULL. Keep it out of the repository: a build-config fragment kept outside it, or written once by a provisioning tool |
| `event(ctx, ev)` | `MGLS_EV_*`, section 5 |
| `log(ctx, fmt, a, b)` | a printf format with two longs. Never carries a token or key (lengths only) |

A record (anything sent under the session's keys) that can't go out
(`notify()` < 0; `MGLS_AGAIN` only delays it) has spent its counter, so the
phone could open nothing after it: its session ends at once, nothing further
runs on it (no retry, no commit behind it), and the link drops at the next
`mgls_poll()`, whatever was due to follow the record; until then another
connection's write gets `error_operation_in_progress`, and `mgls_abort()`
doesn't cancel the drop. A record lost before
a commit succeeded keeps the previous set and raises
`MGLS_EV_SESSION_ENDED`; what was already done stays: after a lost
`auth_ok` (or an answer after it) the new set is committed and no
`MGLS_EV_SESSION_ENDED` comes (`MGLS_EV_PROVISIONED` did), and after a lost
`unpaired` the set stays erased.

A message still waiting for a buffer (`MGLS_AGAIN`) 120 s
(`MGLS_PROVISIONING_MS`) after it was queued, with no phase deadline left
to end it (`auth_ok` after the commit, or one queued while the prompt is
up), is given up as one that can't go out: a record ends its session, the
prompt with it, and the link drops; any other message (`device_info`,
`pairing_ready`, a plaintext status) is only dropped, and the link stays. A
commit that succeeded stays. A timeout's or a dismiss's status gets
`MGLS_TIMEOUT_FLUSH_MS` (1 s) instead, then the link drops with it unsent.

The token proof has its own `mgtp_platform_t`: `get_k()` (K from storage:
0, `MGTP_NO_TOKEN`, or < 0), `random()`, `send()` (one Control frame,
command byte first) and `clear()` (erase the set and go back to setup
advertising; called after the result 1 went out). `get_k()` runs twice per
proof: at the challenge and at the confirm (the confirm's MAC is computed
from the pending nonces when it arrives). `mgtp_take_nonces()` hands the
matching proof's nonces to the device session's seal
(`xplat/mg_device_session`) once, and wipes them: one proof keys one
sealed session, never two (a second would reuse the keystream).

## 4. GATT and advertising

Register the setup service for good, beside the musegadgets service, on the
same identity address (the apps key a gadget by the peripheral they set it
up with, and re-provisioning uses the Link service on a set-up gadget,
contract 7):

| | UUID | Properties | Security |
|---|---|---|---|
| Service | `7FDD3D1C-38EA-46CF-8B46-314ECF5F240C` | primary | |
| RX | `4D593029-28A2-4A6E-A1F0-3C2D5E8F9B01` | Write, Write Without Response | open (the records are encrypted end to end) |
| TX | `D75DC4CA-7B2B-4E9C-8F0A-1D2E3F4A5B6C` | Read, Notify + CCCD | open |

`MGLS_*_UUID_LE` give the little-endian byte lists. RX writes go to
`mgls_rx()` whole (up to MTU - 3 bytes: Android writes `negotiatedMtu - 3`);
a TX read returns `mgls_read_status()` (the last plaintext status or
`encrypted_status`, at most 31 bytes). Ask for the largest MTU the stack
allows: a provision_v2 is ~3.5 KB on the wire.

Advertising (contract 2):

- `mgls_adv_build(buf, 31, set_up)` returns the whole Link setup
  advertisement (26 bytes): Flags `06`, the complete 128-bit service UUID,
  manufacturer data `FF FF <flags>` with `mgls_adv_flags()`: `0x02` (a
  Muse Gadget over Bluetooth, not set up) or `0x03` (set up).
- Not set up: advertise it, alone or taking turns (~1.5 s each, from the
  same advertiser and address) with the gadget's musegadgets advertisement.
- Set up (`MGLS_EV_PROVISIONED`, or the store holds a set at boot):
  the musegadgets advertisement; the Link one may stay in the rotation with
  `0x03`. Back to `0x02` after a reset or the proof's `clear`.
- Scan response: the name `MuseGadget-<Model>-XXXXXX` (`mgls_format_name()`,
  the last three address bytes in uppercase hex, e.g.
  `MuseGadget-XN54-1A2B3C`, 22 chars; the `MG-` prefix is
  deferred, `MGLS_NAME_PREFIX` holds it). As a Complete Local Name element it
  takes 24 of the scan response's 31 bytes, leaving 7 (room for a 16-bit
  UUID list such as Battery, 4 bytes); the longest model that fits a legacy
  scan response is 11 chars (a 29-char name). The node id stays
  `gadget-` + the same three bytes in lowercase.

## 5. The press and the UI (R3)

- Wire every key to `mgls_press_key(s, key, up_seq)`: the talk key as
  `MGLS_KEY_TALK` (`mgls_press(s, up_seq)` is that), any other key (a
  dedicated confirm key) as `MGLS_KEY_OTHER`; on a buttonless gadget a
  deliberate, documented input such as a tap on a dedicated screen, never
  "confirm on connect". One press confirms: no hold, no minimum or maximum
  press time, but it must begin after the prompt went up:
  - `up_seq` comes from the board's own copy of the showing, `shown`:
    `mgls_prompt_seq(s)` while the prompt is visible (its frame on the
    panel, after a slow e-paper or LED-matrix refresh has finished; its LED
    cue lit), else 0: while it is still drawing, covered by another card or
    video, hidden, or the screen is off, and with no prompt up
    (`mgls_prompt_seq()` is 0 then, while a takeover's hello runs, and from
    `mgls_dismiss()` on). Set
    it after each `mgls_poll()`, in the
    same loop pass, and in the same step as every change of what the
    screen shows, not only after a poll (a loop may sleep between polls
    while `mgls_idle()`): 0 before or as a cover shows or the screen turns
    off, and the new value once the prompt's frame has landed (from the
    flush or refresh-done event; wake the loop for that step). A refresh
    that fails, or another frame that replaces it before it lands (a status
    change, a cover that comes and goes), keeps `shown` at 0: draw the
    prompt again and take the value, with its baseline, on the next frame
    that shows it, so the prompt never stays up with no press able to
    confirm it. A panel or light that can't show the prompt at all never
    takes the value: no press confirms on that unit (fail closed). While
    `shown` is 0 nothing is kept: every key's `up_seq`, every edge an
    interrupt captured and every press value waiting in a queue go to 0.
    `mgls_prompt_seq()` changes each time a prompt goes up, a takeover's
    too; it skips 0 and comes back to a value only after 2^32 showings
    (each a hello and its client_finished), which no gadget reaches.
  - **The baseline.** Each time `shown` takes a new nonzero value (a new
    showing, or the prompt visible again after a cover), read every key
    and the touch screen in that same step, before the loop sleeps or
    takes any key event. A key gets `up_seq = shown` there only if the
    read taken in that step finds it up AND, where the board debounces it,
    its debounced state is up too (never the state its debouncer last
    reported alone: a slow or event-driven loop's debouncer may not have
    sampled since before it slept), and the touch screen gets it if that
    read finds no touch; so ONE press after the prompt shows
    confirms, however long before the key's next scan (an
    interrupt-driven key, a loop that may sleep until the next BLE event).
    A key read down keeps what it had (0, or an older showing's, which
    never matches), debounced yet or not (a key held through a gap in the
    scans too): it needs a release first. A key read up whose debounced
    state is still down (released during a gap in the scans) keeps what it
    had as well, until its debouncer resolves: keep sampling it at the
    debounce cadence (don't sleep while the two disagree), and the sample
    that resolves it up takes `up_seq = shown`, so the next press
    confirms. A press is its debounced edge and counts from the last
    sample that read the key up: one that began before the baseline
    counts only if its contact bounce opened it again at or after the
    baseline's read (the accepted tolerance: within one debounce interval
    plus contact bounce of the baseline).
  - After the baseline, per source: a scanned key takes `up_seq = shown`
    at every sample that reads it up with its debounced state up, a
    polled touch at every read that finds no touch, and a press passes
    the value from the sample before its down was first seen (or before its
    debounce began). An edge-interrupt key takes `up_seq = shown` at the
    first down edge of a press (the interrupt reads the board's `shown`,
    never the core: the one-context rule holds; on a part without atomic
    32-bit stores, mask the interrupt around the write) and keeps it
    through the press's bounce: a later down edge before the key's
    debounced release never stamps it again, so a press that began before
    the prompt showed keeps its earlier value (0 once a cover clears it). A latched PMU edge or a keyboard FIFO
    is read at the baseline too, which consumes what was pending then
    (it confirms nothing); later, a press first seen at a read passes
    `shown` as it was at the read before. An empty read is not up
    evidence on its own: it counts only because the baseline consumed what
    came before. A click reported only on its release can't show when its
    press began: read the key's level if the hardware has one (then it is
    a scanned key); otherwise its press began after the key's previous
    event ended, and that event latched after the read before the one that
    found it. So each click passes the value kept, and every read that
    finds an event of the key (a click, or any other event it latches)
    keeps `shown` as it was at the read before that one, never as it is at
    the read that found it (a press may already be under way then); a
    failed read changes neither. The first click after a showing confirms
    nothing and the next one does (say so in the board's docs).
  - Never take the value when the press is reported. A press that went
    down before the prompt showed, however late a stalled input reports
    it, while the prompt was drawing or covered, or before a takeover's
    prompt, confirms nothing; the next press does.
  - `MGLS_PRESS_CONFIRMING`: the prompt is up; the next `mgls_poll()` sends
    `pairing_confirmed`.
  - `MGLS_PRESS_DISMISSED`: the talk key on a re-setup prompt, which it
    only dismisses (below), its key seen up since the prompt went up.
  - `MGLS_PRESS_IGNORED`: a pairing waits but its prompt isn't up yet, a
    hello that took it over still runs, or the key wasn't seen up since it
    went up: it neither confirms nor dismisses. Not remembered: press again.
  - Whatever is not `MGLS_PRESS_NONE` makes the press the setup's: no
    push-to-talk, menu or wake action. `MGLS_PRESS_NONE`: it is the
    firmware's.
- **Touch:** a tap on the on-screen Confirm disc (its hit area the disc, its
  ring and a margin of 10 % of the screen's size around them) calls
  `mgls_confirm_gesture(s, up_seq)` (`up_seq` from the baseline or the last
  sample with no touch before its touch-down); a tap elsewhere does nothing.
- **Re-setup of a set-up gadget:** set `set_up(ctx)` in the config (true
  while the gadget holds a set; `mglss_set_up()` with the store of section
  7). It is also true while a slot couldn't be read: a slot it couldn't
  read may hold a set, and unreadable is not empty, so the gadget is
  treated as set up until a load reads both slots. `mglss_set_up()` keeps
  that state itself (after `mglss_load()`, or the reload inside
  `mglss_commit()` or `mglss_erase()`, got -2); a board with its own store
  returns true then too. It is required:
  without it the core can't tell a set-up gadget from a new one, so
  `mgls_init()` returns `MGLS_E_CONFIG` and every hello is refused
  (`error_pairing_unavailable`). A
  re-setup is never confirmed by the talk key: the Confirm disc or another
  key confirms it, and a talk-key press while its prompt shows only
  dismisses it (`MGLS_PRESS_DISMISSED`: no talk turn), so whoever raised the
  prompt never gets the owner's next talk press. Like a confirm, a dismiss
  needs a press whose key was seen up since the prompt went up: one held or
  pressed before it is swallowed (`MGLS_PRESS_IGNORED`). A re-setup's `provision_v2`
  `ota_url` is ignored (logged): the setup goes on without it.
- **A board whose only key is its talk key** sets `setup_mode(ctx)`: true
  in setup mode (booted with that key held, into its normal firmware, never
  SAFE) until the confirmed re-setup (`MGLS_EV_CONFIRMED`) or 5 min after
  that boot, and always on test and bench builds. Outside it a re-setup
  hello gets `error_pairing_unavailable` in plaintext and nothing shows. In
  setup mode it reports its key as `MGLS_KEY_OTHER`.
- **Dismiss:** the back gesture (a swipe, or a separate back key) calls
  `mgls_dismiss()`, for a first setup's prompt or a re-setup's: the sealed
  `pairing_confirm_timeout` and a drop from the next `mgls_poll()`, the
  stored set kept; the phone can start again. From the call on
  `mgls_prompt_seq()` is 0 and no press or tap confirms: set `shown` to 0
  in the same step. No tap dismisses.
- **The re-setup prompt's rate:** a hello on the prompt's own connection
  while it is up takes the prompt over (it stays on screen, now that
  hello's; one press after its `confirm_required` went out confirms it, and
  a press begun before then confirms nothing); with `mgls_conn_*()` and
  `notify_to` a write from another connection while a setup runs gets
  `error_operation_in_progress` and changes nothing. A release build sets
  `may_prompt(ctx, since_ms)`, asked for a new prompt only, with how long
  ago this connection's last re-setup prompt was dismissed
  (`MGLS_NO_PROMPT`: none); return `since_ms >= MGLS_RESETUP_PROMPT_MS`
  (10 s). False: the hello gets `error_operation_in_progress` in plaintext
  (even after `pairing_ready` on this connection) and nothing shows. A
  release build requires it (`mgls_init()`: `MGLS_E_CONFIG` without it).
  Test, bench and automation builds (`MGLS_RELEASE=0`) may leave it NULL or
  name `MGLS_HOOK_TEST_DEFAULT(may_prompt)`: every hello goes on.
- The prompt: show "Pair with Muse" with "Tap to pair" (or "Press <key> to
  pair") on `MGLS_EV_CONFIRM_ARMED` (`mgls_confirm_armed()` is true until it
  ends) and remove it on `MGLS_EV_CONFIRMED`, `MGLS_EV_CONFIRM_TIMEOUT` or
  `MGLS_EV_SESSION_ENDED`. It is up from the first `mgls_poll()` after
  `confirm_required` has gone out to the stack, and stays until the press,
  a dismiss or the phone giving up (a disconnect, a new hello): the core
  keeps no timer on it, and only a notification the stack holds back 120 s
  ends it (section 3).
- `MGLS_EV_NO_SDK_TOKEN`: show or log that the gadget holds no SDK token
  (it still pairs far enough for the app to say so).
- Bench builds only, with `MGLS_ENABLE_SIMULATED_PRESS`: a console line
  `>pair.confirm` calls `mgls_simulated_press()` (it confirms what is
  armed, a re-setup included) and answers `@pair.confirm confirmed` (`MGLS_PRESS_CONFIRMING`),
  `@pair.confirm consumed` (`MGLS_PRESS_IGNORED`: a takeover's hello still runs, or the prompt isn't
  up yet, so the tool presses again) or `@pair.confirm none` (`MGLS_PRESS_NONE`);
  print `@pair.pending` on `MGLS_EV_CONFIRM_ARMED`. `esp32/tools/mg_confirm.py`
  and `mg_ble_client.py setup --confirm-serial` then drive setup unattended.
  Never define it in a shipping profile.
- `MGLS_EV_PROVISIONED`: call `mgtp_reset()` on every live mgcommands
  connection (contract 7) and switch the advertising flags to set up.
- `MGLS_EV_UNPAIRED`: the set is gone. Call `mgtp_reset()` and
  `mgds_reset(t, true)` on every live mgcommands connection, so no matched
  proof or sealed session outlives it, and switch the advertising flags back
  to not set up, as after the proof's `clear`.

## 6. RAM

| | rv32 / Cortex-M |
|---|---|
| permanent: `mgls_t` + `mgtp_t` (+ `mglss_t`) + 12 B static | 44 + 40 (+ 16) + 12 B (`mgls_t` 48 B with `MGLS_ENABLE_WIFI`) |
| lent workspace, default limits | 4,568 B (6,112 B with `MGLS_ENABLE_WIFI`: TX 1,764 B for a 640 B scan list, `MGLS_WIFI_SCAN_MAX`, and RX 3,964 B for its 2,816 B `MGLS_PROVISION_MAX`) |
| stack: `mgls_poll()` (hello, P-256) / `mgtp_rx()` / `mgls_rx()` | 960-992 / 712-800 / 40-80 B worst case, plus the deepest callback (QEMU measured 1,040 B for the hello with its callbacks) |

The workspace is borrowed at the first write to the setup service and given
back, wiped, when the session can't continue: right after a plaintext
exchange (`get_device_info`), after a timeout or error, or at disconnect. A
pairing holds it while it runs: 60 s at most for `client_finished`, then
for as long as the prompt is up, then 120 s at most for `provision_v2`
(with the Wi-Fi step, its tries: up to 10 min after the first
`provision_v2`, `MGLS_WIFI_TRIES_MS`, plus 120 s for a report's message the
stack holds back); a message the stack never takes holds it 120 s more at
most (section 3). After `auth_ok` the consumed session keeps it, to refuse a second `provision_v2`
with an encrypted `error_pairing_confirm_required` as the reference does,
until the disconnect, a new hello, or `mgls_abort()`. An mgcommands-only
connection (media, calls) never borrows it. `mgls_abort()` ends a session at
once and returns the workspace: call it before media takes the region (after
`MGLS_EV_PROVISIONED`, wait for `mgls_idle()` so `auth_ok` has gone out or
been given up) and
at a factory reset. It cancels neither a lost record's drop nor
`auth_failed`'s, whatever the connections do: the link still drops, and
`mgls_idle()` stays false until it has. A drop already set for the
connection (after a record that didn't open, or an `unpaired` that went
out) comes while that connection stays the one followed; another
connection's write that takes the core cancels it. A drop that was to
follow a notification still queued goes with the notification, and one
that belongs to the session it ends (after `error_storage`, or a timeout's
or a dismiss's status) ends with that session.

Shrinking it: `MGLS_PROVISION_MAX` sizes the RX buffer (RX ≈ 4/3 of it +
209 B); 2,400 B still fits the measured 403 B / 1,396 B tokens with every
optional field the iOS app may add (workspace ≈ 4.35 KB), and 2,656 B with
the Wi-Fi option's network. `MGLS_JSON_MAX_FIELDS` (24 × 8 B) and
`MGLS_ID_MAX` / `MGLS_SDK_TOKEN_MAX` (TX) are the other terms. Larger
messages are refused cleanly (`error_storage` on a confirmed session),
never overflowed.

**A bare-metal gadget with a media workspace** (e.g. 6 KiB, guarded): lend it
while no media runs; a media start while it is lent calls `mgls_abort()`
first (during a pairing that ends the pairing: refuse the media start
instead while `mgls_session_active()`, and until `mgls_idle()`, so a drop
that is due, after `auth_failed` or a record that couldn't go out, has run).
The ~1 KB of stack the hello needs
can come from the same region: run `mgls_poll()` on a stack carved from the
lent block (4,568 B workspace + ~1.1 KB stack = 5.7 KB < 6 KiB) if the main
stack lacks the headroom (a main loop can be down to a few hundred bytes
free). With `MGLS_ENABLE_WIFI` that is 6,112 B + ~1.1 KB = 7.2 KB, more
than such a block.

**An RTOS gadget with no room for another task:** run every call in the
existing BLE / app task; give that task ~1.2 KB of stack headroom for
`mgls_poll()` plus the callbacks.

## 7. Persistence (R4, R6)

What the contract needs, in one commit inside the provisioning session:
both tokens, K, the setup-complete marker and `setup_wifi=skipped`; `auth_ok`
only after it; on failure `error_storage` and the old set (if any) intact;
after success the old token and K gone (never two sets); a reboot keeps it
and the proof matches after it.

`mgls_store.h` gives exactly that on raw flash:

- Two slots, each one 4 KiB sector (a record is at most 3,120 B, padded to
  3,136 B, + a 32 B commit unit: 3,168 B with the default limits; `MGLSS_RECORD_MAX` = 4,095 enforced
  at build time, so a slot also fits a key-value store entry of up to
  4,095 B).
- `mglss_flash_t`: `erase(addr, len)`, `write(addr, data, len)` (always
  32-byte units aligned to the slot, padded with 0xFF; nothing is
  programmed twice) and `read(addr, data, len)`.
- Boot: `mglss_load()` keeps the newest valid slot (commit unit "MGS2" and a
  CRC-32 over the record) and erases anything else: a torn commit, or the
  old slot a power loss kept from being erased. A read that fails erases
  nothing: it returns -2 with the state "unreadable" (`mglss_set_up()` true,
  no K or token readable: `mglss_get_k()` returns an error, never "no
  token"), and the next boot or commit reads again.
- `commit()`: `mglss_commit()` erases the other slot, writes the record,
  writes the commit unit last, reads it all back, then erases the old slot.
  With no set loaded it loads again first: a slot still unreadable fails the
  commit with nothing written (-2: it could hold a set that would win at the
  next boot). An old slot whose erase fails while its set still stands
  fails the commit too: the new set is taken back, the old one kept.
  Host-tested cut at every one of its 67 flash operations, torn or with the
  power gone: the gadget always boots with exactly one set, the old one
  unless the commit had finished.
- `erase()`, hold-to-reset and the proof's `clear`: `mglss_erase()` (the
  valid slot first). The proof's `get_k()`: `mglss_get_k()`.
- The record keeps the set's flags (version 2): `mglss_flags()` gives them
  to `mgls_stored_node_id()`. A version 1 record, from before the flags
  named the id, loads with neither id flag (erase it and set up again);
  firmware that reads only version 1 takes a version 2 record for none,
  and the gadget is set up again, never used under the wrong id.
  `mglss_read_token()` copies a token out for the firmware's own use.

On a key-value store instead (a vendor SDK's record store or journal): write
the whole record as one entry of at most 4,095 B, read it back with a buffer
of the full size and check the returned length (some stores' reads truncate
silently), and keep two entries plus a selector written last, or the
store's own atomic replace, so a failure leaves the old set. Never log any
of a token's characters or K: whether there is one, its length and a SHA-256
prefix at most (`protocols/README.md`).

## 8. mgcommands: the token proof

- On `mg_command_token_proof` (34) call `mgtp_rx(&proof, &frame[1], len - 1)`;
  frames go out through `send()` on Control: response `[34, 1, nonce 16,
  mac 32]`, result `[34, 3, 0|1]`, errors `[25, 34, 1, code LE16]`.
- List 34 in `supported_features`.
- `mgtp_reset()` at every connect and disconnect and at `MGLS_EV_PROVISIONED`
  and `MGLS_EV_UNPAIRED`.
- With `mg_device_session`: `mgds_reset()` at every token proof challenge
  (before `mgtp_rx()` handles it), so a session never outlives the proof that
  keyed it, and in the proof's `clear()` before it erases the set, so a
  sealed clear the session took and hasn't run yet erases the set it was
  sealed for.
- On a gadget that holds a token, gate the commands `mgcommands.h`'s Token
  proof section lists on `mgtp_matched()` for this connection: mic and camera
  output (held), `start_mic` unless a challenge is outstanding, offline clip
  reads and queue erase, power off, audio and video streams to it
  (`start_streaming`), `clear` and the session hello; on a release build
  (automation builds are exempt) also `ui_input` `hid_key`, a legacy skill
  invoke and `haptic_play`. Bluetooth
  updates over SMP need no proof: mgcommands.h's Token proof section admits
  them with a confirm press on the gadget (rc 10 while it asks, rc 11 after a
  timeout or cancel).
  Before a match answer `[25, cmd, 1, proof_required]` (code LE16). The core
  gates `clear` itself, and `mg_device_session` the hello (its port's
  `proven()`, which reads `mgtp_matched()`);
  the rest is the integration's. A match says the gadget holds the token this
  phone set up, not that the link is secure.
- `clear` after a match answers result 1, then `clear()` erases the set
  (`mglss_erase()`) and the gadget advertises setup again (flags `0x02`).

## 9. Checklist (contract v2)

| | Requirement | The core | The integration |
|---|---|---|---|
| R1 | advertising and classification | `mgls_adv_build()` / `mgls_adv_flags()` (bit 1 gadget, bit 0 set up); `device_info` `wifi:"none"` (or the Wi-Fi option's mode), `mgcommands:1` | advertise Link setup (0x02) until set up, rotate with the gadget advertisement from one address; 0x03 if kept after setup |
| R2 | the app's Allow community devices | nothing on the device (community `pairing_auth:"none"`) | none |
| R3 | button press | `confirm_press` only; the prompt up from the first poll after `confirm_required` went out, with no timer (only section 3's deadline on a notification held back ends it); one press or tap that began after the prompt showed (its key's last up evidence, the baseline included, at the current `mgls_prompt_seq()`) confirms a first setup, any key; a re-setup never by the talk key, which dismisses it (no hold, no press time); a tap elsewhere does nothing; `MGLS_PRESS_IGNORED` before; `mgls_dismiss()` ends it; simulated press only with the default-off define | every key to `mgls_press_key()` (the talk key `MGLS_KEY_TALK`, another `MGLS_KEY_OTHER`) with the board's `shown` from its last up evidence (the baseline when the prompt shows, `shown` 0 while it is drawing or covered); `set_up()`; a tap on the Confirm disc to `mgls_confirm_gesture()`; the back gesture to `mgls_dismiss()`; the prompt on the events; never push-to-talk while pending; the bench console |
| R4 | SDK token, device token | `sdk_token` in `pairing_confirmed` from the getter (absent: no field + `MGLS_EV_NO_SDK_TOKEN`); one `commit()` of tokens + K + markers before `auth_ok`; `error_storage` on failure; tokens never logged | the SDK token source; `commit()` / `erase()` (`mgls_store.h`); the token proof handler; show "no SDK token" |
| R5 | names | `mgls_format_name()`: `MuseGadget-<Model>-XXXXXX` (`MG-` deferred) | the scan response (the name fits in 31 bytes with 7 to spare for a 22-char name) |
| R6 | re-provisioning | hello accepted while set up (a hello on the prompt's connection takes it over; another connection's gets `error_operation_in_progress` while a setup runs; on a release build a new prompt within 10 s after a dismiss on the same connection gets it too; a one-key board outside setup mode answers `error_pairing_unavailable`); confirmed by the Confirm disc or a key that isn't the talk key; `ota_url` ignored; atomic replace (old K refused, old token gone); abandoned or failed: the old set stays; one provision per session (a second gets `error_pairing_confirm_required`; a retry after a failure is taken) | keep the service registered after setup; `set_up()`; `may_prompt()` on a release build; `mgtp_reset()` on `MGLS_EV_PROVISIONED`; `setup_mode()` on a one-key board; hold-to-reset and `clear` still erase |

## 10. The Wi-Fi step (`MGLS_ENABLE_WIFI`)

For a gadget that also joins Wi-Fi itself: the network comes in the same
`provision_v2`, as on the ESP32 Wi-Fi boards (`esp32/main/ble_server.c`,
`app.c`; the flow is `protocols/README.md`, Gadget setup over Muse Link).
Off by default; off, none of it is compiled and no struct carries its
fields. A board that turns it on sends `device_info.wifi: "optional"` and
lists the kinds it joins in `wifi_auth`, as the ESP32 Wi-Fi boards do
(`protocols/README.md`). Host-tested (`tests/run.sh`); section 11 lists what
a device has to show.

| Config | Contract |
|---|---|
| `wifi` | `MGLS_WIFI_NONE` (0, as without the option) or `MGLS_WIFI_OPTIONAL` (`device_info.wifi: "optional"`); any other value is `none` |
| `wifi_auth` | the kinds the board joins, `MGLS_WIFI_AUTH_BIT()` of `MGLS_WIFI_AUTH_OPEN`, `_OWE`, `_PSK`, `_SAE`, listed in `device_info.wifi_auth`; any other bit is ignored; 0 (or no known kind) lists none, and `provision_v2`'s `auth` is ignored |
| `wifi_ota` | 1 for a board that installs a firmware image over the network it just joined (`ota_url`, below); 0, the default: `ota_url` and `ota_force` never reach the board |
| `wifi_join(ctx, token, req)` | start joining `req->ssid` with `req->password` (`""`: an open network) and `req->auth` (`MGLS_WIFI_AUTH_UNKNOWN` when none is named). `req` also has both tokens (for a check with Muse; `k` is NULL), the endpoints and the rest of the table below; valid only during the call. `req->flags` holds `MGLS_CRED_SETUP_COMPLETE` and the id flag the set will name (section 3, `bd_addr`): a check with Muse before `READY` names the gadget with `mgls_stored_node_id(cfg, req->flags, out)`: the id the new tokens are for (`gadget-` derived from `bd_addr`, or the board's own `node_id`), which the set the gadget holds now may not name. `token` is this join's own (32 bits, never reused). 0 started, else `wifi_failed` at once |
| `wifi_scan(ctx, token)` | start a scan for an encrypted `wifi_scan` on a confirmed session, answered once with `mgls_wifi_scan_result()` and this scan's own `token` (below); NULL, or nonzero with no answer from inside the call: an empty list |

`provision_v2` (after the token checks): ssid and password both absent or
empty is token-only; on `optional` an ssid of 1 to 32 bytes with a password
string of at most 64 bytes runs the step, and anything else is
`error_missing_credentials`; on `none` a network is
`error_wifi_unsupported`. Then, on `optional`, token-only too, the
endpoints the device will send its credentials to:
`api_url` and `api_url_v2` exactly `https://api.muse.ai` or
`https://hatch-api.meta.ai`, `noise_host` exactly `hatch.metaaivm.com`
(absent or empty is the default and passes), else `error_invalid_host`.
That is the list of `esp32/components/muse/muse_server_hosts.h`, and it
changes with it (`tests/test_e2e_wifi.py` fails on a mismatch); `MGLS_CUSTOM_SERVER_HOSTS=1` takes any endpoint, for
development (a release build with it doesn't compile). Each of these
refusals comes before anything changes: nothing joined or stored, and the
session takes a retry. The step sends
`wifi_connecting` and calls `wifi_join()`; a named `auth` the board doesn't
list or doesn't know, or a password that doesn't fit it (`open` and `owe`
take an empty one, `psk` and `sae` a nonempty one), answers `wifi_failed`
(`unsupported_security`) instead, with no join. The board reports with
`wifi_join()`'s token, from the core's context (also from inside
`wifi_join()`), within 120 s (`MGLS_PROVISIONING_MS`; then
`pairing_confirm_timeout` and a drop; a report in before the poll that
reaches it is still handled (a `wifi_connected` alone only while nothing is
held back then: a message still held back at the deadline is cut, as the
`notify` row says), and what it sends gets one more 120 s if it
is still waiting for a buffer then, `MGLS_AGAIN`, before the session ends,
logged as `3 its end never went out`; so does a `wifi_failed`, or a failed
commit's `error_storage`, still waiting when its window ends). However many
tries a session
makes, no join's window and no wait after a `wifi_failed` runs past 10 min
(`MGLS_WIFI_TRIES_MS`) after its first `provision_v2`: a window that would
is cut there, and the session then ends as a timeout does. From then on no
`provision_v2` is taken, token-only or with a network: one ends the session
the same way (`pairing_confirm_timeout` and a drop). Only a report already
in whose message still waits for a buffer then gets its one more 120 s, as
above, for that message alone: once a `wifi_failed` has gone out the
session ends at once, and an `error_storage` drops the link 500 ms after
it. So a session ends 10 min + 120 s after its first `provision_v2` at the
latest.

| Report | Goes out | Then |
|---|---|---|
| `mgls_wifi_progress(s, t, MGLS_WIFI_CONNECTED)` | `wifi_connected` | |
| `mgls_wifi_progress(s, t, MGLS_WIFI_READY)` | `wifi_connected` if not yet, the commit, `auth_ok` | the session is consumed; a failed commit is `error_storage`, as token-only (one that can't go out ends the session, below) |
| `mgls_wifi_progress(s, t, MGLS_WIFI_AUTH_FAILED)` | `wifi_connected` if not yet, `auth_failed` | the session ends at once (`MGLS_EV_SESSION_ENDED`), the connection 500 ms after `auth_failed` went out, or 120 s after it was queued if it never finds a buffer; until then its writes are dropped and another connection gets `error_operation_in_progress` |
| `mgls_wifi_failed(s, t, reason)` (`MGLS_WIFI_FAILED`: no reason) | `wifi_failed`, with `reason` (`not_found`, `wrong_password`, `unsupported_security`, `no_ip`, `timeout`, `muse_unreachable`) | the session stays for another network, or token-only where allowed, within a new 120 s (up to `MGLS_WIFI_TRIES_MS` after the first `provision_v2`) |

The step's records (`wifi_connecting`, `wifi_connected`, `wifi_failed`,
an answer to a write during the step, a scan's `wifi_scan_result`) follow
section 3's rule: one that can't go out ends the session and drops the
link, nothing committed behind it, and section 3's deadline for a message
the stack never takes applies to them as to any.

Each join and scan gets a token of its own: a report with any other (an
earlier join's, a scan's, or one whose session ended) is ignored, and so is
a second `CONNECTED`.

While the step runs, a write on its connection is answered
`error_operation_in_progress` and changes nothing: a record under the
session's keys, its counter taken so a retry after the step decrypts, and
a hello, in plaintext, the session going on. A write that isn't valid JSON
gets an encrypted `error_invalid_command` and the step carries on, as on
the ESP32. A write that came in before the step's end is taken first. The
held `provision_v2` stays at the end of RX: a write too large for the room
in front of it (at least 890 B with the default limits), or a record that
doesn't open (a wrong counter, another session's, a bad tag), ends the
session (the first with `error_invalid_command`, as an oversized message
does) before anything reported after it goes out: a `READY` behind it
commits nothing and the old set stays. Another connection gets
`error_operation_in_progress` too. Against the ESP32 during its step:

| Write | Here | ESP32 |
|---|---|---|
| a second `provision_v2` | one as the apps send it is too large for the room: `error_invalid_command`, and the setup ends (the old set stays); the apps send none during the step | `error_operation_in_progress` |
| a rescan (`wifi_scan`) | `error_operation_in_progress` | its cached list |
| a hello | `error_operation_in_progress` in plaintext; the session goes on | starts over |

What `commit()` gets beyond the tokens and K (all NULL on `none`, strings
NUL-terminated, absent or empty ones NULL): `username`, `api_url`,
`api_url_v2`, `noise_host` and `preferred_vm_id` (only a VM id: 1 to 64
bytes of 0x21-0x7E; NULL erases the one saved), on token-only too; with a
network, `ssid`, `password`, `auth`, and, with `wifi_ota` set, on a first
setup, `ota_url` (only an `https://` URL of under 1,024 bytes of printable
ASCII, no control character or space: the core's own bound, where the
ESP32 takes any `https://` URL; anything else is left out) /
`ota_force` (a re-setup ignores `ota_url`, logged). `ota_url` names a
firmware image to install over the network just joined (`ota_force`: even
if it isn't newer), as the ESP32 Wi-Fi boards' setup can; a board that
updates over Bluetooth (mgcommands' SMP, section 8) leaves `wifi_ota` 0, as
the ESP32 Muse Gadget build refuses Wi-Fi updates. A board that sets it
fetches `ota_url` over https only (a redirect off https refused too) and
installs an image only if:

- its signature checks against the board's production signing key, never
  the public development key (anyone can sign an image with that one), and
- it isn't below the board's anti-rollback floor (a security version the
  device keeps and only raises), so an older image with a hole fixed since
  can't come back.

`ota_force` skips the version comparison (`esp32/main/ota.h`) and nothing
else: never the signature check, never the anti-rollback floor.

`MGLS_CRED_WIFI_SKIPPED` marks token-only only. `mglss_commit()` (section
7) stores only the tokens, K and the flags: the rest is the board's to
store in the same `commit()`, under the same contract, so a board that uses
the bundled store needs its own journal to store the network and these
fields atomically with the set (a failure leaves the previous set and what
went with it, never parts of both).

The board's part (as `app.c` does):

- With `MGLS_WIFI_AUTH_UNKNOWN`, a password means a secured network (one
  saved as `sae` stays WPA3); an empty one joins only a network the board's
  own scan shows open or OWE and it hasn't saved as secured, else
  `unsupported_security`, or `not_found` when no scan heard the name. A
  missing or unreadable saved password never makes a network open.
- Save the network once joined, and keep the saved networks as they were
  until a `commit()` carrying it succeeds: a failure the board reports, a
  failed `commit()` or `MGLS_EV_SESSION_ENDED` first (timeout, disconnect,
  a new hello, `mgls_abort()`) puts them back.
- A board that checks Muse with `req`'s tokens before `READY` (a first
  setup) reports `mgls_wifi_failed(MGLS_WIFI_MUSE_UNREACHABLE)` after
  `CONNECTED` when Muse doesn't answer over the network at all (a captive
  portal), and `AUTH_FAILED` when it answers and refuses; that network isn't
  kept. One that commits unchecked (a gadget set up again, `set_up()` true)
  keeps the network on trial, by the rule in `protocols/README.md` (Gadget
  setup over Muse Link).
- Time out the join yourself, inside the 120 s, with
  `mgls_wifi_failed(MGLS_WIFI_TIMEOUT)`, as the ESP32 does: the phone gets
  `wifi_failed` (`timeout`) and may try again. The core's 120 s only ends a
  join that never reports (`pairing_confirm_timeout` and a drop, logged as
  `2 the Wi-Fi join never reported`).
- Next to `erase()` (an encrypted `unpair`) and the board's own resets
  (hold-to-reset, `clear`), a revoked device token and Muse removing the
  device also forget the saved networks, any trial records and what
  `commit()` stored for the step (`username`, the endpoints, the preferred
  VM). So does erasing, at boot, a set that names no id (section 3,
  `bd_addr`).
- `mgls_wifi_scan_result(s, t, aps, n)`: the networks the scan heard,
  strongest first, each a `mgls_wifi_ap_t` (the name's bytes and length as
  the beacon has them, `rssi`, `secure`: it asks for a password, false for
  OWE). The core writes the list, names escaped as JSON strings, in that
  order while it fits `MGLS_WIFI_SCAN_MAX`, and leaves out a name
  `provision_v2` couldn't send back (empty, over 32 bytes, not UTF-8, or
  holding a NUL). One answer per scan: `MGLS_AGAIN` while a notification
  still goes out (call again after the next `mgls_poll()`); a newer
  `wifi_scan`, the step or the session's end makes the token stale
  (`MGLS_E_STALE`, nothing changes). `MGLS_E_SEAL`: the live scan's list
  couldn't be sealed; its token is spent and the session ends.

Cost (Cortex-M33 or Cortex-M4 thumb, `-Os`, Arm GCC 10.3, built as
`tools/size.sh` does): +3,542 B of code with logs off and +4,214 B with
logs on the Cortex-M33 (+3,540 B and +4,214 B on the Cortex-M4), the
workspace above, and `mgls_poll()` 1,088 B of stack worst case (1,080 B
with logs off, 968 B without the option), `mgls_wifi_scan_result()` 696 B
(GCC's call graph, plus the deepest callback: `tools/size.sh
-DMGLS_ENABLE_WIFI=1` lists both).

## 11. Hardware gates

Host tests cover the protocol, crypto and store logic. Only a device can
show: a real setup from the iOS and Android apps (with the press) and the
gadget then listed and proved as a BLE gadget; the hello's P-256 time on the
target and that the watchdog and BLE host tolerate it in `mgls_poll()`;
notification back-pressure on the vendor stack (`MGLS_AGAIN`); the store on
the real flash (and a power cut during a commit); advertising rotation and
the apps' classification (flags 0x02 / 0x03); the stack and workspace
headroom with media off and on; re-provisioning from a second phone. With
the Wi-Fi option: a real join of each kind the board lists, a wrong
password and a network out of range from both apps, the scan list, and the
saved networks put back after a failed setup.
