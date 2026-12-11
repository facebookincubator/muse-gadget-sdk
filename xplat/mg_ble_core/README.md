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

# xplat/mg_ble_core: the musegadgets BLE protocol core

**Experimental:** BLE gadget support is experimental while the Muse apps
gate it.

The device side of the musegadgets BLE protocol
([`protocols/mgcommands.h`](../../protocols/mgcommands.h)) with no Bluetooth
stack, RTOS or chip in it. A gadget SDK builds it and supplies a port (its
options, log, clock and memory) and a BLE layer that carries the protocol's
characteristics and drives the core. The ESP32 SDK is the port in this
repository ([`esp32/components/muse_gadget_ble`](../../esp32/components/muse_gadget_ble/README.md),
on NimBLE), and its README describes the gadget's behavior in detail. The
Zephyr SDK has its own implementation of the protocol (`zephyr/src`) and
doesn't build this one.

## Files

| File | What it does | Host tests (`esp32/tests`) |
|---|---|---|
| `src/mg_proto.c` | The protocol for one connection: commands, settings, capture and its outbox (`mg_capq_t`), gestures, the clip queue commands, playback and the token proof. The platform's side is `mg_proto_ops_t` (`src/mg_proto.h`) | `test_mg_ble`, `test_mg_token_proof` |
| `src/mg_session.c` | The device session (`mg_command_session`) for one connection: hello and the credentials after it, the client's session state, messages both ways with credit and abort, `credentials_update`, and the JSON both ways (`include/mg_session.h`) | `test_mg_session` (the JSON vectors) |
| `src/mg_codec.c`, `src/mg_opus.c` | SBC, LC3 and Opus encoders, mono, whole frames, `change_data_type` parameters; Opus is CELT-only packets on libopus's CELT layer | `test_mg_codecs` |
| `src/mg_queue.c` | The offline clip queue on a flash store the platform gives (`mg_store_t`), safe against resets | `test_mg_ble` |
| `src/mg_route.c` | Where a press goes: BLE, Wi-Fi, the queue, or nowhere | `test_mg_ble` |
| `src/mg_play.c` | Playback: the ring the client's frames go into (flow control, prebuffer, underruns, drain and drop), the decoder (SBC, LC3, Opus, PCM to 16 kHz), and the drift trim | `test_mg_play`, `test_mg_ble`, `test_mg_ble_client` |
| `src/mg_resample.c` | Rational polyphase resampler (8, 32, 44.1 and 48 kHz to 16 kHz), integer arithmetic | `test_mg_play` |
| `src/mg_chain.c` | A board's speech chain on the player's output: when it runs, drains and empties around a reply's end, a flush, a drop and the barge-in pause | `test_muse_spk_dsp` |
| `src/mg_ui.c` | UI input: touch samples to down / move / up events, the square-to-disc warp and its inverse, `hid_map`, the HID report map and reports, the relative pointer's moves | `test_mg_ui`, `test_mg_ble` |
| `src/mg_linkpol.c` | Link modes (sleep, ready, active) and their connection parameter requests, as a policy the BLE layer runs | `test_mg_linkpol` |
| `src/mg_link_answer.c` | Whether each link answered the gadget's own GATT request, and the run of unanswered links that means a dead BLE host | `test_mg_link_answer` |
| `src/mg_voice.c` | The voice transport layer a push-to-talk loop calls (`include/mg_voice.h`), over the BLE layer's state (`src/mg_ble_priv.h`) | built only |
| `smp/` | The MCUmgr SMP core, vendored (`smp/VENDORED.md`), under a backend the platform gives (`smp/mg_smp_backend.h`) | `test_mg_smp` |
| `include/` | What the gadget's own code calls: `mg_ble.h` (the BLE layer's API, which the platform implements), `mg_session.h`, `mg_voice.h`, `mg_route.h`, `mg_token_proof.h` and the types they share | |

## Porting

A platform supplies:

- **`mg_port.h`**, the same file on the include path of the core and of
  every file that includes a core header (the BLE layer and the push-to-talk
  loop too). A file that includes `src/mg_config.h` (`mg_proto.h`,
  `mg_codec.h` and `mg_play.h` do) or `include/mg_voice.h` stops with an
  `#error` when built without it, unless the build defines `MG_NO_PORT`, as
  the host tests do (they give the `MG_*` options they need themselves). It
  gives:
  - the `CONFIG_MUSE_GADGET_BLE_*` options in effect, with the names and
    meanings of `esp32/components/muse_gadget_ble/Kconfig`, a bool option 1
    when on (none set: the defaults in `src/mg_config.h`);
  - `MG_LOGE`, `MG_LOGW` and `MG_LOGI(tag, fmt, ...)`: one log line each,
    printf formats, no newline;
  - `int64_t mg_port_time_us(void)`: microseconds since boot, never going
    back. The BLE layer must stamp `mg_capture_req_t.armed_us` with this same
    clock: `mg_voice.c` measures start_mic's window against it;
  - memory that `free()` releases: `mg_port_malloc_prefer_ext(n)` (external
    RAM where the board has it, else internal), `mg_port_malloc_ext(n)`
    (external only, NULL without), `mg_port_malloc_int(n)` (internal only)
    and `mg_port_int_largest_free()`.

  [`tests/host/mg_port.h`](tests/host/mg_port.h) is the smallest port, and
  `esp32/components/muse_gadget_ble/port/mg_port.h` the ESP-IDF one.
