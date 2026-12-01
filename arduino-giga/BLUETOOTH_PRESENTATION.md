# One Wi-Fi community device; BLE setup only (0.4.6)

The manufacturer-data BLE-gadget bit is also cleared. The portable SDK helper
always sets that bit, independently of `mgcommands`; using it unchanged in 0.4.5
advertised a BLE gadget without serving its GATT service. The corrected flags
match the Wi-Fi ESP32 profile: 0x00 when unpaired, 0x01 when already set up. All
other bits are preserved. `adv_flags` makes this numeric state observable.

The owner requested a single community-device entry, as with the Wi-Fi ESP32
profile, not a second Bluetooth gadget. Previously this port declared
`mgcommands:1`, exposed the MG Control/Data service and kept advertising that
service after pairing. Its avatar and voice traffic nevertheless used Wi-Fi.

The GIGA now declares no mgcommands service. Its active GATT database contains
Link setup and Device Information only, not MG Control/Data, Battery or Nordic
UART. The initialized radio remains silent during normal paired operation; no
persistent Bluetooth gadget is advertised or served.

Unpaired boards still advertise setup. A deliberate Pair press opens a 60-second
setup window, including paired/offline recovery. A secure session, confirmation
prompt or pending auth_ok is never cut off by expiry. Once setup is quiescent,
the link is closed after a 1.5-second delivery grace period, as with the Linux
Wi-Fi setup flow. Cached reconnects outside the setup window are quarantined and
closed from the normal poll, not by re-entering the setup core from a handler.

The controller-derived address, node/device IDs, stored tokens, proof key and
Wi-Fi settings are not migrated, regenerated, erased or reformatted. The cloud
registration and voice/avatar paths are unchanged. This is not an unpair command.

## A record already saved by Muse

The firmware can suppress the extra live Bluetooth presentation. It cannot
operate or delete a record stored locally by the Muse app on the owner's phone.
If that saved Bluetooth card remains, its accessory-only removal must happen in
Muse. It must not remove/revoke the community gadget or its account pairing.
Do not treat a cached offline card as proof of another cloud registration.

No Muse app code or account-management command is modified by this patch, and
no phone-local deletion is claimed as completed. The reviewed native tests cover
setup-only metadata, advertisements, explicit discovery, pending-message safety,
the close timer and wraparound. Physical app-list confirmation remains separate.
