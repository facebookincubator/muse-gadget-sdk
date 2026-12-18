---
name: gadget-xiaomi-mijia-cloud-devices
description: >-
  Read status and control the user's Xiaomi Mijia (Mi Home) devices through the Mijia cloud with
  the muse-mijia CLI: QR-code login scanned in the Mi Home app, device and room listing, MIoT spec
  lookup, property read and write with readback, device actions and scenes. Cloud only; needs a
  Linux host with internet access and devices on the Mi Home mainland China server. Changes Muse
  makes without asking are capped over 30 minutes (power once, AC temperature 1 degree, fan level
  1 step); anything more, risky device types and scenes need the user's yes. Locks are
  status-only.
---

# Xiaomi Mijia Cloud Devices

Use this skill when the user asks to query or control devices in their Mi Home (米家) app account.
Devices are reached through the Mijia cloud, so no local tokens or same-network access are needed.
For Roborock vacuums with local credentials, prefer
[Roborock vacuums](../gadget-roborock-vacuums/SKILL.md).

## Prerequisites

Read and follow the Home Link networking and safety rules in `~/docs/devices/home_link.md`.

- A Linux host (a Linux Home Link or another machine Muse can run commands on) with Python 3.10
  or later and its `venv` module (`python3-venv` on Debian and Raspberry Pi OS). An ESP32 Home
  Link cannot run it.
- Ask the user before installing. Install once, pinned to the reviewed revision (v0.1.2 plus its
  `cli.py` fixes):

  ```sh
  python3 -m venv ~/.local/share/muse-mijia
  ~/.local/share/muse-mijia/bin/pip install 'mijiaAPI==5.0.0' \
    'muse-mijia @ git+https://github.com/2993262905/muse-mijia@d446ede78fd3cf47e37302ecd4fd44ed32cf44b0'
  ```

  Install only this revision; a newer one needs an updated skill. Commands run with a minimal
  `PATH`, so always call `~/.local/share/muse-mijia/bin/muse-mijia`; the examples below shorten
  it to `muse-mijia`.
- Every command prints one JSON object. Read `ok`, `error` and `message`; exit code `1` means the
  command did not succeed.
- The login is a full Xiaomi account session, stored in `~/.config/muse-mijia/auth.json` with
  mode 0600. Never print, copy, search or upload it, and never ask the user for a Xiaomi password
  or SMS code. `muse-mijia logout` deletes it from this host only; the session stays valid until
  the user signs this device out of their Xiaomi account.

## Login

1. `muse-mijia login status`. If `logged_in`, skip to Workflow.
2. `muse-mijia login start` returns `qr_image_url`. Show that image to the user (download it and
   send it, or give the link) and ask them to scan it in the Mi Home app, signed in to the
   account whose devices they want controlled.
3. `muse-mijia login wait` makes one long-poll request that returns as soon as the code is scanned,
   or after about two minutes, so run it with a command timeout of at least 150 seconds
   (`timeout_ms` 150000). `waiting` means not scanned yet: run it again. `expired` means start
   over at step 2. `logged_in` means done.
4. On `login_expired` from any later command, repeat the login. Do not retry the command first.

## Workflow

1. `muse-mijia devices` lists every device with `did`, `name`, `type`, `room`, `home`, `online`
   and `risk`. Match the user's words against `type` and `room` first, then `name`. With several
   candidates, list them with their rooms and ask. Use `did` in every later command.
2. `muse-mijia spec <did>` lists properties (`name`, `type`, `rw`, `range` as `[min, max, step]`,
   `value-list`) and actions. Use only names from this output.
3. `muse-mijia get <did> [prop ...]` reads current values. `online: false` means report the
   device as offline and command nothing.
4. `muse-mijia set <did> <prop> <value>` validates the value against the spec, writes it, waits
   1.5 seconds and reads it back. For relative asks ("a bit brighter"), read the current value,
   move by 10% of the range or by the stated amount, clamp to the range and round to the step.
