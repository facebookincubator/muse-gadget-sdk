<!-- Copyright (c) Meta Platforms, Inc. and affiliates. SPDX-License-Identifier: Apache-2.0 -->

# Espressif ESP-VoCat v1.2

A gadget with a round touchscreen, two touch pads on its head, a speaker and
two microphones. The screen shows Muse's avatar and replies.

## What it can do

- Record voice notes and show Muse's replies on the screen. Replies can also
  play through the speaker.
- If it lists `display.*` commands, Muse can show images on the screen.
- If it lists `device.discover`, it can scan the home network. A scan can take
  about 90 seconds. Use the last result before starting another scan.
- `device.health` can report battery level and charging when readings are
  available.

## Controls

- Hold the on-screen microphone or the front pad to record a voice note.
  Release to send.
- The rear pad does nothing until an app opens `head_pads`. Apps can use
  both pads independently if the gadget lists that device. While it is
  open, the front pad is an app button instead of push-to-talk.
- Tap Confirm on the screen to approve pairing. Tap Close at the top of a running app to exit.
  The recessed BOOT key is for recovery.
- Use the touchscreen to open Settings and change device options.
- Use the physical power button to shut down.

## Recovery

- Settings > Reset pairing forgets Wi-Fi and the saved pairing.
- If the gadget stops responding, turn it off and on with the power button.

## Limits

- Commands work only while the gadget is connected.
- Muse can list, copy to, and remove files on the gadget when it advertises
  `files.list`, `files.put`, and `files.remove`. The gadget has no shell.
