# GIGA UI controls (0.6.0)

The right-hand column holds three controls, top to bottom.

- **CALL** (green, with a handset icon) starts a live call with the Muse app
  over Bluetooth.
  - It shows amber **CALLING** until the phone answers; a tap then cancels the
    call.
  - Once connected it turns red **HANG UP**, with a hang-up icon, and a tap ends
    the call.
  - It is grey and inert until the board is set up, and in a build without the
    musegadgets service (`GIGA_BLE_GADGET=0`).
  - Starting a call cancels a voice note being recorded or sent.
- **PAIR / PAIRED**: see below.
- **HOLD TO TALK** (the grey circle):
  - Hold until prompted, and release to send.
  - While a call is connecting or live, the hold talks into the call.
  - Otherwise it records a Wi-Fi voice note as before. A tap on a busy note
    abandons it, and continuing the hold starts a new one.

During a call the canvas shows "Calling..." over the dimmed avatar, then the
phone's live avatar video at 2x with the call's subtitles. If the phone sends no
picture for 5 seconds, the board draws your own avatar locally, moving with the
reply's voice, and notes that the phone's video is paused. A short banner says
how a call ended. Tapping the avatar outside a call still plays the HAPPY bounce.
The earlier IDLE / THINK / HAPPY demo buttons are gone.
[LIVE_CALL.md](LIVE_CALL.md) describes the call path.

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

Scrolling and voice upload buffering are unchanged. With the default gadget
profile a set-up board advertises musegadgets and keeps its phone's link for
calls; with `GIGA_BLE_GADGET=0` it stays setup-only and silent normally. An
explicit Pair window works in both; see
[BLUETOOTH_PRESENTATION.md](BLUETOOTH_PRESENTATION.md). Numeric serial
`pair_button_disabled` readback exposes only the indicator state.

Before the 0.4.6 button update, a real 0.4.3 voice retest completed with
transcription and a 347-character reply, zero PCM/FIFO/HAL drops and a
158,068-byte queue peak. That peak exceeded the old 131,072-byte ring. The owner
confirmed it works; caption input also registered gestures and position changes.
