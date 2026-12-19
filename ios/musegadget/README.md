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

# iOS Muse Gadget SDK

This package turns an iPhone into a Muse gadget. The app pairs with the Muse app over Bluetooth Low Energy (BLE) and opens an encrypted Noise XX Link session to your Muse VM. Muse controls the iPhone only through registered commands.

## Architecture

The project separates protocol logic from the iOS interface into two layers:

- **`MuseGadgetKit` (Swift Package, iOS 15+ and macOS 13+)**: Contains the pure Swift protocol library with zero external dependencies. It implements device identity, Keychain credential storage, TLS trust validation, server host allowlisting, BLE chunk framing, community pairing v5, CoreBluetooth peripheral setup, Muse REST API calls, Noise XX handshake and transport encryption, WebSocket Link control sessions, automatic reconnection, and the device guide loader.
- **`MuseGadget` (Xcode App, iOS 17+)**: Contains the SwiftUI user interface, `GadgetViewModel`, and the four zero-permission MVP phone commands in `PhoneCommands.swift`:
  - `device.guide`: Returns the Markdown device guide from `MuseGadgetKit`.
  - `device.health`: Returns battery level, battery state, thermal state, low-power mode, iOS version, hardware model identifier, and uptime.
  - `device.haptic`: Triggers tactile feedback through UIKit impact, notification, and selection feedback generators.
  - `device.speak`: Queues spoken text through `AVSpeechSynthesizer` without microphone access.

The Swift Package compiles and runs unit tests on macOS without Xcode Simulator. The Xcode project links the local `MuseGadgetKit` package and runs both `MuseGadgetAppTests` and `MuseGadgetKitTests` on iOS Simulator.

## Requirements

- A Mac with Xcode 16 or later.
- An iPhone that runs iOS 17.0 or later for hardware deployment (Developer Mode enabled).
- A second phone that runs the Muse app to perform BLE pairing.
- An Apple ID for Xcode signing (a free Personal Team is sufficient).
- A Muse SDK token from `https://gadgets.muse.ai/settings/sdk-tokens`. Review the Gadget SDK Terms at `https://gadgets.muse.ai/sdk-terms` before you use the token.
- Optional: `xcodegen` (`brew install xcodegen`) if you edit `project.yml` and regenerate `MuseGadget.xcodeproj`.

## Local Signing Setup (`Local.xcconfig`)

`Config.xcconfig` sets the default bundle identifier (`com.musegadgets.ios`) and includes an optional `Local.xcconfig` file. Git ignores `Local.xcconfig` so personal signing settings never enter version control.

1. Create `ios/musegadget/Local.xcconfig` next to `Config.xcconfig`.
2. Add your Apple Developer Team ID and a unique bundle identifier:

```text
DEVELOPMENT_TEAM = ABCDE12345
MG_APP_BUNDLE_ID = com.yourname.musegadget
```

3. Open `ios/musegadget/MuseGadget.xcodeproj` in Xcode.
4. Select your physical iPhone as the run destination and press `Cmd+R`.
5. On the iPhone, trust your developer certificate under **Settings > General > VPN & Device Management** if iOS prompts you.

## Running Tests

Run tests from Xcode or from the command line without Bluetooth hardware or external network access.

### In Xcode

1. Open `ios/musegadget/MuseGadget.xcodeproj`.
2. Select the `MuseGadget` scheme and any iPhone Simulator.
3. Press `Cmd+U`.

The shared `MuseGadget` scheme runs both `MuseGadgetAppTests` and `MuseGadgetKitTests`.

### Command Line (`xcodebuild test`)

Run the full iOS test suite on an available iPhone Simulator:

```sh
cd ios/musegadget
xcodebuild test \
  -project MuseGadget.xcodeproj \
  -scheme MuseGadget \
  -destination 'platform=iOS Simulator,name=iPhone 17' \
  CODE_SIGNING_ALLOWED=NO
```

