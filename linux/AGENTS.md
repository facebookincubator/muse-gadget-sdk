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

# AGENTS.md

How to work on this Linux client, test it, and deploy it to a device. See
`README.md` for a shorter human overview.

## What this is

A Python package (`musegadget`) that makes any Linux computer into a Muse
Gadget. It pairs with the Muse phone app over BLE, then holds an encrypted
Noise session to the user's Muse VM and runs the commands Muse sends it. It is
the Linux counterpart of the ESP32 firmware in `../esp32` and speaks the same
pairing and control protocols, so the same app pairs either.

| Module | Role |
|---|---|
| `cli.py` | `musegadget pair`, `run`, `send-user-msg`, `chat`, `voice-call`, `info`, `unpair`, `doctor` |
| `pair.py` | `pair()`: opens BLE setup, checks and saves the pairing, prints nothing |
| `pairing.py` | Community pairing v5: P-256 ECDH, HKDF-SHA256, AES-256-GCM, `confirm_app` |
| `ble_framing.py` | Chunked BLE framing (`0xFE`, index, total, payload) |
| `ble_setup.py` | Setup commands behind the GATT characteristics (no BlueZ dependency) |
| `ble_server.py` | BlueZ GATT peripheral and advertisement over D-Bus (GLib loop) |
| `ble_macos.py` | The same on macOS, through the CoreBluetooth helper app `data/ble_helper.swift` over a Unix socket |
| `identity.py` | Persistent identity: the pairing's node id (`gadget-xxxxxx`), `MuseGadgetXXXXXX` BLE name (`MG-mac` on a Mac) |
| `muse_api.py` | `fetch_vms` and device token refresh |
| `server_hosts.py` | The only server hosts pairing may name: the Muse app's `api_url`, `api_url_v2` and `noise_host` |
| `tls.py` | The TLS context for every HTTPS and WSS connection: the system trust store, refused while it has a compromised root CA (a retired one only logs a warning) |
| `link_client.py` | One session: `/v1/noise` upgrade, Noise XX, `/api/gadget/control`, `/chat/stream`, `/chat/subscribe`, TTS streams |
| `streaming.py` | Bounded duplex request bodies, response chunks and NDJSON parsing |
| `voice_call.py`, `voice_audio.py`, `voice_gate.py` | MCU realtime voice lifecycle, WAV input/output and optional live audio, reply-audio fencing after an interruption |
| `video_call.py`, `voice_video.py`, `rtc/` | Video calls: JOIN over Noise, SRTP media (ICE-lite over UDP/TCP, Opus, H.264), H.264 outputs |
| `wakeword.py`, `wakeword_input.py`, `wakeword_check.py` | Optional Hey Muse detector (the native library from `wakeword/`), wake-word admission in front of a voice call, local check |
| `service.py` | `musegadget run`: reconnect loop, token rotation, local socket |
| `reaper.py` | Reaps orphaned child processes when the service runs as PID 1 |
| `error_report.py` | Notes how `musegadget run` ended and reports a crash to Muse on the next registration |
| `terminal_chat.py`, `terminal_chat_ui.py` | Interactive terminal chat over the service socket, curses UI and plain-text fallback |
| `muse_turn.py` | Follows one request through Muse's chat events to its replies |
| `executor.py`, `fileops.py` | The commands Muse can run, as the service's account |
| `commands.py` | The owner's own commands, from `/etc/musegadget/commands.d/*.json` |
| `device_guide.py` | `device.guide`'s spec and the Linux client's own guide |
| `config.py` | Device state: the state directory, its JSON files, and the SDK token in a credential store |
| `doctor.py`, `network.py` | `musegadget doctor`'s read-only checks, connectivity checks during setup |
| `noise/` | Noise XX handshake, framing and service envelopes |
| `data/` | The systemd user unit, the hash-pinned `requirements.lock` (and `requirements-macos.lock`), the macOS Bluetooth helper `ble_helper.swift` and the default `guide.md`, shipped in the package |

## Prerequisites

- Python 3.9 or later. The package supports Debian 11 / Raspberry Pi OS
  Bullseye (Python 3.9, cryptography 3.3.2) and later, and Ubuntu 22.04 and
  later.
