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
  The front pad starts recording after a steady 350 ms hold and can wake
  the screen. Release to send. Keep both pads clear at power-on.
- Flick front to back and lift to raise volume one step. Flick back to front
  to lower it. Slow and out-and-back strokes only move the slider. Volume
  swipes work while awake, outside pairing, the menu, and the passcode screen.
- An app that opens `capacitive_touch` takes over the pad buttons and swipes.
  Each swipe sends one direction event. The rear button is for apps.
- Tap Confirm on the screen to approve pairing. Tap Close at the top of a running app to exit.
  The recessed BOOT key is for recovery.
- Use the touchscreen to open Settings and change device options.
- Use the physical power button to shut down.

If the slider stays active with both pads clear, restart with the pads clear.

## Recovery

- Settings > Reset pairing forgets Wi-Fi and the saved pairing.
- If the gadget stops responding, turn it off and on with the power button.

## Limits

- Commands work only while the gadget is connected.
- Muse can list, copy to, and remove files on the gadget when it advertises
  `files.list`, `files.put`, and `files.remove`. The gadget has no shell.
