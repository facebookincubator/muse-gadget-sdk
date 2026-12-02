# GIGA connectivity and setup

This separate target is rooted at public SDK PR #539
(`ae7869d53db45a860c6761396badafea0423f388`). The 0.4.7 runtime (PR #568) includes
the setup-only BLE profile, optional Wi-Fi setup, RTC/SNTP bootstrap and bounded
avatar/voice clients. 0.6.0 adds the Muse app's live call over Bluetooth
([LIVE_CALL.md](LIVE_CALL.md)); `GIGA_BLE_GADGET=0` keeps the setup-only profile. Hardware measurements and historical fixes are qualified
in the engineering handoff; no exact reconstruction of an older host checkout
is implied. All changes remain under `arduino-giga/`. No other platform or
phone UI is edited.

## Startup and the personal avatar

Pairing, its proof key and Wi-Fi credentials remain in the existing checked,
two-slot user-filesystem record (same binary layout). The avatar is **RAM-only**.
A reset therefore starts with the built-in fallback until the saved Wi-Fi joins,
a usable clock is available, verified TLS and Noise establish, `link.register`
is acknowledged, and the authenticated Gadget identity/avatar fetch completes.
A fallback after reset is not, by itself, a lost pairing. Serial `status` separates
`paired`, `wifi`, `clock_valid`, `registered` and avatar publication.

The Arduino core 4.6.0 implementation of `WiFi.getTime()` returns zero. GIGA now
uses RTC time or a bounded SNTP bootstrap with source/port, random originate-tag,
mode/version, synchronisation, stratum and timestamp checks. SNTP is **not
authenticated time**; it never replaces certificate-chain and hostname validation.
Without valid time the runtime backs off before account operations, retaining
the pairing. Wired `clock.set <Unix seconds>` can seed public time when UDP/123
is unavailable. It does not provision credentials.

## Real optional Wi-Fi setup

The portable core is token-only and declares `wifi: "none"`. The GIGA-local core
under `third_party/giga_link_setup/` adds the actual optional Wi-Fi flow in the
same change as `wifi: "optional"`:

1. A real Muse handshake and physical green-circle confirmation establish the
   encrypted setup session. No software-generated gesture or copied token is used.
2. A scan is queued to the network worker; the bounded network array is encrypted
   only to the session that requested it. Names are never printed in diagnostics.
3. Nonempty SSID/password input is decoded by the strict core parser, validated
   for this target (2.4 GHz open or WPA2-Personal, 1–32-byte UTF-8 SSID, empty
   password for open or 8–63 printable ASCII characters), and copied into a
   bounded worker-owned join request.
4. `wifi_connecting` is followed by an observed `wifi_connected` or `wifi_failed`.
   Only success permits one atomic pairing + Wi-Fi record commit and `auth_ok`.
   Failed/cancelled joins preserve the old record. A commit-completion receipt
   (or durable new configuration generation) releases the network worker only
   after the atomic write; pre-commit key-derivation failure cancels it too.
   Account/VM connectivity follows
   the commit; unlike ESP32, it is not a prerequisite for this target's `auth_ok`.
5. Token-only setup may skip new Wi-Fi input and retain the saved network.

Radio operations never block a BLE callback. Cancellation tickets discard late
results, pending secrets are wiped, and capture admission is fenced while the
worker is occupied with scan/join. A change of saved SSID cannot reuse the old
network merely because it still has an IP. The association timeout is 15 s.

## Identity, metadata and BLE

Controller-derived address, `homelink-<suffix>` node ID, full-address
`hatch-link:<mac>` device ID and persisted pairing remain unchanged. In the
default gadget profile the runtime is also a Bluetooth gadget for the Muse
app's live call. It serves MG Control/Data, Battery and Nordic UART, keeps the
BLE-gadget manufacturer bit, and advertises musegadgets once set up. With
`GIGA_BLE_GADGET=0` it is a Wi-Fi community gadget only. It then advertises only
Link setup while unpaired or in a deliberate Pair window, does not register the
MG, Battery and Nordic UART services, and stays BLE-silent in normal paired
operation. The public helper's BLE-gadget manufacturer bit is then cleared to
match (0x00 unpaired, 0x01 paired setup). See
[BLUETOOTH_PRESENTATION.md](BLUETOOTH_PRESENTATION.md).

The owner verified fresh physical pairing and a single community entry. A
firmware trace does not establish every phone-side caching or OS alert policy;
this target never creates a new identity to hide a duplicate record.

The current firmware version feeds setup, Device Information, cloud registration
and serial status from `GigaVersion.h`. `build_sha` is a source-tree hash, not a
pretend upstream commit. See each build's source manifest and configuration.

The isolated ArduinoBLE applies the RX-ring patch (16 KiB in this build) and the
HCI disconnect-diagnostics patch. In 0.6.0 that patch also makes dispatch
re-entrant and accounts for in-flight packets; two further patches count
receive drops and stop the library echoing a central's writes (LIVE_CALL.md §3).
The disconnect's cached reason/status is recorded before ArduinoBLE dispatches
the disconnect callback. Numeric telemetry can distinguish peer termination
(0x13), supervision timeout (0x08) and local termination (0x16). It does not
retrospectively explain earlier events or app/iOS alert policy.

An active secure session, confirmation prompt or pending auth_ok blocks setup
shutdown. After quiescence, a 1.5-second delivery grace precedes link closure.
Explicit Pair remains available when offline; it does not clear stored pairing
or manufacture a confirmation gesture. Health reports no measured battery gauge.

## Audio and evidence boundaries

Shield PDM remains the default; the A7 jack is an explicit alternate build for
an externally conditioned signal. Recovered PDM rev3b is a new audited driver
baseline, not the old desktop's exact rev2 + counters. Capture still fails on
**every unexpected HAL error**, regardless of a driver's recoverability flag.
The corrected chrono timed waits, bounded queues, fresh-touch hold, release
latch, EOF-once and strict voice reply/owner correlation remain in place.
On-screen replies require a real owner recording and on-device verification;
synthetic protocol tests and an app reply alone are not that evidence.

Release builds exclude credential/asset-loading bench commands. Packages must
exclude credentials, proof keys, personal images, raw audio/transcripts/replies,
private backups and private transport traces. Only redacted counters and source
provenance belong in the review evidence. Bootloader, Wi-Fi firmware and user
partition are not reformatted or replaced by an app-only update.
