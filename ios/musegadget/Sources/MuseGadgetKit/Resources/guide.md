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

# iPhone gadget

This device is an iPhone that runs the Muse Gadget iOS app. The app keeps an encrypted Link session with Muse over the network connection of the iPhone. Muse controls this device only through the registered commands. Each command description states its parameters, return fields, and timeout.

## Display and controls

- The screen shows the connection status, the active device name, and recent activity.
- The user starts, stops, or resets the gadget from the screen.
- The app keeps the screen awake while it stays open in the foreground.
- Built-in commands report device health, trigger haptic feedback, and speak short text aloud.

## Recovery

- If the session disconnects, the app reconnects automatically while it stays in the foreground.
- If a command does not respond or fails, stop and reopen the session from the app screen, or restart the app.

## Limits

- iOS suspends network sockets and Bluetooth activity shortly after the app enters the background or the screen locks.
- Commands run only while the app is open in the foreground and the session is connected.
- Up to four commands run at the same time.
- The app has no shell access, camera access, microphone access, or location access, and cannot modify iOS system settings or control other apps.
- Spoken output and haptics depend on the current ringer, volume, and silent mode settings of the iPhone.
