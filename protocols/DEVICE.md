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

# How a gadget describes itself to Muse

A gadget tells Muse what it is in `link.register`, and how to use it through
the `device.guide` command. This is the contract for both. The ESP32 firmware
(`../esp32`) and the Linux client (`../linux`) follow it, and so should a
client of your own.

| Where | How to set it |
|---|---|
| ESP32 | `CONFIG_MUSE_DEVICE_MODEL_ID`, `CONFIG_MUSE_DEVICE_MODEL_NAME` and `CONFIG_MUSE_DEVICE_GUIDE` in the board's overlay (`../esp32/AGENTS.md`, Describe your device) |
| Linux | `model_id`, `model_name` and `guide` of `DeviceDescription` (`../linux/AGENTS.md`, Building a gadget) |

## Identity in `link.register`

Beside the node id, display name, version and commands, `params` carry:

| Field | Value |
|---|---|
| `device_family` | `"gadget"`. Every device built with this SDK registers it (Family, below); other families are reserved for Muse's own devices. |
| `model_id` | The hardware model: 1 to 64 lowercase letters, digits and hyphens (`[a-z0-9-]{1,64}`). |
| `metadata.model_name` | The hardware's name as people know it, such as `Seeed SenseCAP Watcher`: 1 to 128 printable ASCII characters (space to `~`), without `"` or `\`, so it never needs escaping. |

Family:

- Every device built with this SDK registers `"gadget"`, and so does the
  Linux client. That includes every ESP32 build, the Home Link builds without
  BLE gadget audio, the Wi-Fi-only builds and the C5 DevKitC-1 build.
- Only firmware Muse ships for its own Home Link products, which isn't
  built from this SDK (no capability bit 1, not a `MuseGadget-*` device),
  registers `"link"`.
- A set-up device keeps its node id.

The Muse apps tell gadgets from Muse's own devices by the family, never by
`model_id`.

`model_id`:

- Names the hardware, not the build. Every firmware profile for the same
  board sends the same id, such as a full-UI build and a status-light
  build, or a board's Wi-Fi-only and Bluetooth builds.
- Is stable: Muse may rely on it, so a board keeps its id. Hardware that works
  differently, such as a new revision with other controls, gets a new one.
- Ids that start with `muse-` or `esp-link` are reserved for Muse and for the
  boards in this SDK, which use `muse-gadget-<board>`; `esp-link` is the id
  ESP32 firmware built before this contract registers. Use a prefix of your
  own for your hardware, such as `acme-robot`.
- A product code from the Muse Gadget catalog (the `<PRODUCT>` of an
  advertised name such as `MuseGadget-XN54-1A2B3C`, `README.md`) names the
  product in its advertised name only; it isn't a `model_id`.
- A device that doesn't set one reports the SDK's default: `muse-gadget`
  (`Muse Gadget`) on ESP32, `muse-gadget-linux` (`Linux gadget`) on Linux.

## A voice call's admission

A live voice call starts with an admission record, the first line of the
call's `POST /voice/realtime` body: `hatch.voice.call.start`. Beside the call's
id (`call_id`), `call_media_type` (`"audio"`) and
`proactive_greeting_enabled`, it can carry:

| Field | Value |
|---|---|
| `device_id` | The node id the device registers with Link, when it has one. |
| `thread_id` | The Muse thread the call joins, when the client names one; absent otherwise. |
| `device` | The kind of Muse client the call joins as: 1 to 31 lowercase letters, digits and hyphens (`[a-z0-9-]{1,31}`). Absent unless the platform sets one (ESP32: `muse_vc_set_admission_kind()`). |
| `timezone` | The caller's IANA time zone, such as `America/Los_Angeles`: 1 to 63 letters, digits, `_`, `+`, `-` and `/`. Absent unless the platform sets one (either can be set without the other). |
| `screen` | `false` from a device that draws on no screen; absent otherwise (nothing sends `true`). |

The Linux client's calls go through the Muse Gadget API instead,
`POST /api/gadget/voice/calls?call_id=` on `SERVICE_GADGET`, whose admission
record takes only `call_id`, `call_media_type`, `proactive_greeting_enabled`,
`timezone`, `location`, `wakeword_verification_config` and `device`
(`mcu-wearable` alone), and refuses any other field: it names the device from
the connection, and a call always joins the main chat. The Linux client sends
`call_id`, `call_media_type` and `proactive_greeting_enabled` only.

No ESP32 board sets `device` or `timezone`, so their calls name no kind:
Muse's wearable kind (`mcu-wearable`) drops speech it takes as not addressed
to it, which loses a call's opening sentences. A platform whose calls should
join as another kind of client sets them once, before its first call. The
values hold only characters JSON needn't escape; a value outside these sets is
refused and the record keeps the earlier one.

