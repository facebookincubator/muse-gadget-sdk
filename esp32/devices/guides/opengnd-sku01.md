<!--
Copyright (c) 2026 OpenGND

SPDX-License-Identifier: Apache-2.0
-->
# OpenGND S1

An ESP32-S3 desk and portable device running the Muse Gadget SDK firmware
with a 2.8-inch 320x240 touch display, speaker, microphones, a rotary volume
crown and a Li-ion battery.

## What it can do

- People talk to Muse by holding the top rotary knob push button and releasing
  it to send a voice note; replies show on the screen.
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
  wakes the screen and powers the device on from off.
- Top rotary dial: turn to adjust speaker volume.
- Top-right Settings key: press to sleep/wake screen; double press for
  Bluetooth setup; hold 1.5s (UI) or 4s (or Settings + Return 2s) to power off.
- Top-left Return key: press to mute speaker; hold 3-7s and release to reboot
  (or Return + Knob 2.5s).
- Touchscreen: swipe left for Settings; vertical drag for volume; tap to wake.

## Recovery

- Settings > Reset pairing clears Wi-Fi and pairing for Muse setup.
- If it's frozen, hold Return 3-7s and release to reboot, or hold Settings 4s
  to turn it off.

## Limits

- It has no shell or files Muse can reach; it exposes only its listed commands.
- Ambient light ADC, indoor climate sensor, and the microSD slot are not
  exposed as Muse commands in this profile.
- Commands work only while connected.