- **A BLE layer**: the services in `mgcommands.h`; one `mg_proto_t`, set up
  once with `mg_proto_init()` (it allocates state it never frees; on false,
  below, the layer starts nothing) and reused for every connection,
  `mg_proto_connect()` when a client's link comes up and
  `mg_proto_disconnect()` when it ends, as `mg_ble.c` does; its
  `mg_proto_ops_t` with both its clocks: `now_ms`, milliseconds in 32 bits
  that wrap every 2^32 ms (about 49.7 days), which the core's timers read (the
  held turn's move to the clip queue, the output's staleness, the proof's
  answer time, the call's tail and the rest; they take differences, so they
  hold across the wrap), and `mono_ms`, the same clock in 64 bits that never
  goes back, which the press window reads (needed with `press_gate` on; left
  NULL, it falls back to `now_ms`, whose wrap would let a press 2^32 ms old
  look fresh again; with neither clock the timers never run out); what
  `mg_voice.c` calls (the functions in `src/mg_ble_priv.h`: the lock, the
  protocol and queue instances, the clocks, the worker and playback wake-ups,
  haptics; and `mg_ble_link_activity`, `mg_ble_link_turn` and
  `mg_ble_link_action` in `include/mg_ble.h`), and `include/mg_ble.h` for the
  gadget's own code. That header is the ESP32 BLE layer's API: its hooks for
  the host BLE server (`mg_ble_services`, `mg_ble_gap_event` and
  `mg_ble_configure_host` in NimBLE's types, and the advertising hooks beside
  them for Home Link's server) are ESP32's, and a layer on another stack
  leaves them out.
- **The rest**: the token proof's crypto (`include/mg_token_proof.h`), the
  seal's ([`xplat/mg_device_session`](../mg_device_session)), an SMP backend
  for updates, the codecs ([`xplat/libsbc`](../libsbc), and
  [`xplat/liblc3`](../liblc3) or [`xplat/lc3fx`](../lc3fx) for LC3,
  libopus's CELT layer for Opus) and [`xplat/muse_vstream`](../muse_vstream)
  for video.

A port's build can't leave a gate open by leaving its hook out:
`mg_proto_init()` returns false without the token proof's hooks
(`proof_key`, `proof_clear`, `set_up`, `random`) or with `press_gate` on and
no `mono_ms` (`mg_proto_config_gap()` says which, for the platform's log), and
the refused `mg_proto_t` takes no connection and answers no from every gate;
`mg_smp_check()` fails an env without `may_change`, `MG_SMP_TRUSTED_CFG`
builds too. Only a build that defines `MG_NO_PORT` (the host tests) may leave
them out, which keeps the proof, press and update gates off; one that defines
it beside a port's `mg_port.h` stops with an `#error`.

A shipped build sets, as `esp32/components/muse_gadget_ble/mg_ble.c` does:

- `mg_proto_config_t`'s `output_proof`, `press_gate` and `proof_inputs`
  true;
- `mg_proto_ops_t`'s `proof_key`, `proof_clear`, `set_up` and `random`, with
  `random` drawing from a CSPRNG, and both clocks, `now_ms` and `mono_ms`;
- `mg_proto_press()` called only for presses the device itself detected;
- in the SMP core, `mg_smp_platform_t`'s `may_change`, `may_upload` and
  `refusal_rc`, over a backend that refuses another board's image before
  writing any of it and checks the image's signature before `commit()` makes
  it bootable;
- in front of the SMP core, the BLE layer's own request checks, as
  `esp32/components/muse_gadget_ble/mg_smp_front.c` does: requests put back
  together within the core's slot (`mg_smp_config_t.slot_size`, 1024 B here;
  the front's limit must equal it, as `mg_ble.c` asserts, so only a longer
  request's header reaches the core, which answers EMSGSIZE, and the rest is
  dropped); a request nested deeper than 8 levels, or one that can't be read
  to its end, refused with rc 3 before any decoder sees it; and an upload
  write past the upload's declared length answered with rc 11, which ends the
  upload (the core alone would drop the extra bytes and answer 0);
- a port that confirms updates with a press on the device checks each update
  change (each upload, image state write, reset and erase), not only an
  upload's start: the core asks `may_change`/`may_upload` when a transfer
  starts and lets that connection's transfer finish unasked, so
  `mg_smp_front.c` asks about each change itself, bound to the image the
  press confirmed (`esp32/components/muse_gadget_ble/mg_smp_gate.h`).

To build it, compile `src/*.c` (`mg_opus.c` only with Opus) and `smp/*.c`
with the port's directory (the one holding `mg_port.h`), `include`, `src`
and `smp` here, `protocols/`, the codecs' headers,
`xplat/mg_device_session/include` and `xplat/muse_vstream/include` on the
include path.

## Tests

`tests/run.sh` builds every source but `mg_opus.c`
(`esp32/tests/test_mg_codecs` builds it with libopus) with the host port and
no platform headers. The behavior tests compile these sources against fakes
in `esp32/tests`: `test_mg_ble`, `test_mg_ble_client`, `test_mg_codecs`,
`test_mg_hand_token_owner`, `test_mg_link_answer`, `test_mg_linkpol`,
`test_mg_play`, `test_mg_session`, `test_mg_smp`, `test_mg_token_proof`,
`test_mg_ui`, `test_muse_ptt_ui`, `test_muse_spk_dsp`, `test_muse_subs`,
`test_muse_voice_call` and `test_video_route` (from `esp32/`, each with
`python3 -m unittest discover -s tests -p '<module>.py'`). CI runs the first
in `.github/workflows/xplat-libraries.yml` and the second in
`.github/workflows/esp32.yml`.
