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
# FutureProofHomes Satellite1

A speaker-and-microphone device for talking to Muse, with no screen: a
FutureProofHomes Satellite1 running the Muse Gadget SDK firmware. Muse
uses it through the commands it lists.

## What it can do

- People talk to Muse from it: holding the action button records a voice
  note, sent on release. Muse's replies are text: the gadget doesn't speak
  them.
- If it lists `wakeword.disable`, it can listen for "Hey Muse" hands-free:
  only someone at the device turns that on; Muse can only turn it off.
- The Vol+ and Vol- buttons set the speaker volume; hold one to keep
  stepping. If it lists voice.configure, the volume it sets is kept
  across restarts.
- The hardware mute button turns the microphones off. While muted, the
  action button only confirms pairing or resets setup.
- If it lists device.discover, it's a bridge to the home network. The scan
  runs from the gadget and takes up to about 90 seconds: work from the last
  result rather than starting another. Muse can reach the devices it finds
  through the gadget's network tunnel.
- If it lists ble.* commands, it can scan for and talk to nearby Bluetooth
  LE devices: one at a time, and only devices the user means.

## Status light

The 24-LED ring on top shows the state.

| Colour | Meaning |
|---|---|
| Green, then dark | Connected |
| Faint blue | Connected and listening for "Hey Muse" |
| Blue, amber, purple or green, moving | A voice note and its reply |
| Yellow, blinking | Reconnecting |
| Red, blinking | Error |
| Any other colour | It needs setup in the Muse app |

## Recovery

- With mute on, holding the action button for 5 seconds forgets its
  pairing and Wi-Fi; set it up again in the Muse app.

## Limits

- It has no screen, and no shell or files Muse can reach: it does only what
  its commands offer.
- Commands work only while it's connected.
- While this firmware is on it, it is not a Home Assistant voice satellite:
  its sensors and presence detection are not available. Flashing ESPHome
  back restores them.
