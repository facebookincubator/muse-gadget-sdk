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

## Muse Gadgets SDK token (secret)

A Muse Gadget build that pairs with the Muse app needs the owner's Muse
Gadgets SDK token (`mgst_...`, from gadgets.muse.ai > Account > SDK tokens).
The firmware hands it to the app in Link setup's `pairing_confirmed`.

- **If you don't have it, ask the person for the path to the protected file
  that holds it** (one in `~/.config/muse-gadgets/`, below), never for the
  token itself: one pasted into chat stays in the transcript. Never invent
  one, never reuse one from another project, and never build an image meant
  for a person's gadget without it unless they tell you to.
- **Keep it only in protected local storage outside the repository**: the
  owner keeps it in `~/.config/muse-gadgets/` (directory 0700, files 0600:
  `sdk_token`, plus ready-made build fragments beside it). Builds read it from
  there (or from a path the person gives you) at build time, into a build
  directory outside the source tree.
- **Never store or check it in anywhere unprotected**: not in a tracked file,
  a committed or generated config/header inside the repo (gitignored is not
  protected), a test fixture, a commit message, a diff, a log, a paste, an
  artifact, chat, or a world-readable path such as `/tmp` or a shared folder.
- **Never print any of it.** Its length and the start of its SHA-256
  (`48 chars, sha256 1a2b3c4d`, all the firmware and the tools show) tell
  tokens apart.
- **An image with the token compiled in is a secret too**: don't upload it to
  artifact stores, GitHub releases, pastes or shared storage. Release images
  that are published either carry no token (the token is written on the
  device, e.g. over a console or the web flasher) or are built without one.
- If a token is ever committed, uploaded or printed, stop and tell the owner
  at once so it can be revoked; don't try to hide it with a new commit.

How each part reads it (details in its own `AGENTS.md`):

- **ESP32** (`esp32/`): `CONFIG_GADGET_SDK_TOKEN` from the fragment
  `~/.config/muse-gadgets/sdkconfig.sdk_token`, added last to
  `SDKCONFIG_DEFAULTS`, into a build directory outside the tree
  (`tools/muse/board.sh` and `tools/board.sh` do this by themselves).
- **Linux** (`linux/`): stored root-only by `install.sh` from its hidden
  prompt; never on a command line an agent's transcript keeps.

Each subsystem's own instructions are in its directory (`esp32/AGENTS.md`,
`esp32/devices/AGENTS.md`, `linux/AGENTS.md`, ...).
