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

# Product integration

An enclosing ESP-IDF project can add its own control commands without copying
any SDK application or updater code. Set these **before** including
`esp32/cmake/project.cmake` and calling `project()`:

```cmake
set(PRODUCT_CONTROL_COMPONENT my_product_control)
set(PRODUCT_CONTROL_EXTENSION_HEADER product_control_extension.h)
set(PRODUCT_CONTROL_EXTENSION_IMPL product_control_extension.inc)
include(path/to/sdk/esp32/cmake/project.cmake)
project(my_product)
```

The SDK exports the selection as IDF build properties, including to IDF's
separate early requirements expansion. All three values must be set together,
or all absent. The component must be one external component name (not `main`);
it exports the include files through `INCLUDE_DIRS`. Neither file is discovered
implicitly. A command-only component can use
`idf_component_register(INCLUDE_DIRS "integration")` without any source files.
Its implementation is compiled once, as part of the shared control session.

## Device-key authentication

`CONFIG_HOMEHUB_DEVICE_KEY_AUTH` (off by default) lets setup bind a key the VM
issues and authenticates the control and Muse sessions with it; the build then
advertises `device_key_auth` in `device_info` so the phone may send one. With it
off the build advertises nothing, ignores device-key fields in setup, and its
sessions use the device tokens alone. A product that uses device keys sets it
in its `sdkconfig.defaults`.

## Device-key attestation

A device key can be bound to a VM that must attest (any `vm_kind` other than
`svm`): the VM's msg2 then carries evidence that has to be checked before the
device trusts the session. The SDK carries that evidence but has no verifier of
its own. A product that supports such VMs names a verifier component:

```cmake
set(DEVICE_KEY_ATTESTATION_COMPONENT my_attestation)
```

The component implements two functions from
`components/noise_device_key_auth/include/noise_device_key_attestation.h`:
`noise_device_key_attestation_verify_until()`, which checks the evidence bound
to the VM's static key and the handshake's client nonce at a trusted time,
polling the deadline callback between expensive steps and failing closed; and
`noise_device_key_attestation_capability()`, the name of the boolean setup
capability that tells the phone this build can bind to such a VM. Firmware runs
the verifier on a short-lived worker task (`NOISE_DEVICE_KEY_ATTESTATION_STACK`
overrides its stack size). The component requires `noise_device_key_auth` for
the header; the SDK compiles the worker and defines
`NOISE_DEVICE_KEY_ATTESTATION=1` for every component that uses it.

A verifier needs `CONFIG_HOMEHUB_DEVICE_KEY_AUTH=y`; the build fails otherwise.
Without a verifier, a binding whose VM must attest fails closed: setup answers
`error_attestation_unsupported` and a stored binding is never dialled. Device
keys for standard VMs work the same either way.

## One shared OTA engine

Every product compiles the SDK's `main/ota.c` and uses `main/ota.h`. Products must
not copy or replace the updater. The private control extension only supplies
its remote command's registration and dispatch, calling the shared OTA API.

Adding control commands does not change public partitions, OTA enablement, BLE
protocol or setup policy. Products select `CONFIG_HOMEHUB_OTA_ENABLED` through
their own configuration; public profiles keep their existing defaults. BLE
parsing, application callbacks, boot validation, rollback, verification records,
and reports remain shared. In particular:

- A setup OTA round stores Wi-Fi only. Pairing again on the new image commits a
  pending image before writing the device-key binding or tokens.
- Direct BLE updates carry the originating confirmed pairing generation through
  the queued worker and the application callback. The application rechecks it
  after taking the setup/reset operation gate; stale work cannot start an update
  or mutate a replacement client's UI.
- Once an update starts, the shared callback owns that gate. Failure or skip
  releases it, even if the phone has disconnected; success holds it until reboot.
  The setup-time OTA path follows the same ownership transfer. Rollback cannot
  run in the middle of an update or credential persistence.
- `ota_start` copies its URL before returning and reports **exactly one terminal
  callback**, including synchronous allocation/task-creation failure. The
  callback is not for progress: no more installation work follows failure/skip.
  It may release the caller's gate immediately.
- The shared engine records the target-partition address + ELF SHA-256 before
  changing the boot partition and retains the narrow ESP-Mosaico Vibe Mode
  exception.

## Product control commands

The header is included after SDK headers and before command builders. Declare a
registration function and define `PRODUCT_CONTROL_REGISTER_COMMANDS` to it:

