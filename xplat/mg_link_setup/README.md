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

# Portable Muse Link setup (device side)

The device side of Muse Link setup v5 and the mgcommands token proof, per
the Muse Gadget setup contract v2, in dependency-free C99 for gadget SDKs
that have no Link setup of their own: a bare-metal main loop or an RTOS
task.
No allocation, no threads, no OS calls. `INTEGRATION.md` is the porting
guide.

| Path | What |
|---|---|
| `include/mg_link_setup.h` | the setup core: the 0xFE framing, community pairing v5, get_device_info, the press, token-only `provision_v2`, advertising helpers; with `MGLS_ENABLE_WIFI`, the Wi-Fi step (experimental) |
| `include/mg_token_proof.h` | `mg_command_token_proof` (34) for an mgcommands handler |
| `include/mgls_store.h` | optional: the setup set on two raw flash slots (atomic replace) |
| `include/mgls_crypto.h` | the crypto backend interface |
| `include/mgls_config.h` | compile-time limits (they size the lent workspace) |
| `src/` | the core, the proof, the store, the JSON / base64url helpers |
| `src/crypto/mgls_crypto_builtin.c`, `mgls_uecc.c` | self-contained crypto: SHA-256, HMAC, HKDF, AES-256-GCM, P-256 (micro-ecc) |
| `src/crypto/mgls_crypto_psa.c` | the same on PSA Crypto (`-DMGLS_CRYPTO_PSA`) |
| `third_party/micro-ecc/` | micro-ecc, BSD-2-Clause, unmodified (its README has the provenance) |
| `tests/` | host tests (`tests/run.sh`) |
| `tools/` | code size and stack per target (`size.sh`), rv32 instruction counts under QEMU (`qemu/run.sh`) |

## API in one screen

```c
static mgls_t setup;                 /* 44 B on 32-bit: all the permanent state */
static const mgls_config_t cfg = {   /* in flash: identity + callbacks */
	.bd_addr = addr, .firmware_version = "1.2.3", .mgcommands = 1,
	.borrow = lend_ws, .release = return_ws,          /* the workspace */
	.notify = tx_notify, .disconnect = drop_link, .random = trng,
	.commit = store_commit, .erase = store_erase,     /* atomic replace */
	.sdk_token = sdk_token, .event = on_event, .log = log_line,
	.set_up = holds_a_set,       /* required: without it mgls_init() refuses the config */
	.may_prompt = prompt_gap_ok, /* required in release builds: since_ms >= MGLS_RESETUP_PROMPT_MS */
	.setup_mode = in_setup_mode, /* a one-key board only: booted with its key held, for 5 min */
};
MGLS_STATIC_HOOKS(holds_a_set, prompt_gap_ok); /* beside a constant config: a NULL hook doesn't build */

if (mgls_init(&setup, &cfg) != MGLS_OK) {}     /* boot; MGLS_E_CONFIG (no set_up, or no may_prompt in a
                                                * release build): every hello refused, stop the self-test */
mgls_connected(&setup, now_ms);                /* any connection */
mgls_mtu_changed(&setup, mtu);
mgls_rx(&setup, data, len);                    /* RX characteristic write */
mgls_poll(&setup, now_ms);                     /* main loop, <= 50 ms apart while !mgls_idle() */
shown = visible ? mgls_prompt_seq(&setup) : 0; /* after each poll, and as the prompt is covered or revealed */
if (shown == 0) up = 0;                        /* nothing kept while it isn't visible */
else if (reads_up && debounced_up) up = shown; /* read when shown changes (the baseline) and at every scan */
/* a press passes the up kept from before it, never shown as it is when the press is reported */
if (mgls_press_key(&setup, MGLS_KEY_TALK, up) != MGLS_PRESS_NONE) {} /* a key: not push-to-talk then */
mgls_press_key(&setup, MGLS_KEY_OTHER, up);    /* a key that isn't the talk key (a re-setup's confirm) */
mgls_confirm_gesture(&setup, up);              /* a tap on the Confirm disc (up: its last untouched sample) */
mgls_dismiss(&setup);                          /* "Not now": the back gesture; shown = 0 now (prompt_seq is 0) */
mgls_confirm_armed(&setup);                    /* the UI shows "Tap to pair" / "Press <key> to pair" */
mgls_disconnected(&setup);

/* MGLS_ENABLE_WIFI (a board that joins Wi-Fi itself): .wifi = MGLS_WIFI_OPTIONAL, .wifi_auth, .wifi_join, .wifi_scan */
mgls_wifi_progress(&setup, token, MGLS_WIFI_CONNECTED); /* then MGLS_WIFI_READY: the commit, auth_ok */
mgls_wifi_failed(&setup, token, MGLS_WIFI_WRONG_PASSWORD); /* wifi_failed + reason: the session may try again */
mgls_wifi_scan_result(&setup, token, aps, n);       /* a wifi_scan's networks, strongest first */

static mgtp_t proof;                           /* 40 B, per connection */
mgtp_rx(&proof, payload_after_cmd_34, len);    /* mgcommands command 34 */
mgtp_reset(&proof);                            /* connect, disconnect, MGLS_EV_PROVISIONED */
```

