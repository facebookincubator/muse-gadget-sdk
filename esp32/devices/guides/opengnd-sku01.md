<!--
Copyright (c) 2026 OpenGND

SPDX-License-Identifier: Apache-2.0
-->
# OpenGND Smart Clock (SKU-01)

An ESP32-S3 smart desk clock running the Muse Gadget SDK firmware with a
2.4-inch 320x240 touch display, speaker, microphone, rotary volume dial, and
Li-ion battery telemetry.

## What it can do

- People talk to Muse by holding the top rotary knob push button and releasing
  it to send a voice note; spoken replies play through the speaker and show on
  screen.
- If it lists `display.*` commands, Muse can show images on its screen until
  dismissed or replaced.
- If it lists `device.discover`, it bridges Muse to devices on the home
  network through the gadget tunnel.
- If it lists `ble.*` commands, it can scan for and interact with nearby
  Bluetooth LE devices one at a time.
- `device.health` reports battery percentage, voltage, charging state, and USB
  power status.

## Controls

- Top knob push: hold to talk, release to send, or press to confirm pairing;
  wakes the screen and powers the clock on from off.
- Top rotary dial: turn to adjust speaker volume.
- Side Settings button: press to sleep/wake screen; double press for Bluetooth
  setup; hold 1.5s (UI) or 4s (or Settings + Return 2s) to power off cleanly.
- Side Return button: press to mute speaker; hold 3-6.5s and release to reboot
  (or Return + Knob 2.5s); hold 7s for USB Download Mode.
- Touchscreen: swipe left for Settings; vertical drag for volume; tap to wake.

## Recovery

- Settings > Reset pairing clears Wi-Fi and pairing for Muse setup.
- Hold Return 4s at power-on (or 7s while running) to enter USB Download Mode.

## Limits

- It has no shell or files Muse can reach; it exposes only its listed commands.
- Ambient light ADC, indoor climate sensor, and the microSD slot are not
  exposed as Muse commands in this profile.
- Commands work only while connected.
