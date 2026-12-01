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

# GIGA account module (`src/account`)

This is the platform-neutral account, token and VM API and the control-stream JSON for the
Arduino GIGA R1 WiFi target. It follows `esp32/main/vm_api.c`, the token lifecycle in `app.c`,
`vm_connect.h`, `components/muse/muse_server_hosts.h` and the JSON shapes in
`noise_control.cpp` (`build_register_json`, `wrap_result_json`, the register reply). It is
C++17 with no exceptions, no RTTI and no logging. JSON uses cJSON 1.7.19 from
`third_party/cjson` with your allocator, and output goes to caller-owned fixed buffers. It has
been tested on the host only.

| File | What |
|---|---|
| `giga_account_json.*` | `InstallJsonAllocator()` (cJSON hooks). A bounded shape check: size, NUL and `\u0000`, depth and node count. A strict parse: no trailing bytes, object only. String copy with bounds. |
| `giga_vm_api.*` | Server allowlists, the IMF-fixdate `Date` parser, the `fetch_vms` and token-pair parsers, VM selection and connect parameters, and `VmApi` (fetch_vms, mint, two-leg refresh, retry with backoff via `Poll()`) |
| `giga_credentials.*` | `CredentialManager`: ensure an access token, mint, refresh, store, revoke, refusal backoff, the periodic refresh, and fetch_vms with one refresh |
| `giga_register.*` | Builders for `link.register`, `link.result` and `link.heartbeat`, plus the register-reply parser |

## What you supply

- **`HttpJsonClient::Perform()`**: synchronous HTTPS to the allowed API base, using Mbed TLS
  with certificate verification.
  - Send exactly the given headers: `Authorization`, `X-API-Version: 1.0.0`, and
    `Content-Type` for POST.
  - **Never follow redirects.** Return the 3xx as is; the module fails on it, so
    `Authorization` never reaches another origin.
  - Write at most `responseCap` bytes and set `truncated` if more arrived.
  - Copy the raw `Date` header into `date`, and use `status = 0` for a transport failure.
  - Don't log headers or bodies.
- **`CredentialStore`**: your durable, journalled store.
  - `Replace(next, expectedRefresh)` returns `Durable` only after the new pair and its expiry
    have been written in one commit and read back. It returns `Superseded` if another pair is
    stored now, and `Failed` when nothing changed. Keep the old pair, the proof key K, the
    node id and the rest of the setup exactly as they were.
  - `EraseIfCurrent()` erases only the pair a revocation was for, and keeps Wi-Fi.
- **`AccountClock`**: monotonic ms, plus wall-clock unix seconds. Report anything before 2024
  when the wall clock is unset.
- **cJSON allocator**: call `InstallJsonAllocator({ctx, alloc, free})` once at boot, before
  any cJSON use. The hooks are process-global, so every cJSON user shares them.
- **Buffers**: `VmApi` takes a response buffer of 32 KiB (`kMaxResponseBytes`). The objects
  are large, so allocate them statically or in SDRAM. Sizes on a 32-bit build:

  | Object | Bytes |
  |---|---|
  | `VmApi` | 5,144 |
  | `CredentialManager` | 12,472 |
  | `VmList` (8 entries with their tokens) | 20,508 |

## Use

```cpp
InstallJsonAllocator({&heap, SdramAlloc, SdramFree});           // once, at boot
VmApi api(httpsAdapter, respBuf, sizeof respBuf);
api.SetApiBase(provisionedApiUrlV2);   // refused unless allowlisted; default kept
api.SetSdkToken(runtimeSdkToken);      // optional; validated; never logged
CredentialManager creds(api, store, clock);
creds.SetDeviceId(nodeId);             // the node id the tokens are for
auto o = creds.BeginFetchVms(&vmList);                           // never blocks
while (o == CredentialOutcome::InProgress) { /* other work */ if (clock.MonotonicMs() >= creds.next_due_ms()) o = creds.Poll(); }
// Ready: pick FindVmByUrl(list, savedVmUrl) ?: FindDefaultVm(list), then VmConnectParams()
//        -> (vm_id, that VM's own token) for the /v1/noise upgrade (noise host: NoiseHostAllowed()).
// Revoked: credentials erased -> show "pair again". Refused/BackingOff: keep the pair, wait.
// StoreFailed: the old pair is still stored and in use; retry later.
```