## Numbers

Default limits (a `provision_v2` of up to 2,560 B with every optional field
the iOS app sends; tokens of up to 1,024 B and 2,048 B, the pair with
node_id and the longest `access_expires_at` within the device session's
2,048 B credentials; the real ones
measured 403 B and 1,396 B).

**RAM**

| Allocation | Bytes |
|---|---|
| `mgls_t` (permanent) | 44 on rv32 / Cortex-M (48 with `MGLS_ENABLE_WIFI`) |
| `mgtp_t` (permanent, or per connection) | 40 |
| `mglss_t` (optional store) | 16 |
| static data (the RNG hook) | 12 |
| workspace, lent only while the setup service is in use | 4,568 (RX 3,624, TX 572, JSON fields 192, session 96, identity 64, reassembly and transmission state 20) |
| stack, `mgls_poll()` handling a hello (P-256) | 960-992 worst case (GCC call graph); 1,040 measured under QEMU with the callbacks |
| stack, `mgls_poll()` other steps / `mgtp_rx()` | 880 measured / 712-800 worst case (672 measured) |
| stack, `mgls_rx()` / `mgls_press()` | 40-80 / 16 |

**Code** (`-Os`, `--gc-sections`, the core + token proof + builtin crypto,
without the optional store; libc's mem*/str* not counted):

| Target | Logs on | Logs off (`MGLS_ENABLE_LOG=0`) |
|---|---|---|
| rv32imc, xPack GCC 15.2 | 23,970 B | 21,612 B |
| Cortex-M4 thumb, Zephyr SDK GCC 14.3 | 23,589 B | 19,950 B |

What dominates (rv32imc, logs off): the protocol core 9.5 KB (handshake,
records, dispatch, provisioning, framing; 2.3 KB more with logs), micro-ecc
P-256 4.7 KB, SHA-256 / HMAC / HKDF / AES-256-GCM 3.7 KB, the strict JSON
reader/writer and base64url 3.1 KB, the token proof 0.6 KB. The optional
two-slot store adds 1.6-1.9 KB. `tools/size.sh` reproduces these.
`MGLS_ENABLE_WIFI` adds 3,542 B of code with logs off, 4,214 B with them
(Cortex-M33 thumb, Arm GCC 10.3; 3,540 B and 4,214 B on a Cortex-M4), and
grows the workspace to 6,112 B (TX 1,764 B for the scan list, RX 3,964 B
for a `provision_v2` with a network) and `mgls_poll()`'s worst-case stack
to 1,088 B (1,080 B with logs off).

**Time** (`tools/qemu/run.sh`: rv32imc instructions retired under QEMU
`-icount`): a hello costs 27.0 M instructions (P-256 key generation 13.2 M,
the point check and shared secret 13.2 M, the transcript and key schedule
0.5 M); `client_finished` 0.19 M; the press 0.14 M; decrypting and
committing a 2.0 KB `provision_v2` 2.0 M (AES-256-GCM is ~790
instructions/byte: bit-serial GHASH and a byte-wise AES, small rather than
fast); a token proof challenge 0.18 M. At ~120 MHz and 1-1.5 cycles per
instruction a hello blocks the calling loop for roughly 0.23-0.34 s. On the
host (Apple M-series) the same P-256 code takes 0.14 ms per key generation
or agreement with 64-bit words, 0.36 ms with the 32-bit word path rv32
uses.

## Tests

```sh
tests/run.sh          # strict -Werror build, unit tests in four builds,
                      # end-to-end (ASan + UBSan, and on PSA), and again
                      # with the Wi-Fi option
```

- `tests/test_unit.c`: SHA-256 / HMAC / HKDF / AES-256-GCM KATs, P-256
  against `esp32/tests/vectors/link_pairing_v5.json` and invalid points, the
  token proof against
  `protocols/test-vectors/mg-token-proof-v1.json` frame by frame and its
  rules, the JSON reader and writer, base64url, advertising helpers, and the
  two-slot store cut at every flash operation (torn write, power loss).
  Built five ways: -O2, ASan + UBSan, the sealed clear (`MGDS_CAP_SEALED_CLEAR=1`), the constant-time S-box, PSA.
- `tests/test_e2e.py` + `tests/phone.py`: an independent phone (Python,
  `cryptography`) against `tests/sim.c` (the core, the proof and the store on
  a RAM flash): the vector session byte for byte; whole setups at MTU 23,
  185, 247 and 498; a prompt with no timer and the confirmed-idle timeout;
  presses before the prompt is up (the poll after it went out) swallowed,
  one press in its very millisecond confirming, a press or tap whose key
  went down before the prompt went up confirming nothing however late it is
  reported (the next press confirms), one press confirming when the key
  was up as the prompt showed with no scan since (an interrupt-driven key or
  a slow loop), none while the prompt is drawing or covered nor from an
  edge taken before a cover, a key held across 256 takeovers confirming
  nothing, an answer
  sent before that
  poll keeping the prompt; the back gesture dismissing it; the talk key
  dismissing a re-setup prompt and a one-key board refusing a re-setup
  outside setup mode; a hello taking its own connection's prompt over (a
  press begun before the new hello's prompt went out confirming nothing) and
  another connection's getting busy; re-provisioning a
  set-up gadget (old K refused, new K matches, the old token gone, never two
  sets), confirmed by another key or the Confirm disc (a re-setup's
  `ota_url` ignored and logged);
  commit failures at every
  flash operation (the old set stays, `error_storage`); an oversized
  `provision_v2`; replayed, skipped, tampered and foreign records (session
  reset and disconnect); every error status; no / overlong SDK token; the
  longest identity strings; notification back-pressure; workspace denial; a
  record that can't go out ending its session, nothing committed behind it
  and its drop kept (a failed commit's `error_storage`, an
  `error_unknown_action`, a timeout's with a hello behind it or held back
  past its session's end, another connection's write or `mgls_abort()`
  before the drop); a
  message the stack never takes with no phase deadline left (`auth_ok`
  after the commit) given up after 120 s and the link dropped, the commit
  kept, and a timeout's status after 1 s (`MGLS_TIMEOUT_FLUSH_MS`).
  The sim checks that the workspace is returned wiped and that no
  notification exceeds MTU - 3.
- `tests/test_e2e_wifi.py`: the same phone against the sim built with
  `MGLS_ENABLE_WIFI` (which also passes all of `test_e2e.py` with wifi
  `none`): `device_info` for each mode; token-only with the endpoints; a
  network that isn't one refused (an ssid of 1 to 32 bytes, a password of at
  most 64); endpoints that aren't Muse's refused (`error_invalid_host`),
  the list read against `esp32/components/muse/muse_server_hosts.h`; the
  step's statuses in order, an open network, every `wifi_failed` reason and
  a retry with another network or none, writes during the step answered busy
  with their counters kept in step (the held message untouched) and taken
  before the step's end, one that doesn't fit beside the held message (a
  second `provision_v2` of the apps' size) or doesn't open (a bad tag)
  ending the step before a report behind it; a record that can't go out
  ending its session, nothing committed behind it (each of the step's, a
  scan's answer, an `error_storage` after the join or before the step); the
  tries ending 10 min after the first
  `provision_v2`, and a retry after that refused, token-only or with a
  network, while a report already in (`READY` and its failed commit's
  `error_storage`, or a `wifi_failed` with its reason, after which the
  session ends) still goes out; a report just before the deadline still
  handled, its messages held back by the stack too (bounded), a failed
  commit's `error_storage` then the timeout with no new window, and
  `wifi_connected` alone before the timeout, while a message still held
  back at the step's deadline is cut there; a hello in the window after a
  `wifi_failed` on its own 60 s, its held-back `confirm_required` cut there;
  `auth` kinds
  checked against the board's list; `auth_failed` ending the session (nothing taken
  until the drop, nothing moving or cancelling it, `mgls_abort()` included,
  another connection busy, the drop bounded when it never goes out); a join
  that never reports, reports from
  inside the call or late; a disconnect during the step; a failed commit
  after the join; a re-setup with a network (`ota_url` ignored); `ota_url`
  only as https (under 1,024 bytes, no control character) and only to a
  board that takes it; `preferred_vm_id`; the scan (names escaped and
  unusable ones left out, a long list cut to what fits, from inside the
  call, `MGLS_AGAIN`, only the live scan answered, only on a confirmed
  session, a late result dropped).

## Behavior

Message for message the reference firmware (`esp32/main/ble_server.c`,
`link_pairing.c`, `zephyr/src/mg_setup.c`), with the contract v2 changes:
`pairing_client_hello` is accepted on a set-up gadget and a confirmed
session's `provision_v2` replaces the stored set in one commit; the SDK
token comes from the platform. A session provisions once, as the Zephyr
reference: after `auth_ok` a further `provision_v2` (or `unpair`,
`wifi_scan`) on it gets the encrypted `error_pairing_confirm_required`, and
a new setup needs a new hello and press; a `provision_v2` that failed
(`error_missing_credentials`, `error_wifi_unsupported`, `error_storage`)
leaves the session usable for a retry (`error_storage` still ends the
connection 500 ms later; a retry that commits first, or with the Wi-Fi
option one that starts the Wi-Fi step, cancels that; one that can't go
out, as any record, ends its session at once). Where it differs, and why:

- The firmware can take the workspace back from a consumed session with
  `mgls_abort()` (for media on the same connection); a record after that
  gets no answer and a disconnect, so a second `provision_v2` is still
  refused.
- A message larger than the workspace's RX buffer gets an encrypted
  `error_storage` on a confirmed session (any other session: reset), then a
  disconnect; the ESP32 drops anything over 8 KB silently.
- Decryption, ECDH and the commit run in `mgls_poll()`, not in the write
  callback; a message that completes while a reply is still going out waits
  for it (writes arriving meanwhile are dropped: the apps never pipeline).
- An unframed write in the middle of a chunked message drops the partial
  message (the reference keeps both).
- Record counters are 32-bit (a larger counter fails as a mismatch would).
- A record (anything encrypted under the session) that can't go out
  (`notify()` < 0) spent a counter the phone never saw, so nothing after it
  could be opened: its session ends at once, nothing runs behind it (no
  retry, no commit), and the link drops at the next poll, whatever was due
  to follow the record.
- A message the stack never takes (`MGLS_AGAIN`), with no phase deadline
  left to end it (`auth_ok` after the commit, or one while the prompt is
  up), is given up 120 s after it was queued: a record so ends its session
  (and the prompt) and the link drops; any other message is only dropped. A
  commit that succeeded stays. A timeout's or a dismiss's status gets 1 s
  (`MGLS_TIMEOUT_FLUSH_MS`) instead.

With `MGLS_ENABLE_WIFI` (experimental: host-tested only, not yet run on a
gadget or with the apps; `INTEGRATION.md` section 10) the Wi-Fi step
follows `esp32/main/app.c` `on_provision()`, with the join, the saved
networks and any check with Muse the board's, and refuses endpoints that
aren't Muse's (`error_invalid_host`) as the ESP32 does, on `optional`. A
gadget is `none` or `optional` (no `required` mode yet). It leaves out what
the ESP32 adds beyond `protocols/README.md`:
`proxy`, the device key fields, and the `url` / `force` names for
`ota_url` / `ota_force`. Where it differs:

- A write during the step is answered `error_operation_in_progress` (a
  record under the session's keys, its counter taken); a rescan
  (`wifi_scan`) too (the ESP32 answers it with its cached list), and a
  hello, in plaintext (the ESP32 starts over). A write too large for the
  room left in RX in front of the held `provision_v2` (at least 890 B with
  the default limits) ends the session, as an oversized message does, so a
  second `provision_v2` as the apps send one ends the setup (the ESP32
  answers it `error_operation_in_progress`; the apps send none during the
  step).
- `ota_url` reaches only a board that sets `wifi_ota`, on a first setup
  with a network, and only as an `https://` URL of under 1,024 bytes of
  printable ASCII (the ESP32 takes any `https://` URL).
- A join that never reports ends, 120 s after `wifi_connecting`, with
  `pairing_confirm_timeout` and a drop (the ESP32 answers `wifi_failed`
  after its own join timeout and keeps the session; a board does that with
  `mgls_wifi_failed(MGLS_WIFI_TIMEOUT)` before the 120 s).
- Each `wifi_failed` gives the next try 120 s, as on the ESP32, but the
  tries end 10 min after the session's first `provision_v2`
  (`MGLS_WIFI_TRIES_MS`): no join's window or wait after a `wifi_failed`
  runs past it (a report already in still gets its one 120 s to go out),
  the session then ends as a timeout does, and a `provision_v2` after it
  is refused that way (the ESP32 starts its window again at every
  `wifi_failed`, with no end).
- `auth_failed` ends the session at once and the connection 500 ms later
  (120 s later if `auth_failed` never finds a buffer); writes until then
  are dropped (another connection gets `error_operation_in_progress`).
- An ssid over 32 bytes or a password over 64 is
  `error_missing_credentials` (the ESP32 cuts them at its driver).
- A `null` ssid and password count as absent: token-only where the gadget
  allows it (the ESP32 answers `error_missing_credentials`, or
  `error_wifi_unsupported` on `none`), as the core does without the option.

## License

The repository's Apache-2.0, except `third_party/micro-ecc` (BSD-2-Clause,
`third_party/micro-ecc/LICENSE.txt`).