- [uv](https://docs.astral.sh/uv/) for tests and builds.
- For a real device: BlueZ, and `python3-dbus` and `python3-gi` from apt.
  These have no Linux wheels, so the venv must use the system interpreter
  with `--system-site-packages`. Don't point it at a uv-managed Python.

## Tests

Run these commands from `linux/`. The tests need no Bluetooth, device or
external network:

```sh
uv run --no-project --isolated --with pytest --with . python -m pytest -q
```

To check the oldest supported versions, pin them. cryptography 3.3.2 has no
Apple Silicon wheel, so run it under an x86-64 Python on a Mac:

```sh
uv run --no-project --isolated --python cpython-3.9-macos-x86_64 \
  --with pytest --with cryptography==3.3.2 --with websockets==15.0.1 \
  env PYTHONPATH=src python -m pytest -q
```

The pairing tests check against the published fixtures in
`tests/vectors/link_pairing_v5.json`. `tests/test_link_client.py` runs the
client against an in-process fake VM that does a real Noise handshake.

## Deploy to a device

Copy this directory to the device and install from it:

```sh
bash install.sh --from .            # asks before granting access
bash install.sh --from . --yes      # doesn't ask
```

Reinstalling keeps the pairing. It restarts the service, which kills any
command Muse is running at that moment, so check the log for recent `invoke`
lines first.

To install a wheel you built, give it to the installer:

```sh
uv build --wheel
# on the device:
bash install.sh --from musegadget-*.whl --yes   # copy just one wheel
```

It installs in the account that runs it, which must not be root
(`main`): the program, its venv and a pinned, checksum-verified uv in
`~/.local/share/musegadget` (`PREFIX`, `config.LINUX_HOME`), the state in
`state` there, the command link `~/.local/bin/musegadget`, and a systemd user
unit, `~/.config/systemd/user/musegadget.service`. Muse's commands run as that
account, so they can read the device's own credentials: the owner's choice
(removing the device in the Muse app revokes a stolen device token). The
installer uses root (`as_root`, sudo or doas) only for what's missing, each
step checked as the user first and explained before the sudo: system packages
(`install_packages`), BlueZ's service (`enable_bluez`), its ExchangeMTU and
battery plugin (`system_edit`, which runs each Python edit as the user to see
whether the file needs it, as root when only root can read it, then as root to
make it), lingering where logind
refuses it (`start_at_boot`), and moving an earlier root install
(`migrate_root_install`). BlueZ's D-Bus policy lets any account register a
GATT service and advertisement (every supported distro's `bluetooth.conf`
allows `send_destination="org.bluez"` in its default context), so there's no
group to join. Without systemd (OpenRC, dinit) there's no service: the summary
says how to start musegadget, and gives an `@reboot` crontab line.

The unit starts only on the machine it was installed on (`ConditionHost=`
its `/etc/machine-id`): a home shared by several machines holds one gadget's
pairing, which another machine mustn't start; the installer and `--uninstall`
on another machine sharing the home leave that unit to its machine, as they do
the install itself by `PREFIX/machine-id` (written at install, systemd's or
D-Bus's machine ID), whatever init system runs there. The unit goes where the user manager looks for the user's units
(`locate_unit`, from its `UnitPath`: the first in the home, whose directories
are checked; a manager that looks only outside the home stops the install). A
musegadget unit of the user's own elsewhere (`FragmentPath`) stops it too. A
move claims the device for the receiving account beside the old install
(`/var/lib/musegadget.moved-to`, created at once), so no other account moves
it meanwhile; a token given replaces the old install's rather than moving it. `start_at_boot` asks "Start automatically at boot? [y/N]" (`--yes` keeps no,
`--start-at-boot` says yes; moving a root install, which started at boot, asks
[Y/n] and `--yes` says yes) and turns on lingering
(`loginctl --no-ask-password enable-linger`), which polkit allows a user for
themselves; without polkit, logind refuses, and it takes sudo. Without
lingering, the service stops with the user's last session.

The SDK token: `store_sdk_token` takes it from `MUSEGADGET_SDK_TOKEN` or a
hidden prompt, on a Mac too (never a command line: `--sdk-token` is refused,
as `--run-as` is), and hands it to `config.save_sdk_token()`, which checks it.
`main` checks a `MUSEGADGET_SDK_TOKEN`'s form before anything changes and takes
it out of its environment, so only that step
sees it, not uv, git or a build backend, and drops every other `MUSEGADGET_*`
setting (state, socket, server hosts), which the service doesn't have. The prompt asks three times at most, warning after each token
that isn't valid; Enter alone keeps a valid one saved already. With no valid
token (three replacements that aren't tokens included) the service is still
installed but the install stops before pairing; `--no-pair`, or a device paired
already with no token ever saved, carries on.
`config.save_sdk_token()` keeps it in a
Secret Service keyring when the user's bus has an unlocked one, else with
`systemd-creds --user` (systemd 256 and later; first when the user lingers,
as a login keyring stays locked until a login), else in `state/sdk_token`,
saying so. The keyring counts only on the user's own bus
(`bus` in `XDG_RUNTIME_DIR`, `/run/user/UID`, which the service shares; not a
session's own, as without systemd), the token is read from its default
collection, where it was saved, and systemd-creds that can't encrypt, or a
keyring that asks first, hands over to the next store. A rerun moves a saved token into the best store there is; a keyring
copy it can't remove then (locked) is noted (`sdk_token.keyring-old`), and a
later save or `--purge` removes it (one collection a line: each copy left
behind when the default keyring changed stays noted until it's gone). Only the default state directory touches
the keyring: a copy of it elsewhere drops its marks, never the account's item. A service whose keyring is locked or out of reach
(one that starts at login) logs a warning once and waits for it.

An earlier install ran musegadget as root (`ROOT_*`: `/opt/musegadget`, a
system service on systemd, OpenRC or dinit, `/var/lib/musegadget`); its
service, `/opt/musegadget/venv`, the note a plain `--uninstall` of it leaves
with the state and command account it keeps (`/var/lib/musegadget.run-as`), or
the note of an unfinished move marks one (`root_install`); a service is the
installer's only by its command line (what systemd runs, drop-ins included),
and one that isn't is never stopped or removed, nor the old venv it runs from.
A `/var/lib/musegadget` alone (an older installer's plain `--uninstall`) is
only offered: the summary says to `sudo touch /var/lib/musegadget.run-as` to
move its device. A user unit at the unit's path that isn't the installer's
(`our_unit`) stops the install before anything changes, and `--uninstall`
leaves it. Root's commands run with the usual umask, not the installer's 077. The user manager is checked before anything changes.
`confirm_migration` asks, refuses a service that runs a command of its own (the
command guard) or keeps its state elsewhere, sends an OpenRC or dinit one
through `--uninstall` first (which keeps its state, moved by the next run), and
says when the service has settings of the administrator's
or Muse's commands change account (what systemd runs, drop-ins included;
`--yes` refuses either); `migrate_root_install` stops its service first (two
services would rotate the same device token) and goes on only once no old
`musegadget run` is left, copies `identity.json` and `pairing.json` into new
files in the user's state, each checked with `cmp` before it takes its name
(a different one of the user's stops the move, leaving both) and moves the SDK
token into the store; `retire_root_install` removes the old install only once
the new service is in place, leaving any file in its
state it didn't write (an old command guard ledger) and an administrator's
drop-ins beside its proxy files; `load_saved_proxy` reads
the proxy its service kept. `use_proxy` exports the proxy for the installer's
own steps that run as the user (curl, uv, git, pairing); `as_root` hands it
to sudo. `--uninstall` removes the
user's install with no sudo (an old root install's with sudo, once no old
`musegadget run` is left, keeping its state and saved proxy for a later move
unless `--purge`), keeping `state` unless `--purge`, which also
deletes the token from its store (`config.delete_sdk_token()`); it leaves
lingering and the BlueZ settings, and removes a leftover root install with
sudo.

Every directory from the home down to `PREFIX`, its `bin`, `run` and `state`,
the unit and the command link must be the user's (or root's), not a link, and
not writable by anyone else but a user private group (the user's own by name,
no one else's; `prepare_prefix`): another account that
could rename one could swap in what runs as the user. A unit path with `*`,
`?` or `[` is refused, as systemd reads `EnvironmentFile=` as a pattern.

Upgrade through the installer only. It checks `~/.local/share/musegadget/bin/uv`
against a pinned checksum, and builds a new venv, before running anything there.

Before it downloads uv or musegadget, the installer checks the system trust
store with the system Python, as `tls.py` does, and stops with exit code 78
while it can't be read or still has a compromised root CA. Then curl, git and
uv use only the copy of the CA bundle it checked (`CA_FILE`, in `PREFIX`).
The installer's `COMPROMISED_ROOTS` must match `tls.py`'s;
`tests/test_install_sh.py` checks that, and that it refuses every store
`tls.py` refuses. On Debian, when `/etc/ca-certificates.conf` still selects
a compromised root the store has (Debian 11 gets no more `ca-certificates`
updates), the check's message gives the exact commands that deselect it; the
installer itself never changes that file. On Debian it also installs
`python3-distutils` when uv needs it for the system Python (before 3.10).
uv runs in `/`, with a new cache, temporary and home directory under `PREFIX`
(`run_uv`): through distutils, uv also reads a `setup.cfg` in the current
directory and `~/.pydistutils.cfg`, and its cache keeps that.
`--from` takes a local checkout, a wheel file or a URL (alone or as
`NAME @ URL`), and refuses anything else (`resolve_source`). A URL goes to uv
as given; a local source goes as a link under that work directory, so uv
never parses a caller's path (it trims spaces and expands `${VARIABLES}`).

Installer flags: `--no-pair`, `--yes`, `--start-at-boot`, `--from SOURCE`,
`--proxy URL`, `--no-proxy HOSTS`, `--uninstall`, `--purge`. The installer is
ShellCheck-clean; keep it that way. It writes files from a pipe with
`write_file` (a new file beside the target, then a rename), never
`install /dev/stdin`, which uutils' install (Ubuntu 26.04) refuses over an
existing file.
To move to a new uv, update `UV_VERSION` and both checksums for each target
in `uv_release`, from the release's `.sha256` files and the binaries in the
archives. `tests/test_install_sh.py` checks that each target has both.

## Run and debug

```sh
journalctl --user -u musegadget -f   # service log
musegadget -v pair                   # pairing, verbose
musegadget info                      # identity and pairing state
```

Where the journal isn't persistent, a user service's lines go to the system
journal (`sudo journalctl _SYSTEMD_USER_UNIT=musegadget.service`).
`musegadget` refuses to run as root unless `MUSEGADGET_STATE_DIR` names a state
directory: its default one is the account's own.

State lives in `~/.local/share/musegadget/state` (mode 0700): `identity.json` survives
unpairing, `pairing.json` holds the device tokens, and `error_report.json`
exists only while the service runs or a crash report waits to be sent.
Unpairing (`musegadget unpair`, the Muse removing the device, a revoked
token) removes everything there but `config.KEEP_FILES` (the identity, the SDK
token, the run record's file, and the pairing lock; a crash report waiting in
it, or the record a stopped service left, goes with the owner), so a file
added later goes with the owner too; the pairing goes last. There's no Wi-Fi
to forget: the client never stores the network the app sends
(`tests/test_ble_setup.py`).
A running service follows the saved pairing (`config.pairing_owner()`): once
it's removed or replaced from another process, local messages stop going to
the old owner's session at once, the session ends and the service reads the
pairing there is now. A token rotation keeps the owner, for a pairing saved
before pairings had ids too: `config.pairing_owner()` names that one by its
refresh token (a hash, never the token), and the rotation writes it into the
rotated pairing as its id. Pairing, token rotation and unpairing hold
`config.owner_lock()`, so an unpair for an older pairing leaves a newer one, and
a new pairing, first or forced, starts from those files alone
(`config.save_pairing()`, which writes the new pairing before anything of the
old owner's goes, so a failed write keeps both). Only the default state directory, or one this package
made (`config.OWNED_MARK_FILE`), is swept; any other gives up only its pairing. The local socket is
`~/.local/share/musegadget/run/musegadget.sock`, in a directory only the account can enter;
a client of another account that connected before the socket was made 0600 is turned away
(`SO_PEERCRED`).
Besides messages, a local client can send `{"op": "muse_name"}` to get
`{"ok": true, "muse_name": "..."}`: the name the user gave their Muse, or null
until the service has read it.

A healthy start logs `commands run as <user>`, `Noise session established`,
`sent link.register` and `registered with the Muse`.
Each command the Muse runs logs `invoke <command>`, then how it ended, such as
`system.run ok, exit 0 in 41 ms` or `file.read failed in 3 ms`. The log
never has a command's parameters, output or error message.

## Pairing

- Community mode only: `pairing_auth: "none"`, epoch 0, policy `confirm_app`.
  A Pi has no button, so the app's own confirmation stands in for it, and BLE
  only advertises while `musegadget pair` runs.
- The BLE name is `MuseGadget` plus the last six hex digits of the identity,
  with **no hyphen**: the apps compare the text after the prefix with the six
  hex digits that end the node id. `get_device_info` must report
  `model: "hatch_link"`.
- Node ids: a new pairing offers `gadget-` and those six digits (lowercase)
  in `get_device_info` and the transcript, and stores the id in
  `pairing.json` with the tokens it was issued for. That stored id is the one
  in use (`link.register`, token refresh, chat turns) until the device is
  paired again, so one paired with `homelink-xxxxxx` by an earlier version
  keeps it. A pairing made before ids were stored names none: its tokens are
  another id's, so neither the service (`config.pairing_problem()`) nor
  `voice-call` (`Identity.paired_node_id()`) uses it, and the device is paired
  again (the installer does it with `--force`). `Identity.node_id` is the stored id
  (`load_or_create()` reads it from the pairing, and `Service` follows the
  pairing it connects with), or, while not paired, the one a new pairing
  offers. Never rename a stored id.
- The apps always scan Wi-Fi and send `provision_v2` with an SSID. The
  device answers the scan at once with one open network, "the current
  connection" (never an empty list: it joins nothing), and ignores the Wi-Fi
  fields it gets back. It never stores them. `provision_v2` checks that the
  device can reach Muse (`network.is_online()`, a few tries; each failure is
  logged with the address family, the error and the time taken), and answers
  `wifi_failed` if not, staying in provisioning for a retry, as firmware does.
- A setup that runs out of time waiting on the phone (no `provision_v2`
  within 120 s of `pairing_confirmed`, or no retry within 120 s of
  `wifi_failed`; each retry gets a window of its own) ends as firmware ends
  it: an encrypted `pairing_confirm_timeout`, sealed as the session's keys go
  (`PairingSession.seal_expired()`), then the link drops. An expired session
  keeps its keys until then, so whatever notices first (the watcher, a message
  or reply crossing the deadline, provisioning that runs past it) ends it so.
  A saved pairing logs `device token received`, never the token.
- `provision_v2` carries `api_url`, which only older firmware reads (it adds
  `/hatch/`). This client ignores it and uses `api_url_v2` when newer apps
  send it, or `https://api.muse.ai`, with bare API paths either way.
- Setup takes only the hosts the Muse app sends (`server_hosts.py`):
  `provision_v2` naming another gets `error_invalid_host` before anything is
  saved, and a saved one the client doesn't take falls back to the default.
  `MUSEGADGET_CUSTOM_SERVER_HOSTS=1` in the pairing's and the service's
  environment accepts any, for development only.
- The Android app writes `negotiatedMtu - 3` bytes with no cap, and Android
  rejects writes over 512 bytes. BlueZ must have `[GATT] ExchangeMTU = 256` in
  `/etc/bluetooth/main.conf`; the installer sets it. Symptom if it's missing:
  pairing works up to Wi-Fi, then "Couldn't connect" in the app.
- Answer plaintext `get_device_info` at any time. Android re-sends it when it
  restarts a handshake on the same connection.
- GATT status 133 on the phone is usually stale Bluetooth state on the phone.
  Toggling the phone's Bluetooth clears it.

## macOS

- It runs in the user's own account, with no sudo: `install.sh` (`macos_main`)
  installs into `~/Library/Application Support/musegadget`
  (`config.MACOS_HOME`), state in `state` there and the local socket in the
  user's temporary directory (`getconf DARWIN_USER_TEMP_DIR`, short whatever
  the home's path), and a LaunchAgent, `~/Library/LaunchAgents/musegadget.plist`, runs
  `musegadget run` in `gui/UID` while the user is logged in (log
  `~/Library/Logs/musegadget.log`). Muse's commands run as the user, so they
  can read the device's credentials: the owner's choice (a stolen device
  token is revoked by removing the device in the app).
- The SDK token is in the login Keychain (service `musegadget`, account
  `sdk_token`), read and written only by `config.sdk_token()` and
  `config.save_sdk_token()`, through `/usr/bin/security`: written through its
  input, never on a command line or in a file. The installer asks for it with
  a hidden prompt, as on Linux (`store_sdk_token`). A `MUSEGADGET_STATE_DIR`
  other than the default keeps a file there, as on Linux.
- `macos_main` reuses the Linux steps that fit (`resolve_source`, `check_bin`,
  `prepare_prefix`, `check_trust_store_before_downloads`, `check_trust_store`,
  `store_sdk_token`, `pair`), none of which needs root; the trust check reads keys without
  cryptography, which the system Python lacks. pip takes uv's place
  (`macos_pip`, run as `run_uv` runs uv), with dependencies hash-pinned
  (`requirements-macos.lock` adds cryptography). The venv isn't relocatable,
  so each install builds its own (`venv-XXXXXX`) and `venv` links to it once
  it works. pip's command wrapper copes with the space in the path.
- `ble_macos.helper_app()` builds `data/ble_helper.swift` with `xcrun swiftc`
  into `Muse Gadget.app` there, ad hoc signed, and rebuilds it when the source
  changes. Pairing opens it through LaunchServices (`open`), so macOS asks
  about Bluetooth for that app (bundle id `musegadget.ble`, which
  `install.sh --uninstall` resets). Its socket is in a directory only the user
  can enter. The helper only moves bytes: setup and pairing stay in Python.
- It advertises Link setup's service and the name `MG-mac`, once, never
  restarted while a phone is connected. macOS sends no scan response: the name
  goes in the advertisement beside flags and the 128-bit UUID, which leaves 8
  characters, and macOS drops a longer name without an error
  (`CBPeripheralManager.startAdvertising(_:)`; `../protocols/README.md`).
  CoreBluetooth can't send manufacturer data, so there is no flags byte; the
  apps read that as 0. Don't advertise a name with no service, the
  musegadgets service or other service UUIDs to help a scan: the iOS app would
  list the Mac as a Bluetooth gadget and refuse `confirm_app` with "needs a
  firmware update".
- CoreBluetooth can't drop a central, so `disconnect()` resets the setup
  session after the delay instead.
- `tests/test_ble_macos.py` runs the transport against a stand-in for the
  helper over the real socket; its last test builds the real helper (macOS
  only). Bluetooth itself needs a phone.

## Talking to the Muse

- Connect to `wss://<noise_host>/v1/noise?vm_id=<vm_id>` with the per-VM bearer
  from `fetch_vms` in an `Authorization` header. A VM listed without `vm_id`
  is named by its URL's first host label (`muse_api.vm_session_id()`), as on
  the ESP32, and chosen by that id when setup named it; its name never is
  (`../protocols/test-vectors/vm-select-v1.json`, which both clients check). A 401 or 403 on the upgrade
  means fetch fresh VM credentials, not retry the same bearer.
- `fetch_vms`, the token refresh and the Noise upgrade carry a token, so they
  follow at most five redirects, each within their origin
  (`muse_api.same_origin`: scheme, host and port, the ESP32's rule), and a
  refresh only on a 307 or 308. Any other redirect fails the request, which
  the service retries and never takes for a rejected token.
- After the Noise handshake, open `POST /api/gadget/control` on the VM's
  Gadget API service (`SERVICE_GADGET`, 6) and leave the body open. Every
  other request goes to the daemon (`SERVICE_DAEMON`). Both directions carry
  JSON messages, each prefixed with a little-endian u32 length. The device
  sends `link.register`, then a `link.result` for each `link.invoke`.
  `link.unpaired` means the Muse removed the device.
- After `musegadget run` ended in an exception, or was killed while the
  machine stayed up, the next run sends one `link.error_report` once it has
  registered (`../protocols/ERROR_REPORT.md`). It names the exception's type
  and where it was raised, never its message. `MUSEGADGET_ERROR_REPORT=0` in
  the service's environment turns it off.
- Register as `platform: "linux"` and `device_family: "gadget"`, with
  `model_id` and `metadata.model_name` from the `DeviceDescription`
  (`../protocols/DEVICE.md`). Every device built with this SDK registers
  `device_family: "gadget"`; other families are reserved for Muse's own
  devices.
- Messages from the device to the Muse (`musegadget send-user-msg`) go as separate
  `POST /chat/stream` requests on the same session, with `device_id` set to the
  node id and `"output_modality": "text"`. `session_id` picks the chat;
  `chat_id` is not an API field and is ignored. The response is only the ack
  (`message_id`); the reply appears in the Muse chat. Replies are text: to
  speak them, use a text-to-speech API of your choice.
- `send-user-msg --wait` (the local socket's `"wait"`) opens `/chat/subscribe`
  before sending and returns the answer's text: what follows the message's own
  `message.user` event, as on the ESP32, read through `MuseTurn`. A new side
  chat is created by the message, so it is sent first. One waiting request per
  chat at a time; the whole wait, queueing included, is bounded by its seconds,
  plus at most 2 s of cleanup. On a new side chat, an answer finished before
  the follow-up subscription opens is missed and the wait times out.
- The VM accepts at most 256 KB per control message, so command output
  is cut at 96 KB per stream.

## Realtime voice

- `musegadget voice-call` uses the paired store and exact `--vm-id` (the id a
  session names the VM with, `muse_api.vm_session_id()`); never
  add an owner-token fallback or change the account's default VM. Its audio
  goes only while the pairing it started with is the saved one (`owner_guard`):
  an unpair or a new pairing meanwhile ends the call. A video call's media,
  which goes straight to its endpoint, asks the session (`LinkSession.owned()`)
  before each send, and its watchdog ends the call. Its
  `LinkSession(register_device=False)` waits for transport readiness without
  the control stream or `link.register`, preserving the normal run service's live
  transport. Reuse the persistent identity for attribution only.
- Each voice invocation admits a fresh call. Omit the realtime `session_id`
  query (it is for an already-admitted call); optional `thread_id` belongs in
  the admission record. Do not imply that this client implements resumption.
- Set the configured voice app ID on the Noise upgrade query. Per-request
  app-ID headers are not a substitute. Keep ordinary chat ACKs buffered.
- The admission record names no device class. Muse's wearable class
  (`mcu-wearable`) drops speech it takes as not addressed to it, which loses a
  call's opening sentences (#344). Spoken turns outside calls can still ask
  for it (`device=` on `send_chat` and `send_voice`, below).
- The admission record carries `"screen": false`: this client has no screen.
  A gadget with its own display passes `VoiceCall(..., screen=True)`, which
  leaves the key out; nothing sends `true`.
- Wait for HTTP success and matching call/session readiness before microphone
  upload. Explicitly end the call before upload EOS, including
  failure/cancellation paths, with bounded cleanup.
- PCM is signed 16-bit LE, mono 24 kHz, up to 960 samples per 40 ms upload.
  Bound response chunks, lines, decoded audio and playback. Silence keepalives
  are not activity and must not hold the mic gate shut.
- Half duplex is the default, with playback flush on barge-in and server hold
  respected. Response completion/cancellation and turn settlement are not call
  termination or proof that all PCM has arrived.
- Right after the admission record, the client sends
  `{"type":"hatch.voice.capability.offer","end_call_stop":1}`: it ends the
  call on a `session_control/stop`, so Muse may hang up that way when the
  caller says goodbye. A VM that doesn't know the key ignores it. The stop
  arrives on this call's realtime response stream. Its `item.call_id` is a
  control ID, not the admission call ID. Handle it once, drain queued playback
  within a bound, then explicitly end the call. Don't add other capabilities,
  invent server events or widen the device's permissions.
- Post-readiness operation errors are advisory unless the peer explicitly
  reports `session_dead`; admission errors remain fatal. Never log error text.
- Idle suspension follows identified active turns, including delayed aliases.
  Only a matching settlement retires that input item's work through the matched
  submission, not newer aliases or unrelated inputs. Keep identity storage
  bounded, restart idle after settlement, and never suspend the overall timer.
- A validated end-call ACK is not undone by a delayed media EOF if a bounded
  stream reset succeeds; report the incomplete drain separately.
- `voice-call --wake-word` waits for local detection before admitting a call;
  the default is unchanged. `WakeWordInput` owns the capture iterator and a
  bounded one-second pre-roll and a startup queue sized from the start
  stages' limits (`wakeword_input.STARTUP_SECONDS`); always await `aclose()`.
  The call reads the listener itself and sends its queued backlog at up to
  three times real time (wall-clock paced) until it is down to one frame.
  Its detector tap alone uses a streaming 24-to-16 kHz FIR (native from the
  detector's `resampler()`; `Pcm24To16` is the Python reference). Active calls never
  run detection, and live mode resets/re-arms only after successful cleanup.
  Detection is `wakeword/build.sh`'s `libmuse_wakeword.so`: the ESP32 runner,
  model and front end (`../esp32/components/muse_wakeword`), loaded with
  ctypes; no Python ML packages. A wake-started voice call passes
  `speech_timeout` with `speech_after_bytes` (the listener's pre-roll) and
  ends as `no_speech` when no locally voiced audio follows the pre-roll;
  server VAD events don't count, since the pre-roll is the wake word itself.
  Video calls keep their idle timer and pace the queued backlog as voice does. See
  `wakeword/README.md` and `../skills/gadget-linux-wakeword/SKILL.md` for setup.
  Hardware-free tests use synthetic detectors and tones, never recordings.
- Tests use self-authored tones/zeros and synthetic identities only. Never put
  real recordings, credentials, internal documents or captured events here.
  `test_streaming.py`, `test_voice_call.py` and `test_voice_cli.py` exercise real
  Noise against an in-process fake VM without hardware or external calls.
- Video calls use `VideoCall`, not the realtime stream: media endpoint and
  JOIN over Noise, then SRTP straight to the endpoint. The client mints the
  JOIN's credentials and SRTP key and never logs them. Connectivity is an
  ICE-lite check over UDP and RFC 4571 TCP at once (the first to answer
  carries the call), repeated as consent. Accept media only from the endpoint's
  SSRCs, inside the SRTP replay window, and bound every parse and reassembly.
  The JOIN names no device class either. End the call explicitly on every
  path. Video never blocks or ends the call; drops resume at a keyframe (ask
  with a PLI).
  `rtc_fake_edge.py` is the loopback media endpoint for tests.

## Adding a command

A device's owner adds commands without changing the package: one JSON file
per command in `/etc/musegadget/commands.d/` (`MUSEGADGET_COMMANDS_DIR`
overrides it), read when the service starts. `commands.py` documents the
format and validates it, including the directory trust check;
`Executor.run_drop_in` runs them. `Executor.specs` takes the actual device
metadata to admit whole definitions under the serialized registration budget. See "Add your own
commands" in `README.md`. To add a built-in command to the package itself:

1. Add a spec to `COMMAND_SPECS` in `executor.py`: `description`, `required`
   and `optional` parameters (each with `type` and `description`), and
   `timeout_ms` if the default 30 seconds is too short.
2. Handle it in `Executor.run`. Return `ok(payload)` or `error(message)`.
3. Anything that touches the machine should run in a child process with
   `self._child_options()`, so it runs as the executor's account (a root
   service's, such as the command guard example's, drops to it), with the
   system's `PATH` only (never a directory the account can write, which the
   command guard's allowlist of bare names relies on).
4. Add a test in `tests/test_executor.py`.

Muse sees the new command after the service restarts and re-registers.

## Building a gadget

A gadget is a program that uses `musegadget` to talk to Muse from its own
hardware, such as a robot or a speaker. It may use the parts of the package
listed here. Everything else is internal and can change.

### Identity and state

- `identity.load_or_create()` returns the device `Identity`. It creates one on
  first use and keeps it across unpairing.
- `Identity.node_id` is the ID that Muse knows the device by: the one stored
  with its pairing, or, while it isn't paired, the one a new pairing
  offers (`Identity.setup_node_id`, `gadget-xxxxxx`). `load_or_create()`
  reads it from the pairing, and `Service` follows the pairing it connects with.
  `Identity.ble_name` is the name the Muse app shows during pairing.
- `config.state_dir()` is the directory for device state. Set
  `MUSEGADGET_STATE_DIR` to move it.
- `config.load_json(name)`, `config.save_json(name, data)` and
  `config.delete_json(name)` read, write and remove one JSON file in the state
  directory. `save_json` writes atomically and makes the file readable only by
  its owner. Unpairing removes every file there but `config.KEEP_FILES`
  (`config.forget_owner()`): keep what belongs to the device rather than its
  owner somewhere else.
- `config.sdk_token()` returns the SDK token from `MUSEGADGET_SDK_TOKEN` or
  where `config.save_sdk_token(token)` put it (`config.sdk_token_store()`: the
  login Keychain on a Mac; a Secret Service keyring or systemd-creds on Linux,
  else a file in the state directory, as in any state directory but the
  default one), or `None`. It raises `ValueError` for a token that
  gadgets.muse.ai could not have issued or that can't be read, and
  `config.SdkTokenLocked`, a `ValueError`, while the login keyring holding it
  is locked (`musegadget run` waits for it then: a boot start before a login).
- `config.PAIRING_FILE` is the file that holds the pairing.
- `config.STATE_DIR_ENV` and `config.SDK_TOKEN_ENV` hold the names of the two
  environment variables, `MUSEGADGET_STATE_DIR` and `MUSEGADGET_SDK_TOKEN`.

### Pairing

- `pair.pair(on_open=..., force=False, timeout_s=600)` opens Bluetooth setup
  so that the Muse app can pair the device. It prints nothing. Like
  `Service.run()`, it first raises `tls.TrustStoreError` for an unsafe trust store.
- Just before setup opens, it calls `on_open` with a `SetupWindow`. Use it to
  tell the user what to do. `ble_name` is the device to choose in the Muse
  app, `timeout_s` is how long setup stays open, and `has_sdk_token` is false
  when neither the environment nor the credential store provides an SDK token.
- It returns a `PairResult`. `PairResult.outcome` is a `PairOutcome`:
  `PAIRED`, `ALREADY_PAIRED`, `INVALID_SDK_TOKEN` or `WINDOW_CLOSED`. For
  `INVALID_SDK_TOKEN`, `PairResult.sdk_token_problem` says what is wrong.
- A paired device is left alone unless `force` is true.

### Connecting

- `service.Service` keeps a paired device connected to its Muse. It fetches the
  device's VMs, connects, reconnects with backoff and rotates the device token.
- `Service(identity, executor, sdk_token=None, display_name=..., model_id=...,
  model_name=..., guide=...)` is a dataclass. A dataclass subclass can add fields with defaults. `executor`
  is an `executor.Executor` instance.
- `await Service.run()` runs until `Service.stop()` is called or `serve()`
  returns `Outcome.STOPPED`. It first raises `tls.TrustStoreError` if the
  system trust store can't be read or still has a compromised root CA.
- To describe your own device, or to run your own work while it is connected,
  subclass `Service` and override any of these three methods.
- `describe()` returns the `DeviceDescription` to register with Muse.
  `Service` calls it for each new session.
- `run_command(name, params, timeout_ms=None)` handles each command from Muse
  synchronously in a worker thread. Commands can run concurrently. By default
  it calls the `Executor`. Return `{"ok": True, "payload": {...}}` on success
  or `{"ok": False, "error": "..."}` on failure.
- `async serve(session, vm, stop)` runs each new `LinkSession` and returns its
  `Outcome`. `vm` holds the selected VM's credentials, and `stop` is an
  `asyncio.Event` set when the service stops or the pairing is removed or
  replaced. The default awaits `session.run(stop)`.
  An override must run the session, finish when it ends or `stop` is set,
  and clean up its background tasks before returning the outcome. `Service`
  logs exceptions from `serve()` and reconnects with backoff. Cancellation
  propagates to the caller.
- `with error_report.watch_run(version):` around your program's whole run,
  as `run_service` does, makes an exception that escapes it a crash that the
  next run reports. `Service` sends a waiting report by itself.
- `await Service.serve_local(path)` starts the optional local message socket
  at a `pathlib.Path`. It returns an `asyncio.Server` that the caller must
  close. The socket forwards to the registered session while `serve()` runs.
  `Service.run()` does not start this socket itself.
- `link_client.DeviceDescription(node_id, display_name, version, commands,
  model_id=..., model_name=..., guide=None)` describes the device to Muse.
  `commands` maps each command name to its spec: a `description`, `required`
  and `optional` parameters, and an optional `timeout_ms`.
- `model_id` and `model_name` name your hardware (`../protocols/DEVICE.md`);
  the defaults are `muse-gadget-linux` and `Linux gadget`.
- `guide` is the Markdown `device.guide` returns, at most 4096 bytes. When
  it's set, the session advertises `device.guide` and answers it itself.
  `Service`'s default is the Linux client's own guide
  (`device_guide.default_guide()`, from `data/guide.md`); a gadget that
  changes what the device does should set its own.
  - `data/guide.md` is generic and follows "Guides in this repository" in
    `../protocols/DEVICE.md`, which the tests check.
  - Your own gadget's guide is free-form: say what it's for and how you want
    Muse to use its commands. Only the 4096-byte limit is checked.
- Set your device's `model_id`, `model_name` and `guide` on `Service`, not
  by changing what `describe()` returns: `describe()` sizes the owner's
  drop-in commands against the registration limit with them. `Service` and
  `DeviceDescription` raise `ValueError` for values outside the rules, and
  `Service.run()` checks `describe()` before it connects. For example:

  ```python
  service = Service(identity, executor, model_id="acme-robot", model_name="Acme Robot",
                    guide=Path("guide.md").read_text())
  ```
- `link_client.Outcome` says how a session ended: `CLOSED`, `AUTH_REJECTED`, `FORBIDDEN`,
  `UNPAIRED` or `STOPPED`.

### LinkSession

`link_client.LinkSession(noise_host=..., vm_id=..., vm_auth_token=..., device=...,
run_command=...)` is one encrypted session with a Muse VM.

- `await run(stop)` connects, registers the device and serves Muse's commands until
  `stop` is set or the link ends. It returns an `Outcome`.
- `run_command(name, params, timeout_ms)` is the synchronous callback, with
  the same threading and result contract as `Service.run_command`.
- `owner_guard`, optional, is called under the send lock right before
  anything is encrypted, and in the worker thread right before a command
  Muse sent starts; when it returns false the send raises `ConnectionError`
  and nothing goes, and the command doesn't run. `Service` and `voice-call`
  pass `config.pairing_is()` for the pairing they started with, so nothing
  reaches the Muse of a pairing that was removed or replaced, and none of its
  commands runs, not even one that was waiting for the lock, a slot or a
  worker. `owned()` asks it; what sends outside the session (a video call's
  media) asks that before each send.
- `registered` is an `asyncio.Event` that is set once Muse accepts the device.
  It clears when the session ends.
- `muse_name` is the name the user gave their Muse, or `None`. The session
  reads it once after it registers, from the Gadget API's `GET /api/gadget/me`
  (`SERVICE_GADGET`), as the ESP32 firmware does; a refusal leaves it `None`.
  A rename shows up on the next connection.
- `await request(method, path, body=b"", *, headers=None, timeout=60,
  service="daemon")` sends one buffered request and returns a dict with `ok`,
  `status` and `response`. `service="gadget"` addresses the Gadget API.
- `send_chat(message, session_id=None, *, output_modality="text",
  device=None)` sends a user message as coming from this device. Without
  `session_id` it goes to the main chat.
- `send_voice(wav_bytes, session_id=None, *, message="", output_modality=None,
  device=None)` sends a WAV voice note of at most 2 MiB.
- `device="mcu-wearable"` on a spoken turn (dictation or a voice note) asks
  Muse for short plain sentences, for that request only. Omit it for typed
  messages.
- `send_image(image_bytes, mime_type, session_id=None, *, message="",
  filename=None, output_modality="text")` sends a picture of at most
  `link_client.MAX_IMAGE_BYTES` (2 MiB), with `message` as its text.
  `mime_type` is one of `link_client.IMAGE_MIME_TYPES`: JPEG, PNG, GIF or
  WebP. Anything else raises `ValueError`.
- `link_client.acknowledgement(result)` reads Muse's acknowledgement from the
  result of `send_chat`, `send_voice` or `send_image`. It raises
  `RequestRejected`, with a `status` attribute, when Muse refused the request,
  or `ValueError` when the response is not a dict.
- `await open_side_chat(session_id)` looks up a side chat and returns a `SideChat`.
  `SideChat.exists` is false for an ID that Muse does not know yet. The first
  `send_chat` to that ID creates the chat. The lookup closes its subscription
  without reading events.
- `subscribe_chat(session_id=None, *, opened=None)` yields Muse's chat events.
  `opened`, an `asyncio.Event`, is set once Muse accepts that subscription.
  `chat_subscribed` is set while a subscription is open.
- `stream_tts(message_id)` yields MP3 audio for a reply that Muse gave in voice
  mode.
- `send_chat`, `send_voice` and `send_image` are coroutines that return a
  dict with `ok`, `status` and `response`. `subscribe_chat` and `stream_tts`
  are async iterators.
- `open_side_chat`, `subscribe_chat` and `stream_tts` raise `HttpStreamError`
  on refused HTTP requests. It has `status` and `path` attributes.

### Following one request

- `muse_turn.MuseTurn` follows one request through Muse's chat events.
- Create it before you send the request. Pass every chat event to `feed()`.
  Pass `acknowledgement(result)` to `acknowledge()`.
- Both methods return lists of events. `acknowledge()` releases events held
  before the acknowledgement arrived. Each event is an `AgentStatus` for
  public progress, a `Reply` when an answer message changes, or a `TaskFinished`
  when Muse's task ends.
  `TurnEvent` is the union of these three types. `AgentStatus` has
  `activity_code` and `activity_text`. `Reply` has `message_id`, `text`,
  `streamed`, `done` and `bound`, which is true when the reply is known to
  answer this request. Both texts have their control characters removed,
  except tab and newline.
- `complete(now)` says when Muse is done answering. `settled(now)` says when
  Muse finished the task, every reply is done and the grace period passed.
  Pass a `time.monotonic()` value as `now`.
- `MuseTurn(session_id=None, *, owns_chat=False, replay_scope=None,
  ignore_parentless_until=0.0)` follows a request on the chat `session_id`.
  Set `owns_chat` when the gadget owns that chat. Its acknowledgement must
  then confirm the same `session_id` and `is_thread: true`.
- `replies` maps each answer's message ID to its latest `Reply`.
  `abandon_reply(message_id)` stops waiting for one reply.
- `acknowledge(response, follow_up=True)` binds one more user message to the
  request. Call `expect_follow_up()` before you send it. Until that
  acknowledgement arrives, the turn is neither complete nor settled.
- `acknowledged`, `busy`, `task_finished`, `activity_code` and
  `last_activity` describe the request's state.
- `ReplayScope` drops events from earlier turns. Share one across the turns
  of a chat the gadget owns. `retire()` on a finished turn adds its IDs.
  `ReplayScope.retire_request(response)` retires a request that no turn
  follows. `ReplayScope.observe_idle(event, session_id)` retires an event
  seen while no turn is open.

### Voice call events

- `VoiceCall(..., on_event=callback)` calls `callback(event)` for each
  `voice_call.VoiceEvent`, on the event loop. It must not block. An
  exception it raises ends the call. Without `on_event` no events are built.
  Raised outside `barge_in()`, `KeyboardInterrupt` and `SystemExit` can stop
  the event loop, as asyncio lets them, before the explicit end-call.
- If `barge_in()`'s flush fails, it still sends `response.cancel` for the open
  response, and `run()` raises the failure after cleanup. Once `run()` has
  started shutting down, `barge_in()` raises the failure itself. If `run()` is
  cancelled or raises another error, it logs the failure's type once.
  `StopIteration` is raised as `RuntimeError`.
- `ResponseStarted(response_id)` and `ResponseDone(response_id, status)` come
  from `response.created` and `response.done` (or `response.completed`).
  `status` is as Muse reports it, such as `"completed"` or `"cancelled"`, or
  None. Audio of a response can still arrive after its `ResponseDone`.
  A held reply's words and audio can follow its `ResponseDone` and even the
  next `ResponseStarted`.
- `TranscriptDelta(response_id, text)` and `TranscriptDone(response_id, text)`
  carry the words Muse speaks. The wire events name no response, so
  `response_id` is that of the latest `ResponseStarted` when Muse sent the
  words, and held words keep it. Words go with that response's audio, the
  provider audio streams first heard since its `response.created`. Each
  `response.created` starts a new set of streams, even if its ID repeats or is
  missing. Words are delivered while one of those streams plays, held while
  one waits for its caller's turn and then delivered in order with it, and
  dropped once all of them are dropped. Words that come before the response's
  first audio are delivered, held or dropped as new audio would be. Words of
  the response open at a barge-in or the caller's speech never arrive. The
  text is as Muse sent it, control characters included: strip them before
  printing it to a terminal.
- `AudioChunk(response_id, offset, pcm)` is reply PCM accepted for playback,
  delivered before the output writes it. Held audio is delivered when its
  turn confirms it, joined into one chunk per run between held words.
  Dropped audio never is. `offset` counts the samples
  delivered for `response_id` before this chunk, so `offset / SAMPLE_RATE`
  is where it starts in that response's speech. `response_id` is the latest
  `ResponseStarted`'s when the chunk's provider audio stream was first heard,
  so a reply still playing when the next response opens keeps its own.
  Audio without a provider response id takes the latest at arrival.
- `Working(working)` changes when Muse starts or stops working on a caller
  turn, by the ESP32 client's rule (`muse_vc_call_working()`): a turn is
  open from its `turn_started` until a settlement names it. A settlement with
  `async_handoffs_pending` of 1 or more (such as a spoken approval prompt) is
  a boundary where Muse waits on the caller: not working until the next caller
  turn starts. One reporting 0 retires every open turn, except, once, the
  latest caller turn whose reply hasn't finished (a reply without a response
  ID never counts as finished). Only a non-negative integer count does
  either. This doesn't change the call's idle tracking. No `Working(False)`
  comes when the call ends: once `run()` returns, Muse is no longer working
  on the call.
- `PlaybackFlushed(response_ids)` says audio already delivered, still queued
  or playing, was discarded: a barge-in, the caller talking over the reply,
  a continuation replacing it, or the call ending. `response_ids` names the
  responses that audio belonged to, in playback order. An output that queues
  audio says how much: `write(pcm)` returns the bytes still queued and
  `flush()` the bytes it discarded, as a non-boolean `numbers.Integral`
  count. One that plays at once returns None. Any other `write()` return
  value counts as None, any other `flush()` return value as nothing
  discarded by the output, and without `on_event`
  the return value is ignored. If `flush()` raises, the event still reports
  the audio discarded from the call's own queue. If the callback also
  raises, the output's error wins and the callback's error type is logged.

## Say Muse, never Hatch

Users never see the name Hatch.

- Anything a person reads says Muse, the Muse app, or the Muse's name:
  - CLI output and help
  - log lines
  - errors
  - docs
- Don't use `hatch` in a new file name or identifier. Use `muse` or
  `musegadget`. The device API client is `muse_api.py`.
- `hatch` stays only where the server or the Muse app depends on it. Don't
  rename these:
  - the host `hatch.metaaivm.com`
  - the `hatch_refresh:` auth prefix
  - pairing labels and ids such as `hatch-link-pairing-v5`, the `hatch_link`
    model and the `hatch-link:` device id, and the test vectors
  - the `hatch-web` app id, the `hatch.voice.*` voice-call event types and the
    `HATCH` media endpoint type

## Before you hand back work

1. The tests pass, on the newest Python and on Python 3.9 with cryptography
   3.3.2 if you touched pairing or the Noise code.
2. If you changed `install.sh`, it passes ShellCheck.
3. If you deployed, the log shows `registered with the Muse` and no tracebacks.