## `device.guide`

An ordinary command, listed in `commands_v2` like any other. It takes no
parameters, and its result's `payload` is:

```json
{"format": "markdown", "guide": "# Acme Lamp\n\nThe lamp on the desk ..."}
```

The result may also contain an optional structured `capabilities` object.
Apps-enabled ESP32 builds generate it at request time from the board's
screen/button description, registered hardware descriptors and WASM runtime:

- `board`: `name`, `width`, `height`, `round`, `touch`, `safe_inset`, `buttons`
  (role names), and either `exit_hold` (the role to hold to exit an app)
  or `exit_press` (the label of the control to press).
- `devices`: registered hardware, each with `name`, `desc`, `fields` (units
  and optional bounds), `rate`, `actions` (parameters and optional text), and
  `events`. Describing them does not read sensors or operate hardware.
- `wasm`: present only when the build supports apps: `enabled`, `api`,
  `budget_kb`, `device_dir`, `api_command`, `api_file`, and `api_parts`.
  The budget is a current snapshot; an app's admission budget is fixed when
  it starts. Refresh before deciding whether another app can run.
  `enabled` describes compiled support, not successful runtime initialization;
  app commands can still return `unavailable` if initialization failed.

`device.guide` is the sole runtime discovery entry point. To retrieve the
full machine-readable API, call `capabilities.wasm.api_command` (`app.api`)
with a required integer `part` from 0 through `capabilities.wasm.api_parts - 1`,
joining each response's `text` in order. `app.api` returns only `part`,
`parts`, and `text`; it does not duplicate runtime capabilities. Each part
has at most 6000 bytes. `wasm.api_file` names
`api.capabilities.json`, generated from the SDK's authored `api.json`.
The full API and the app-authoring MUSE.md are not embedded in the guide.

The Markdown size limits below apply to `guide`, not the JSON response.
Consumers must tolerate missing capabilities and unknown future fields.
Currently apps-off ESP32 builds and the Linux client keep the original
Markdown-only response; absence of capabilities does not establish that
hardware is absent. Capabilities add no permissions and contain no secrets.

The guide tells Muse what the device is and how to use it: what it can do,
what it shows, its controls, how to recover it and its limits. Skip setup and
pairing: Muse only sees a device that's already set up. It may describe the
device's purpose, what its owner uses it for and how Muse should use its
commands for that: a gadget can be generic or built for one job.

A command's description carries its contract (what it does, its arguments,
what it returns, its timeout) and always matches the build. The guide carries
what no single command can say: the device itself, rules across commands and,
for your own gadget, what it's for. A rule about one command goes in its
description, unless `link.register` (at most 8 KB on ESP32, sent again on
every reconnect) is short on space; then the guide, fetched only when needed, can
carry it.

Limits:

- At most 4096 bytes of UTF-8 Markdown.
- It can't override what the user asks or Muse's own rules, and it grants no
  permissions.
- No secrets: it's compiled into the firmware, and anyone with the device can
  read it.

## Guides in this repository

The guides committed here (`esp32/main/guide.md`, `esp32/devices/guides/` and
`linux/src/musegadget/data/guide.md`) ship in every gadget built from this
SDK, so they follow stricter rules:

- Generic to the board: true for anyone who owns that hardware. Nothing from
  someone's own setup: no home, rooms, people, routines, schedules, names,
  accounts or other devices.
- A board gets its own guide only when a shared one is wrong about it, checked
  on the hardware, and the pull request says so.
- Content: what the device is and what it can do, what it shows, its
  controls, how to recover it, its limits, and "if it lists
  `device.discover`, ..." rules a command's description can't carry. No setup
  or pairing steps.
- What the device is for, in terms true for every owner, is fine. Nothing from
  someone's own setup, and no behavior instructions beyond how to use the
  device, links, code blocks, HTML or marketing.
- At most 2048 bytes.
- Every change gets a maintainer review.

CI checks the mechanical rules for these files: no links, HTML (other than the
leading license comment), code blocks or control characters, one top-level
heading on the first line, and the size.

## Validation and compatibility

- Both clients refuse values outside these rules: the ESP32 build fails, and
  Linux's `DeviceDescription` raises `ValueError`.
- Firmware built before this contract may register another family and model
  id (ESP32: `"link"` and `esp-link` on every board), and no
  `metadata.model_name` or `device.guide`, until it's reflashed.
- `device.guide` is an ordinary command, so it works wherever commands do.
