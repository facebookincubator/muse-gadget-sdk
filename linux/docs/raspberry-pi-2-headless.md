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

# Raspberry Pi 2 community deployment notes

The Linux SDK has been deployed on a Raspberry Pi 2 Model B rev 1.1 running
Raspberry Pi OS 13 (Trixie, armhf, 32-bit). The board has no Bluetooth and no
Wi-Fi; it is wired to Ethernet. Start with the standard [Linux installation and
pairing instructions](../README.md#install); an SDK token and access to the
Muse app are required.

This board is outside the "Raspberry Pi with Bluetooth" line in the
requirements: it has no radio of any kind. The setup below pairs once on a
machine that does, then moves the pairing state to the Pi. It is a
community-tested setup, not an official board support profile.

## Why a board without Bluetooth works

Bluetooth LE carries only the provisioning handshake. Once `pairing.json`
exists, the daemon talks to Muse over `wss://<noise_host>/v1/noise` (a Noise XX
session, then `link.register`), and `musegadget doctor` reports Bluetooth as
`WARN` rather than `FAIL`. The pairing is bound to the device identity in
`identity.json`, not to the machine that performed the BLE handshake.

So a host without a radio can run the gadget if the pairing is produced
elsewhere and the state is copied across.

## Device prerequisites

- Raspberry Pi 2 Model B rev 1.1 (BCM2836, armv7). This board is 32-bit only:
  use a 32-bit Raspberry Pi OS image, never arm64.
- Raspberry Pi OS Bullseye or later. These notes use Trixie (armhf) with
  Python 3.13.5.
- Wired Ethernet, with DNS and a correct system clock. There is no onboard
  Wi-Fi, and the Muse app's pairing flow expects the pairing machine to be
  online.
- `git`, plus `build-essential` and `python3-dev` if `websockets` has no
  matching wheel. `cryptography`, `dbus` and `gi` come from the distribution,
  which is why the installer builds its venv with `--system-site-packages`.
- A second Linux machine with Bluetooth LE and the Muse app, used once.
  Check that it can advertise: `bluetoothctl show` should list
  `Roles: peripheral` and an `Advertising Features` block.

## Install on the Pi without pairing

The first install creates the device identity, which the pairing machine will
then adopt.

```sh
sudo apt update
sudo apt install -y git build-essential python3-dev

git clone https://github.com/facebookincubator/muse-gadget-sdk
cd muse-gadget-sdk/linux
read -rsp 'SDK token: ' token && MUSEGADGET_SDK_TOKEN="$token" bash install.sh --from . --no-pair --start-at-boot
unset token   # the installer kept it in your credential store
```

`--no-pair` skips the pairing attempt, which can't work on a board with no
controller. `--start-at-boot` keeps the service running after you log out of
SSH, and starts it at boot. Expect the warning:

```
no Bluetooth adapter found. You can install, but pairing with the Muse app needs Bluetooth LE.
```

Note the identity:

```sh
musegadget info
# node id:   gadget-XXXXXX (when paired)
# BLE name:  MuseGadgetXXXXXX
# paired:    no
```

## Pair on the machine with Bluetooth

Use a machine that is not already a Muse gadget. Copying the Pi's identity
over another gadget's state would replace that gadget's identity and keep its
old pairing, so the installer would not open pairing at all; the second
`mkdir` below fails if `~/.local/share/musegadget/state` already exists.

Copy the identity to the pairing machine first, so the app pairs the Pi's
existing node instead of creating a second device:

```sh
mkdir -p ~/.local/share/musegadget && mkdir -m 0700 ~/.local/share/musegadget/state &&
(cd ~/.local/share/musegadget/state && umask 077 &&
  ssh USER@PI 'cat ~/.local/share/musegadget/state/identity.json' > identity.json.new &&
  mv identity.json.new identity.json)
```

Then install there, giving it the same SDK token; the installer reuses the
seeded identity and opens the pairing window:

```sh
git clone https://github.com/facebookincubator/muse-gadget-sdk
cd muse-gadget-sdk/linux
bash install.sh --from .
```

In the Muse app, within the ten-minute window, turn on **Allow community
devices** (**Settings > Devices > Developer mode**), then **Settings > Devices >
Add Device**, pick
`MuseGadgetXXXXXX`, accept the community-device warning, and pick the network
shown when asked for Wi-Fi. If the window closes, reopen it with
`musegadget pair`.

Confirm, then stop the pairing machine so only one host holds the identity:

```sh
musegadget info                         # paired: yes
systemctl --user disable --now musegadget
```

## Move the pairing to the Pi

On the Pi, pull the pairing and restart the service:

```sh
(cd ~/.local/share/musegadget/state && umask 077 &&
  ssh USER@PAIRING-HOST 'cat ~/.local/share/musegadget/state/pairing.json' > pairing.json.new &&
  mv pairing.json.new pairing.json) && systemctl --user restart musegadget
```

The state directory is `0700` and the file is written under umask 077, so
only your account can read it, and it takes the pairing's place only once
the copy is complete. Neither host needs sudo.

A community script that does the same transfer with extra checks (token
format, matching identity, refusal to overwrite a different device) is at
[alston808/muse-gadget-headless](https://github.com/alston808/muse-gadget-headless/tree/17076b748044548cbc2b42d427f518151f03179a)
(snapshot `17076b7`). It was written for installs that ran as root
(`/var/lib/musegadget`), runs with sudo and handles device credentials, so
read it before you run it.

## Verify

```sh
systemctl --user status musegadget
journalctl --user -u musegadget -f
musegadget doctor
```

The service should be `active (running)`, and the log should show a Noise
session and a registration, with no Bluetooth activity:

```
VM fetch: 1 VMs
link_client: Noise session established
link_client: sent link.register as gadget-XXXXXX
link_client: registered with the Muse
```

`doctor` reports Pairing, SDK token, Service and Muse API TCP as `OK`, and
Bluetooth as `WARN`. The end-to-end check is from the Muse app: ask it to run
`hostname` on the device. It must return the Pi's hostname, not the pairing
machine's.

Once the Pi is registered, delete the pairing machine's copy of the device
tokens there:

```sh
musegadget unpair
```

This only removes its local `pairing.json`; Muse is not told, and the Pi stays
paired.

## Limitations

- Re-pairing needs the Bluetooth machine again. The Pi cannot pair on its own,
  so keep that machine's install and `identity.json` for as long as the
  pairing might need to be redone: run `musegadget pair` there, then
  repeat the move and the unpair.
- Only one host may hold a pairing at a time. Leaving the pairing machine's
  service enabled gives two live control sessions for the same device.
- Tested on one board and one image. 1 GB of RAM is sufficient because the
  only PyPI dependency is `websockets`, but heavier models of the same
  generation are untested.

## Remove

```sh
cd muse-gadget-sdk/linux
bash install.sh --uninstall --purge
```

Then remove the device in the Muse app.