```cpp
static void product_register_commands(cJSON *commands);
#define PRODUCT_CONTROL_REGISTER_COMMANDS product_register_commands
```

The implementation is included after `queue_result` and the JSON builders. It
can call `add_command`, `string_param`, and `queue_result`. Define
`PRODUCT_CONTROL_INVOKE` to a function of this shape:

```cpp
static bool product_invoke(const char *command, cJSON *params,
                          noise_ctrl_session_generation_t generation,
                          const char *request_id);
#define PRODUCT_CONTROL_INVOKE product_invoke
```

Return false for unrelated commands so normal SDK dispatch continues. Return
true only when the hook owns the reply. Input pointers are borrowed until this
function returns: asynchronous work must copy everything it keeps, including
the request ID, and retain the original generation. `queue_result` owns the
result tree; the shared sender drops results from stale sessions. Do not block
the session task, duplicate core command names, or exceed the 8 KiB registration
limit. Ordinary public SDK builds still do not advertise or dispatch remote
`device.ota`; that is a product command, not a side effect of enabling BLE OTA.

An extension only adds commands. It doesn't replace `main/ota.c` or change
partitions, OTA defaults, the BLE protocol or setup.

An updater command must call
`app_start_remote_ota(url, force, callback, user)` from `app.h`, **not** `ota_start`
directly. It reserves the same operation gate as BLE/setup/reset/rollback.
False means busy: no callback, no ownership transfer; return a busy result and
free the request context. True means admitted: the callback runs exactly once
and may already have run inline and freed the context, so do not touch it again.
The bridge forwards the callback while holding the gate (a reentrant update is
busy), releases it after failure/skip, and retains it through reboot on success.
There is no additional updater or private locking state machine. Authentication
and generation-bound remote replies remain the product command's responsibility.
With `CONFIG_HOMEHUB_OTA_BOOT` (off by default) the update instead runs in a
boot of its own: the callback gets `OTA_RESULT_RESTARTING`, the device restarts
holding the gate, and the next boot runs the update before the control session,
BLE or the tunnel take memory; one that does not install is reported to the next
request (`main/ota.h`).

## Product crash-report component

A product can supply its own implementation of `main/error_report.h` (the
`link.error_report` crash summary) in place of the SDK's `main/error_report.c`.
Set this before including `esp32/cmake/project.cmake`, as above:

```cmake
set(PRODUCT_ERROR_REPORT_COMPONENT my_error_report)
```

It must be one external component name (not `main`). `main` then requires that
component and does not compile `error_report.c`. The component defines every
function in the header and `muse_crashrec_panic_hook()`, which
`components/muse_restart`'s panic wrapper calls after its own crash record; it
adds no `--wrap=esp_panic_handler` of its own. The hook can sit in any of the
component's files: with `CONFIG_HOMEHUB_ERROR_REPORT` on there is no default
for it, so an image without one fails to link. The component reads the header
through a private include directory and must not require `main`.
`CONFIG_HOMEHUB_ERROR_REPORT` still gates the calls in `main`, so the component
compiles its sources only when that option is on. The message must follow
`../protocols/ERROR_REPORT.md`, including "What it must never carry".

The retained record then links from the component's library, not from just
before `ota.c` in `main`'s, so its address can differ from an SDK build's. A
product switching implementations checks the record's address in the map file:
an image that an OTA or rollback moves to reads the record where the last one
wrote it.

Left unset, which is the default, the SDK's implementation is used and nothing
changes.

## Registration family

The SDK registers `device_family` `"gadget"` in `link.register`. A product
that embeds it and registers as another family (one reserved for Muse's own
devices, `../../protocols/README.md` Node family) defines `MUSE_DEVICE_FAMILY`
for `main`, for example from a component `main` requires:

```cmake
target_compile_definitions(${COMPONENT_LIB} INTERFACE MUSE_DEVICE_FAMILY="<family>")
```

`model_id` stays the board's `CONFIG_MUSE_DEVICE_MODEL_ID` either way.

## Node id prefix

Every build of the SDK offers node ids `gadget-XXXXXX` at setup
(`main/identity.c`). Firmware for a product whose devices hold Muse's Home
Link device token offers `homelink-XXXXXX` instead: it defines
`MUSE_NODE_ID_PREFIX` for `main`, as it defines `MUSE_DEVICE_FAMILY`:

