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

# GIGA Link core (`src/core`)

The platform-neutral Link session for the Arduino GIGA R1 WiFi target: one
Muse Noise session over a WebSocket byte stream, built on the SDK's
**unmodified** `esp32/components/noise_core` (compiled from its own tree, never
copied). No heap, no exceptions, no RTTI, no threads, no logging, no Arduino or
Mbed headers. Host-tested only (see Validation); nothing here has run on a GIGA.

| File | What |
|---|---|
| `giga_ws.h/.cpp` | RFC 6455 client framing: masked header encoder, in-place masking, strict streaming receiver (bounded message buffer, fragment reassembly, ping/pong/close) |
| `giga_link.h/.cpp` | `LinkCore`: Noise XX 1/2/3 (empty msg-3 payload), control stream, ≤3 request streams on the Gadget or Daemon service, timeouts, keepalive, fail-closed teardown |
| `../../tests/core/` | Native tests, test-only OpenSSL backend, Noise XX test responder, CMake harness |

## What the platform layer supplies

1. **`ByteStream`**: the TLS connection to the noise host on port 443, with the
   certificate verified, positioned right after a `101 Switching Protocols`
   response to `GET /v1/noise?...`. Build the upgrade request with the SDK's
   `esp32/main/noise_upgrade.h` (`noise_upgrade_build_request()`: vm_id
   escaping, `Authorization: Bearer` header, CR/LF refusal) and classify the
   reply with `noise_upgrade_classify()`; an auth rejection there is the
   "refresh the token" signal, as in `noise_control.cpp`. Non-blocking:
   `Write`/`Read` return `WouldBlock` instead of waiting; partial transfers are
   fine; `Closed` on orderly EOF, `Error` on failure.