Replace `iPhone 17` with any available iPhone Simulator name from `xcrun simctl list devices available`.

### Swift Package Tests (`xcrun swift test`)

Run the cross-platform `MuseGadgetKit` unit tests directly on macOS:

```sh
cd ios/musegadget
xcrun swift test
```

Use `xcrun swift` on Macs where another tool shadows `swift` in `PATH`.

## Two-iPhone BLE Pairing

CoreBluetooth cannot advertise a BLE peripheral and pair with the Muse app on the same iPhone at the same time. Use two phones for setup: Phone A runs the Muse Gadget app and Phone B runs the Muse app.

1. Launch **Muse Gadget** on Phone A and keep it in the foreground.
2. Paste your `mgst_...` SDK token into the **SDK Token** field and tap **Save Token**.
3. Confirm that the collapsed row displays only the redacted SHA-256 fingerprint (`sha256: ...`).
4. Tap **Pair with Muse** to open Bluetooth pairing mode. Grant Bluetooth access when iOS asks.
5. Note the advertised Bluetooth name (`MuseGadgetXXXXXX`) shown on Phone A.
6. On Phone B, open the **Muse** app.
7. Open **Settings > Devices > Developer mode** and turn on **Allow community devices**.
8. Tap **Settings > Devices > Add Device** (the **+** icon) and select `MuseGadgetXXXXXX`.
9. Review the community device notice and continue.
10. When the Muse app asks for Wi-Fi, select the shown placeholder network. Phone A already uses its own Wi-Fi or cellular connection.
11. Wait for Phone A to change from **Waiting to Pair** to **Connected** and show the active Muse VM name.

To rotate credentials or link a different account, tap **Pair Again** and repeat steps 5 through 11. To remove all pairing credentials from Phone A, tap **Unpair**.

## Security Model

- **Keychain Protection**: The app stores the SDK token, device access token, device refresh token, and persisted MAC identity in the iOS Keychain with `kSecAttrAccessibleAfterFirstUnlockThisDeviceOnly`. Secrets never synchronize to iCloud Keychain and never write to `UserDefaults` or plaintext files.
- **Token Redaction**: The user interface and logs never display raw SDK tokens, bearer tokens, or refresh tokens. The app shows only a length and 8-hex-character SHA-256 fingerprint and scrubs secret patterns from all log entries.
- **Host Allowlist and Redirect Protection**: REST API calls and WebSocket connections accept only allowlisted Muse server hosts. HTTP redirects are blocked when they change host or downgrade from HTTPS.
- **TLS Validation**: Outgoing HTTPS and WSS connections validate the system trust store and reject connections when a compromised root certificate is present.
- **Encrypted Pairing and Control**: BLE setup uses community pairing v5 (P-256 ECDH, HKDF-SHA256, and AES-256-GCM). Control traffic uses a Noise XX session over WebSocket (`/v1/noise`).
- **Least Privilege**: `App/Info.plist` requests only `NSBluetoothAlwaysUsageDescription`. The app requests zero camera, microphone, location, photos, or contacts permissions.

Community pairing has no hardware manufacturer attestation and cannot stop an active Bluetooth man-in-the-middle attack. Pair your iPhone only in a trusted environment.

## MVP Scope and Limits

- **Foreground Operation**: iOS suspends network sockets and BLE peripheral advertising shortly after the app moves to the background or the screen locks. The app disables the idle timer while active in the foreground.
- **Command Scope**: The MVP registers only `device.guide`, `device.health`, `device.haptic`, and `device.speak`. It does not register reserved names (`device.status`, `device.ota`, `device.buzz`) and does not include camera, microphone, location, or shell commands.
- **No Background Execution**: The app does not claim background Bluetooth or audio modes. Reopen the app in the foreground to reconnect the Link session.
- **Simulator Limits**: iOS Simulator runs all unit tests and renders the full SwiftUI interface, but it does not advertise CoreBluetooth peripherals or drive physical haptics.
