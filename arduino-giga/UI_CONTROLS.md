# GIGA UI controls (0.4.6)

The three green buttons are limited local demos. With the personal still-image
avatar, IDLE has subtle breathing scaling, THINK has no separate facial
animation, and HAPPY briefly squashes/bounces the same image. The fallback pixel
renderer has more visibly different poses. These controls fetch no new cloud
avatar or expression assets.

They do not activate the microphone, upload audio or ask Muse a question. An
active voice turn can still update the avatar's listening/thinking/speaking
pose automatically. Grey-circle hold-to-talk is the audio input control.

## Pairing indicator

When the device has a saved pairing **and a registered Muse Link**, the Pair
button reads **PAIRED**, uses grey colours and is disabled. Touching it cannot
cancel the current voice turn, clear its captions or open pairing instructions.
This is not merely a colour change: the touch hit-test uses the same predicate.

The button returns to active **PAIR** when disconnected or unpaired. Wi-Fi
association or a Bluetooth central by itself does not establish an authenticated
Muse Link, so neither alone disables Pair. A connection change during a held
contact cannot turn that old contact into a Pair press; release and tap again.
A real on-screen secure pairing-confirmation prompt remains independent and
still requires a fresh physical touch.

Scrolling and voice upload buffering are unchanged. The paired device now keeps
BLE setup-only and silent normally; an explicit offline Pair window still works.
No persistent Bluetooth gadget is served. This changes no stored identity or
pairing and does not delete a phone-local cached accessory record; see
[BLUETOOTH_PRESENTATION.md](BLUETOOTH_PRESENTATION.md). Numeric serial
`pair_button_disabled` readback exposes only the indicator state.

Before this change, a real 0.4.3 voice retest completed with transcription and a
347-character reply, zero PCM/FIFO/HAL drops and a 158,068-byte queue peak. That
peak exceeded the old 131,072-byte ring. The owner confirmed it works; caption
input also registered gestures and position changes. Further physical scroll
coverage and cold power-cycle testing remain separate from this button update.