```cmake
target_compile_definitions(${COMPONENT_LIB} INTERFACE MUSE_NODE_ID_PREFIX="homelink")
```

It is a product identity, not a setting: community builds never set it.
Setup stores the id it offered with the device tokens, and a device keeps a
stored id until it is set up again. Credentials stored without one (firmware
before ids were stored, which offered `homelink-XXXXXX`) are kept only by a
build whose prefix is `homelink`; any other build unpairs the device at boot,
as an unpair does, and it is set up again (`identity_unstored_id_usable()`).
A product moving to this SDK from firmware that stored no id must define the
prefix in the same update, or its devices are unpaired on that update.
`test_link_node_id.py` checks the ids; `test_link_token_refusal.py` and
`test_link_gadget_setup.py` the boot's unpair.

## Firmware version

The SDK's own builds take their version from `esp32/version.txt` and the SDK's
commit (`cmake/version.cmake`). A product with a `version.txt` of its own beside
its top-level `CMakeLists.txt` keeps that version: the SDK leaves `PROJECT_VER`
to ESP-IDF, which reads the file. `-DPROJECT_VER=...` still overrides both.

## LVGL

The UI's LVGL is the `lvgl/lvgl` component that `components/muse/idf_component.yml`
pins (`lvgl__lvgl` in ESP-IDF). The build compiles fixed copies of two of its
files (`cmake/lvgl_transform_fix.cmake`, `cmake/lvgl_draw_buf_fix.cmake`) into
that component only, so it stops if a product brings LVGL in a component of
another name, alone or beside it (`cmake/lvgl_component.cmake` looks for LVGL's
sources at the top of each component and one directory below), or if any other
target compiles LVGL's library sources. Don't link a prebuilt LVGL, or add
LVGL's sources through a generator expression: neither fix would reach it, and
the check can't see it.

The fixed `lv_draw_buf.c` refuses buffers its 16-bit header can't describe, and
an image whose `data_size` doesn't cover all of it (an indexed palette, an
RGB565A8 alpha plane): give an RGB565A8 canvas a buffer from
`lv_draw_buf_create()` with `lv_canvas_set_draw_buf()` (one set with
`lv_canvas_set_buffer()` isn't drawn), and declare an image's whole data.
`lv_snapshot_take_to_buf()`, partial display buffers of any size or stride and
buffers laid out for a display turned a quarter work as before, keeping the
stride they're given (the build fixes `lv_snapshot.c` and `lv_display.c` for
them), and a display handed buffers it can't take keeps its own.

## Transport compatibility

Device control, tunnel (including in-place batches/resets), and agent identity use
`ServiceType::Gadget`: `/api/gadget/control`, `/api/gadget/tunnel`, and
`/api/gadget/me` (`result.muse_name`). There is no legacy daemon-route fallback
over Wi-Fi; a BLE-only gadget's device session, through the phone's relay,
opens it on the Gadget API too, and falls back to the daemon's `POST
/link-control` for the connection when the phone relays only the daemon's
service (`noise_ctrl_gadget_api_relayed()` turns false).
A refused control stream reconnects normally; a refused identity fetch only
leaves the name unknown. Extra `noise_ctrl_req_*` requests target
`ServiceType::Daemon`, except `noise_ctrl_req_open_gadget_api()` and
`noise_ctrl_req_open_gadget_api_hdr()` (avatar sync), which target
`ServiceType::Gadget`.

## Focused host checks

`test_product_hooks.py` checks complete control-component selection, the
single shared updater source, public/product registration and dispatch, and
that a crash-report component replaces the built-in source.
`test_link_error_report.py` runs the crash-report harness against the source
named in `LinkErrorReportHarnessTest.IMPLEMENTATION`; a product subclasses it
to hold its own component to the same contract.
`test_ble_ota.py` exercises queued/stale requests,
operation-gate contention and lifetime, synchronous failures, delayed results,
and success-through-reboot. `test_setup_ota_round.py` preserves the Wi-Fi-only
and commit-before-credentials checks; `test_link_ota.py` covers updater and boot
verification records/Mosaico. `test_gadget_transport.py` runs the real session
and codec on the three routes; the existing tunnel and daemon-request suites
cover their separate traffic and failure handling. `test_minimal_profile.py`
covers console selection and service-frame bounds with daemon requests on and
off. Compiled harnesses take their flags from `tests/host_sanitizers.py`:
ASan/UBSan by default, and `HOST_SANITIZERS` can explicitly select or disable
them.