When the Noise upgrade comes back with an auth rejection, call
`BeginEnsure(/*rejected=*/true, /*allowStale=*/false)`, as `app.c` does after
`ws_auth_failed`. For pairing, store the tokens the app provisions through your store. If the
app sent no refresh token, the next `BeginEnsure` mints a pair from the access token.

The semantics are kept exactly from the ESP32 code:
- **Retries**: at most 4 attempts, at 500 ms, 1 s and 2 s, only for status 0, 408, 429 and
  5xx. 401, 403, other 4xx and 3xx are never retried.
- **401 vs 403**: on `fetch_vms`, 401 and 403 both mean "refresh first". On mint and refresh,
  401 is a revocation and 403 is a refusal: the pair is kept and the backoff doubles,
  1 → 2 → 4 → 8 → 16 → 30 min.
- **Refresh legs**: the access-token leg runs first. It is skipped when that token was just
  refused, so a refused access token is never re-presented. The leg using
  `Bearer hatch_refresh:<after the last ':'>` runs only after a 401 on the access leg.
- **Second refusal**: if `fetch_vms` is refused again right after a refresh, that is a backoff,
  not a revocation (the API can mint dead tokens).
- **Expiry**: the wall clock plus `expires_in` if the clock is set, else the response `Date`
  plus `expires_in`, else 0. A minted pair stores no expiry.
- **Periodic refresh**: after 30 days of uptime, counting the attempt rather than the success.

## Registration

`BuildRegisterJson()` builds the `link.register` JSON in `noise_control.cpp`'s key order:
- `device_family` is always `"gadget"` and `is_wakeup_supported` is always false.
- `model_id` is `muse-gadget-arduino-giga-r1`, `metadata.model_name` is
  `Arduino GIGA R1 WiFi`, and `platform` is `"arduino"`. You can override them if they pass
  `protocols/DEVICE.md`'s rules.
- The request id is a UUID in `make_uuid`'s format, from 16 CSPRNG bytes you supply. The
  output is at most 8,192 bytes.

You pass the commands this build really implements. `device.guide` is required, and
`kDeviceGuideCommand` / `kDeviceHealthCommand` carry the SDK's descriptions. The health
description drops "and tunnel", because there is no tunnel here.

The builder refuses these, rather than advertise them:
- audio, voice, mic, speaker and call commands;
- camera and wake-word commands;
- OTA and firmware commands;
- tunnel commands, `net.*` and `device.discover`;
- duplicate commands and malformed names or parameters.

An SSID with a control byte is left out, as on the ESP32.

`ParseRegisterReply()` follows the ESP32's rules:
- An `error` that isn't null or false means the registration was rejected.
- It counts as registered only for `type:"res"` with `result.status:"registered"` and no
  `error` key at all.

`BuildResultJson()` builds `{"method":"link.result","id","ok","payload","error"}`, and
`kHeartbeatJson` is the heartbeat message. Send them with `LinkCore::SendControlMessage()`.

Not here: BLE pairing (`portable/mg_link_setup`), TLS, the store's flash format, and the
avatar route on main (`noise_ctrl_req_open_gadget_api`), which goes through
`LinkCore::OpenRequest(ServiceType::Gadget, ...)`.

## Build and test (host only)

```sh
cmake -S arduino-giga/tests/account -B build-acct -G Ninja && cmake --build build-acct
ctest --test-dir build-acct --output-on-failure        # or ./build-acct/giga_account_tests
# -DGIGA_SANITIZE=ON (ASan+UBSan; on this devserver with the platform010 clang), -DGIGA_M32=ON (32-bit)
```

There are 46 tests. They cover:
- JSON shape, strictness and allocation failure;
- the HTTP `Date` rules and the server allowlists;
- `fetch_vms`: absent default, empty list, more than 8 VMs, skipped and overlong entries,
  error bodies, trailing bytes, oversize input;
- token pairs: `expires_in` bounds and the `Date` bound;
- request shapes and bodies, retry timing driven by `Poll()`, non-retryable statuses,
  truncated bodies and redirects;
- mint 401 vs 403, both refresh legs, and the skipped leg;
- storage failure (old set and K preserved), a superseded pair kept, revocation that erases
  only its own pair, the refusal backoff up to its cap, mint without a refresh token, and
  fetch with one refresh;
- registration shape and limits, forbidden capabilities, allocation-failure sweeps, the
  register reply, and the result and heartbeat messages.

A counting allocator checks every test for cJSON leaks. None of this has been built with the
Arduino Mbed GCC 7 for the Cortex-M7, and nothing has been sent to a real server.