2. **`CryptoBackend`** (noise_core's 9-method interface): X25519, SHA-256,
   HKDF-SHA256, AES-256-GCM and a CSPRNG (the STM32H7 TRNG). The core also
   draws every WebSocket mask from `Random()`.
3. **`Clock`**: monotonic milliseconds.
4. **`LinkBuffers`**: eight non-overlapping buffers (SDRAM), zeroed by the core
   when the session ends. Sizes matching the ESP32 PSRAM boards:

   | Buffer | Size | Rule |
   |---|---|---|
   | `ws_rx` | 12,288 | ≥ `max_inbound_ws_payload` (≤ 12 KiB) |
   | `transport_scratch` | 12,288 | ≥ `max_inbound_ws_payload − 16` |
   | `reassembly` | 32,768 | messages split over transport frames; larger ends the session |
   | `svc_scratch` | 12,288 | ≥ 256 |
   | `env_scratch` | 12,352 | ≥ 256; noise_core keeps a view in it until drained |
   | `ws_tx` | 16,448 | ≥ 14 + `env_scratch` + 46 |
   | `control_tx` | 8,196+ | 4 + the largest outbound control JSON |
   | `control_rx` | 32,768 | the largest inbound control JSON (longer: skipped whole) |

   About 140 KB in total; `LinkCore` itself is 2,100 bytes on a 32-bit build.

## Using it (one serialized worker)

```cpp
giga::link::LinkCore link(crypto, clock);          // long-lived; one session at a time
link.Begin(tlsStream, buffers, limits, callbacks); // after a verified upgrade
while (link.Poll() != giga::link::LinkState::Closed) {
  if (link.IsEstablished() && link.control_state() == ControlState::None)
    link.OpenControl("/api/gadget/control", {});             // Gadget service
  if (wantRegister && link.ControlSendIdle())
    link.SendControlMessage(registerJson);                   // u32-LE framed for you
  // requests: link.OpenRequest({service, verb, path, headers, ..., callback, ctx})
}
// link.close_reason() says why; reconnect policy and backoff are the caller's.
```

- **Callbacks** run inside `Poll()`/`Close()`. Every span they receive is valid
  only during the call. They must not call `LinkCore` (such calls return
  `Reentrant`; `Close()` is a no-op there).
- **One outbound slot**: `OpenRequest`, `SendBody` and `OpenControl` return
  `Busy` until `Poll()` has written the previous message out
  (`CanStartSend()`). Their inputs are copied before they return.
  Control messages and resets queue inside the core and go out in order.
- **Requests**: `Head` (status, headers, inline body), then `Body` chunks, then
  exactly one `Done` (`Complete`, `ResetByPeer`, `Timeout`, `TooLarge`,
  `ProtocolError`, `SessionClosed`). `Cancel()` is synchronous: no more
  callbacks, and a `Reset(Cancelled)` goes out. Stream errors reset that stream
  only. Frames for streams that aren't live are dropped and counted.
- **Control stream**: a non-200 head, a reset, or the server ending the stream
  ends the session (`ControlRejected` / `ControlReset` / `ControlEnded`), as on
  the ESP32 (the device must reconnect and register again).
- **Session failures fail closed**: malformed WebSocket, Noise or service
  frames, oversize frames, a msg-2 that does not authenticate
  (`HandshakeFailed`, treat it as an auth failure), IO errors, EOF, timeouts and
  RNG failures. Every live stream gets one `Done(SessionClosed)`, the control
  stream `Ended`, then `on_closed`. The `ClientSession` is destroyed (it zeroes
  its keys) and every lent buffer is zeroed.

Inbound sizes: `LinkLimits::max_inbound_ws_payload` defaults to 12 KiB and may be raised up
to `kMaxInboundWsPayloadCeiling` (65,535 B, the largest Noise transport message); `ws_rx` must
hold it and `transport_scratch` that minus the 16-byte tag. A service message split over several
transport frames is bounded by `reassembly` alone. On `FrameTooLarge`, `stats().too_large_where`
says which bound refused it (WebSocket message, transport frame, reassembly, handshake) and
`too_large_bytes` the size needed; `max_ws_message_rx` / `max_service_message_rx` record what was
seen. The GIGA runtime uses 65,535 / 65,519 / 540,672 B (a whole 512 KiB avatar file plus 16 KiB).
On a host without OpenSSL 3, `tests/core/run_host_tests.sh` runs the session and WebSocket tests
with a stand-in X25519 (the RFC vector tests need the CMake/OpenSSL build).

Defaults follow `noise_control.cpp`: handshake and write-stall timeouts of
15 s, a keepalive ping after 60 s idle, receive-idle end at 150 s, control
open 15 s, control chunks ≤ 8 KiB, request streams from id 16.

## Avatar contract note (PR #539 vs main)

This code base is PR #539 (`ae7869d5`). There the avatar flow uses Daemon
`GET /identity` and `/fs/raw` ranges. Current main (`440e06ff`, #521) reads the
paired avatar through the Gadget API (`noise_ctrl_req_open_gadget_api`). Both
work through `OpenRequest()` with `ServiceType::Gadget` or `ServiceType::Daemon`.
The exact Gadget path, headers and response shape must come from main's
`noise_control`/`avatar_sync`; this core does not hard-code any avatar route.

## Integration needs (parent)

- Compile as C++17 (`-std=gnu++17`; Arduino Mbed defaults to gnu++14), plus the
  include path `<repo>/esp32/components/noise_core/include` (noise_core's
  headers use `<xplat/noise/core/...>`). Compile these six noise_core sources
  unmodified: `ClientSession`, `InitiatorHandshake`, `ServiceCodec`, `Status`,
  `Transport`, `TransportFrameCodec` (`.cpp`). Do not compile
  `PsaCryptoBackend`/`MbedtlsCryptoBackend`/`X25519*`: they are the ESP32
  backends. In an Arduino library, use one wrapper `.cpp` per source that
  `#include`s it by relative path; don't copy it.
- Provide the GIGA `CryptoBackend` and check it against the same public vectors
  the tests use (cacophony XX, RFC 7748, RFC 5869) **on the device**.
- Not in this core (the caller owns them): TLS and the upgrade, token
  refresh/`fetch_vms`, the `link.register`/invoke/heartbeat JSON, reconnect
  backoff, the tunnel, the BLE device session, request replay across
  reconnects, TLS session resumption.
- Not yet compiled with the Arduino Mbed core's GCC 7 for Cortex-M7 (no Arm
  toolchain on the build host). Do that first; the code avoids features newer
  than C++17.

## Validation (host only)

```sh
cmake -S arduino-giga/tests/core -B build-giga-core -G Ninja   # MUSE_SDK_ROOT defaults to the repo root
cmake --build build-giga-core && ctest --test-dir build-giga-core --output-on-failure
# Sanitizers: -DGIGA_SANITIZE=ON (needs the compiler's ASan/UBSan runtimes)
```

There are 55 tests:
- the test backend and responder against the cacophony Noise XX vector, RFC 7748 and RFC 5869, and noise_core's own `ClientSession` against the responder;
- 13 WebSocket framing and strictness tests;
- 38 `LinkCore` scenarios: handshake (1-byte IO, blocked writes, auth failure, timeout), buffer validation, RNG failure, control open/register/skip/reject/end/reset/timeout/bounds, Gadget and Daemon requests, the stream limit, Busy and copy-before-return lifetimes, ordered body chunks under 7-byte writes, body and response bounds, server resets, out-of-order frames, cancel, timeouts, unknown streams, reentrancy, malformed and oversize frames, multi-frame reassembly and its bound, header overflow, EOF/IO errors, write stall, server Close echo, ping/pong/keepalive/idle, local close and reuse.

The core compiles with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion
-Wsign-conversion -Wold-style-cast -Werror`, in 64-bit and 32-bit (`-m32`) builds. These checks are host and test-server only: they say nothing about the
production server, the GIGA's TLS, or its crypto.