5. `muse-mijia action <did> <action> [--params '<json list>']` runs a spec action.
6. `muse-mijia scenes` lists scenes; `muse-mijia scene <scene_id>` asks to run one.

## Change Limits and Confirmation

The CLI enforces how far Muse may change a device on its own. `muse-mijia limits` prints the
active rules. Defaults, per device type and property:

- `once`: power (`on`, `toggle`) may change once on its own. Another change to the same device's
  power within 30 minutes needs the user's yes.
- `step`: a number may move at most this far from where it was before Muse first touched it in
  the last 30 minutes, added up across commands. Air conditioner temperature 1 degree and fan
  level 1 step; fan, purifier fan level 1 step; light brightness 20; humidity 10; volume 10.
- `ask`: every change needs the user's yes. This covers AC mode, any property or action not
  listed, actions with parameters, every scene, and every command on a `risk: confirm` device
  (sockets, switches, heaters, water heaters, cookers, kettles, ovens, valves, irrigation,
  window and garage openers, pet feeders, fridges, and unknown types).

When a command needs a yes it changes nothing and returns `confirm_required` with a `summary`
and a `confirm_code`:

1. Tell the user the `summary`, the `reason` and, for an action, the parameters you passed, and
   ask.
2. Only after they say yes to that change, run `muse-mijia confirm <confirm_code>`. The code runs
   exactly that change, works once and expires after 5 minutes. Three wrong codes in a row cancel
   every pending change.
3. If they say no, or change the value, do not run the code. Start a new `set` with their value.

Never run `confirm` without the user's yes for that code, never split one change into several
smaller ones to stay under a limit, and never edit `~/.config/muse-mijia/policy.json` or
`state.json`. The user changes the limits; every change and confirmation is logged to
`~/.config/muse-mijia/audit.log`. The confirm code keeps Muse within these limits on its own;
Muse can read it, so it does not protect against a misused session.

## Verify the Result

- `set` reports `verified: true` only when the readback matches. A value that already matched
  returns `changed: false`, which is a success.
- `verified: false` with a note means the property is write-only or the command was an action:
  report it as accepted but unconfirmed, and read a related property with `get` when one exists.
- `set_failed` or `action_failed` means the cloud refused the change: say the device did not
  change. `verified: false` with a different `after` means the write was sent but the readback
  did not match: report it as not confirmed and read it again with `get` after a few seconds.
  Never repeat the write.

## Limits

- Locks (`risk: status_only`) only report whether they are locked: `get <did>` returns
  `door-state` and its label (Locked, Unlocked, Door Was Ajar). Any change, action, history or
  other property returns `status_only` or `unknown_property`. Never try to lock or unlock.
  Many Bluetooth locks do not report state to the cloud; if the value is null, say so.
- Safes, cameras and doorbells are blocked (`blocked_type`). Point the user to the Mi Home app.
- A scene runs whatever the user saved in it in Mi Home, including devices this skill otherwise
  refuses. Run one only when the user asked for that scene.
- No pairing, firmware updates, device removal, automations editing or sharing changes.
- mijiaAPI 5.0 talks only to the Mi Home mainland China server (`api.mijia.tech`). Devices on
  another Mi Home server region do not appear; an empty device list on such an account means it
  is not supported.
- Mijia cloud access uses an unofficial API that Xiaomi can change. When calls start failing
  across all devices, log in again before anything else.
- Run commands one at a time, with a short pause between writes.
- These are the user's own account devices; never use another person's login.

## Sources

- [muse-mijia](https://github.com/2993262905/muse-mijia), the CLI this skill drives (v0.1.2 plus
  fixes, commit `d446ede`).
- [mijia-api](https://github.com/Do1e/mijia-api), the Mijia cloud client it builds on.
- [MIoT spec](https://miot-spec.org/), the device specification source.
