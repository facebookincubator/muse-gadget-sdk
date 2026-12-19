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

# AI Toy (AIT1) eyes UI and keys

The avatar's two eyes on the board's two round 160x160 GC9D01 panels, read as
one character, and the board's three keys. Code: `components/aitoy_ui`; what
each key does: `on_key()` in `components/muse_gadget/mg_bk_board.c`.

![every state, rendered on the host from the firmware code](ui/contact_sheet.png)

Animation frames: [ui/animations.png](ui/animations.png). Both pictures come
from the host renderer (below).

## Hardware

| Part | Pins |
|---|---|
| Left eye (panel 0, as a person facing the board sees it; the schematic's LCD2) | SPI0, D/C P7, reset P6 |
| Right eye (panel 1, LCD1) | SPI1, D/C P5, reset P45 |
| Backlight, both panels | P25, PWM5 at 20 kHz (plain on/off if the PWM doesn't start) |
| S1 (KEY1, left) / S2 (KEY2, middle) / S3 (KEY3, right) | P13 / P12 / P8, active low, internal pull-ups |
| RST | the chip's reset, not read by the firmware |

The panels come up through the Beken SDK's GC9D01 driver
(`lcd_device_gc9d01`, its own init sequence); the UI adds only sleep, wake
and rotation commands. Frames are RGB565 stored high byte first
(`AIT_FB_SWAP`), two 51,200-byte buffers in PSRAM; both panels' DMA run at
once. P12 (S2) is the deep-sleep wake pin. P8 (S3) is also PWM2's default pin:
nothing may start PWM channel 2.

## The eyes

Each panel is one eye: a tall rounded rectangle in Muse's mode color with a
white shine at its upper left, on black. Where text has to show, the right
eye becomes the text panel and the left eye stays the character and looks
toward it.

| Element | Where | Size |
|---|---|---|
| Eye | each panel, center (80, 90) | 86 x 104 px, corner 36, shine 10 |
| Status line | top arc of the right eye, 6 px from the glass: the link slot and the battery (the left eye has none) | battery 19 x 10 |
| Text | right eye (captions, the name, a prompt's action side) | Montserrat, capitals 10-16 px, 10 px from the glass |
| Mic dot | left eye at about 4:30, 4.5 px in from the glass | 19.5 px (2.2 mm), #E53935, 1.5 px dark edge |
| Camera indicator | right eye at about 7:30, the mic dot's place mirrored | 24 px green disc (#2FC55A), dark edge, a white camera |

Eye colors: idle #C7A4FF, listening #8FDCFF, thinking #FF9CF0, speaking
#9FF5CF, error #FF6B6B, boot #CFE0FF. Dark only: boot and the mic dot are
never themed.

The text is Montserrat Medium and SemiBold (SIL Open Font License 1.1) and
the glyphs Material Icons (Apache-2.0), subset into 4-bit masks:
`ait_font.c` and `ait_cam_icon.c` take 46,622 bytes of flash (46,326 and
296). The eyes need them, so they are always built in.

### States

| State | Left eye | Right eye | Ends |
|---|---|---|---|
| `BOOT` | eyes open from a line, a blink; no status line | same | 1.4 s, then home |
| `NOT_SET_UP` | idle eye that glances at the name | "Add in Muse app" over `AIT1-XXXXXX` | the link |
| `PAIR_CONFIRM` | "Pair with Muse?" | link glyph in a disc, "Press S3 to pair" (a re-setup) or "Press any key to pair" (a first setup) | the protocol |
| `PAIRED` | same | green disc and check, "Paired" | 2 s, then home |
| `CONNECTING` | idle eyes that look around (set up, no app ready) | same | the link |
| `IDLE` | slow blinks, an occasional glance | same | the protocol |
| `LISTENING` | a little larger, looking straight out; the mic level opens them wider | same | the protocol |
| `THINKING` | narrowed, looking up and to the side, drifting slowly | same | the protocol |
| `SPEAKING` | height pulses with the speaker level (a steady pulse when no level comes for 400 ms) | same | the protocol |
| `FINISHED` | happy crescents with a small hop | same | 1.6 s, then home |
| `ERROR` | red, worried lids, a short shake | same, or a caption | 2 s, then home |
| `OFF` | lids shut in 220 ms, then dark (power off accepted) | same | screen on |

SAFE mode (docs/ota.md) doesn't start the eyes: the panels stay dark, so no
key confirms a pairing prompt there, and the S1 and S1 + S3 holds do nothing.

"Home" is `NOT_SET_UP` without a stored setup, else `IDLE` with a phone
linked, else `CONNECTING`; `aitoy_ui_set_link()` moves a resting face between
them. The board maps the protocol onto the states (`mg_bk_board.c`): a
capture is `LISTENING`, Muse's thinking, responding, done and error
assistant states are `THINKING`, `SPEAKING`, `FINISHED` and `ERROR`, and a
capture's end with no assistant state yet is `THINKING`.

### Overlays

- **Mic dot**, exactly while the mic captures for the app.
- **Camera indicator**, exactly while the camera is powered.
- **Warning** on the right eye: "Installing, don't remove" while a firmware
  update checks and installs, then "Restarting"; "Reset not done" for
  3 s when an S1 reset is refused (docs/storage.md); and "Storage fault" for
  10 s whenever the not-set-up face comes back after an unpair or a setup
  commit's journal couldn't write its flash (docs/storage.md, A storage
  fault). It owns the screen: it
  draws over every face, captions, a hold ring and a pair prompt, lights a
  dark screen and keeps it on, and `ui test` waits while it's up. A pair
  prompt waits under it, not shown and so not armed; one that was already
  shown counts as hidden from the moment the warning is set, before its
  frame (a press dismisses it), and as shown again once its frame lands
  after the warning.
- **Pair prompt**: `PAIR_CONFIRM`'s screens over every face while Link
  setup waits for a press, a closed face included (the state underneath goes
  on); only a warning covers it. It lights a dark screen, and
  `ui test` waits while it's up. A same-connection takeover keeps the
  prompt on the eyes and its stamp, as the shared core does; any other new
  prompt starts unshown.
- **Caption** on the right eye, 2.5 s by default; the left eye looks at it.
  The update's other steps show as captions: "Updating N%", "Update stopped"
  (hidden while a pair prompt is up).
- **Hold ring** for long key gestures (right eye): the power or link glyph in
  a disc, a ring that fills by itself up to the gesture's total, "Hold to
  power off" or "Hold to reset pairing". It lights a dark screen. A ring that
  gets covered (a pair prompt or a warning, from before its first
  frame on, a dark screen, a frame that didn't reach the panel), or that
  would start under one, is gone for that gesture: it stays off until the
  keys are let go, and the gesture does nothing when its time comes.
- **Tap bounce**: happy crescents for 1.2 s on the waiting eyes (idle,
  connecting, not set up); taps during it don't restart it.
- **Status line** (right eye): the link slot (the
  muted speaker at volume 0; else Bluetooth, solid while a phone is linked;
  else Wi-Fi, solid when joined, with 1-3 lit arcs: -60 dBm and up 3, -72 and
  up 2, else 1; else flashing once a second: the Wi-Fi fan while joining, the
  Bluetooth glyph while advertising); the battery, red at 15 % and below
  without a charger, a bolt while charging.
- **Outside face**: an avatar or an animation from the SD card
  (`aitoy_ui_set_face_source()`, docs/storage.md) stands in for the drawn
  eyes while the face rests in `IDLE` or, with no phone linked, `CONNECTING`
  (a Home Link picture shows with the phone away, as on the ESP32); the status
  line and the indicators draw over it.

### The mic dot and the camera indicator

They are privacy indicators, and the UI keeps them visible whenever they are
due:

- They draw last, over everything on their panel: every state, prompts,
  captions, hold rings, an outside face, a closed face (`OFF`) and the
  orientation pattern (`ui test`).
- A capture or a powered camera lights a dark screen, and keeps it lit:
  `aitoy_ui_screen(false)` or a closing face takes effect only once both have
  ended.
- `aitoy_ui_wait_mic_dot()` returns once a frame with the dot is on a lit
  panel; outbound audio waits on it (docs/audio.md). `aitoy_ui_wait_camera()`
  does the same for the camera indicator; the camera doesn't power the
  sensor until it returns true, and gives up after 400 ms (docs/camera.md).
- No console word in a release build can set, hide or fake either one.

The board's red LED is on while a turn listens (`aitoy_leds_mic()` in
`mg_bk_board.c`, from the 250 ms hold on; the dot comes on at the
touch-down) and while the camera is powered (`aitoy_leds_privacy()` in the
camera).

### Motion and timing

Every state change eases over 220 ms (position, size, lids, color; a change
of shape closes the old eye and opens the new one).

| What | Timing |
|---|---|
| Frame while anything moves | 33 ms (30 fps) |
| Blink | 190 ms (70 closing, 30 shut, 90 opening), every 2.6-5.2 s |
| Glance | 160 ms each way, held 0.9-2 s |
| Level smoothing | rise 50 ms, fall 220 ms (time constants) |
| Caption | 2.5 s |
| Boot / finished / error / paired | 1.4 s / 1.6 s / 2 s / 2 s, then home |

Nothing is redrawn while the picture is still: the scene works out the time
of its next change (a blink, a glance, a flash, a timeout)
and the UI task sleeps until then or until a setter wakes it. A panel is sent
only when its picture differs from the one it shows, or when the mic dot or
the camera indicator changed since its last frame (drawn again without
counting the picture on it as gone). A frame that doesn't complete on a
panel counts as not shown (the indicators and the pair prompt wait for the
next one), and that panel's driver channel is set up again before its next
frame, so the failed transfer can't complete a later one: at once, then
0.5 s later, doubling, and after six tries the panel stays dark until a
restart. A channel counts as up only once its init took a DMA channel of
its own (the driver makes its completion semaphore first, so a frame's
wait then answers only for that channel's completion) and a first frame
completed on it; an init that took none leaves the panel dark until a
restart, never set up again. The SDK doesn't say which channel an init
took, so this is read from a count of that DMA user's channels around the
init: another task taking or freeing one meanwhile (the SDK's DMA copies
and the camera's YUV path use it) can hide a failed init, or make a good
one look failed.

## Keys

The debouncer (`aitoy_keys.c`, `ait_keys_core.c`): a falling edge wakes a
poller that samples every 5 ms until every key is settled again (up for 20 ms
of samples); a press and a release are each debounced 20 ms, and no hold mark
comes once a release begins (a contact drop under 20 ms ends nothing and
starts no new press); each event carries the time of the first sample that saw
it (the AON clock, as push-to-talk reads it; a press keeps its first down
sample through a bounce under 20 ms), the time held and the keys down, and a
press also its key's `up_seq`: the pairing prompt's showing at the last
sample before the press that read the key up with its debounced state up (0
while no prompt is on the lit eyes). Hold marks at 250, 600, 3000 and
10000 ms; a key down for 60 s reports stuck once, and while only stuck keys
are down the poller looks every 200 ms (or at another key's edge), settling
the other keys for 20 ms each time.

What the keys do (`on_key()` in `mg_bk_board.c`):

| Key | Press | Hold |
|---|---|---|
| **S2** | a tap under 250 ms sends nothing; the waiting eyes (idle, connecting, not set up) bounce | talk: hold to talk to Muse, release to send (docs/audio.md, Push-to-talk) |
| **S1** | volume down 10, on the release of a press under 600 ms | held alone, 3 s: the "Hold to reset pairing" ring; 10 s: reset pairing (the stored setup, the saved Wi-Fi networks and the owner's files on the card are erased, docs/storage.md, and the owner's settings go back to their defaults), only if the ring showed all along. Refused while a settings copy can't be read, an earlier commit's journal won't close, the reset can't be recorded or whether an unpair is under way can't be read: the setup stays, the log says why and the eyes show "Reset not done". Once recorded it always finishes: a step that doesn't take is done again after a wait that doubles from a second up to a minute, and a restart finishes it at boot. Held while an unpair is under way, it makes that unpair a reset (the settings and the card go too) |
| **S3** | volume up 10, the same way; the confirm key the pair prompt names | 2 s while powering on or resetting: SAFE mode (docs/ota.md) |
| **S1 + S3** | | 0.6 s: the "Hold to power off" ring; 3 s: power off (the eyes shut, then deep sleep; S2 or a USB plug-in wakes it), only if the ring showed all along. Letting go of either key earlier cancels; neither key steps the volume. |
| **RST** | resets the chip | |

- While a pair prompt is up, a key press belongs to it, and counts only once
  the prompt is on the lit eyes and the press began after it got there
  (`xplat/mg_link_setup/INTEGRATION.md` section 5): when its frame lands the
  eyes hand the keys Link setup's showing, and the keys' next sample is the
  baseline, where every key read up takes it; a key read down there (held, or
  pressed just before) keeps what it had, so its press confirms nothing,
  however late it is reported: release it and press again. On a first setup
  any key confirms; on a re-setup only S3 confirms, and S1, or S2 seen up
  since it showed, dismisses the prompt. A press while the prompt is hidden
  after it showed (a warning over it, a frame that didn't reach the panel)
  dismisses it; when its frame lands again the keys take its showing again,
  with a new baseline, so a key held while it was hidden needs a release.
- A press while a vibration test plays stops the test and does nothing else.

A bench build presses keys over the cable with the `key` word on the wired
consoles (`ait_keys_word.c`): the poller reads the key down as if its contact
were closed, through the same 5 ms sampling, debounce and up evidence as a
finger's press, so the rows above run without a hand.

| Word | What it does |
|---|---|
| `key <s1\|s2\|s3> [ms]` | the key down for ms (120 by default, at most 60000), then up: one press, unless shorter than the 20 ms debounce |
| `key <s1\|s2\|s3> down`, `key <s1\|s2\|s3> up` | the key held down until `up`: hold marks, the 60 s stuck report and a pairing prompt's baseline see it held |

A release build answers `key: a bench build word (tools/build.sh --bench)`
and reads only the GPIOs.

## Console words

`ui` on the wired consoles (the UART shell and the USB serial console). The
Nordic UART doesn't take them (it answers `@? ui ...`). A release build
answers a bench word with `ui <word> is a bench build word`; the bench build
(`tools/build.sh --bench`, `CONFIG_MG_AUTOMATION`) has them all.

| Word | What it does | Build |
|---|---|---|
| `ui` | status: state, screen, brightness, mic dot and camera indicator (due, shown), panel order; frame counters | both |
| `ui stats [reset]` | frame counters: frames, panels sent, wakes with nothing to draw, render and flush time | both |
| `ui keys <1\|0>` | logs every key event | both |
| `ui test <1\|0>` | an orientation pattern on both panels: LEFT or RIGHT, an up arrow, the SPI bus; the indicators stay over it | both |
| `ui swap` | swaps which panel is the left eye, until the next boot | both |
| `ui rot <panel> <0\|90\|180\|270>` | rotates a panel (MADCTL), until the next boot | both |
| `ui state <name>` | sets a state (`boot`, `not_set_up`, ..., `error`, `off`) | bench |
| `ui level <0-100>` | sets the live level | bench |
| `ui mic <0\|1>` | sets the mic dot | bench |
| `ui link <linked> <set_up>` | sets the link and setup flags | bench |
| `ui name <AIT1-XXXXXX>`, `ui key <S1\|S2\|S3>` | the name and the confirm key on the screens | bench |
| `ui batt <pct> [charger]`, `ui vol <0-100>`, `ui wifi <0\|1\|2> [rssi]` | the status line's values | bench |
| `ui cap <text\|->`, `ui bounce`, `ui hold <power\|reset\|none> [total_ms] [held_ms]` | a caption, the tap bounce, a hold ring | bench |
| `ui warn <text\|->` | a warning for 3 s, as an update's (over a pair prompt too: it hides it until the warning's gone); `-` takes it down | bench |
| `ui screen <0\|1>`, `ui bright <1-100>` | screen power (a pair prompt, a warning, the mic dot and the camera indicator keep it on) and backlight brightness | bench |
| `ui demo` | walks every state, 3.5 s each | bench |

## API

`include/aitoy_ui.h` (every call is safe from any task):

- `aitoy_ui_init()`: both panels, the backlight and the UI task (LDO_3V3 on
  first).
- `aitoy_ui_set_state()` / `aitoy_ui_get_state()`, `aitoy_ui_set_level()`
  (0-100, 10-50 Hz is plenty).
- `aitoy_ui_set_mic()` and `aitoy_ui_wait_mic_dot()`,
  `aitoy_ui_set_camera()` and `aitoy_ui_wait_camera()`.
- `aitoy_ui_set_link()`, `aitoy_ui_set_name()`,
  `aitoy_ui_set_confirm_key()`; `aitoy_ui_set_battery()`,
  `aitoy_ui_set_volume()`, `aitoy_ui_set_wifi()`.
- `aitoy_ui_caption()` and `aitoy_ui_caption_fits()` (whether a caption
  shows a text whole: a longer one's pages are broken by it),
  `aitoy_ui_warning()` (a warning that owns the screen) and
  `aitoy_ui_warning_up()`, `aitoy_ui_bounce()`,
  `aitoy_ui_set_hold()`, `aitoy_ui_set_gaze()` (the eyes ease toward the
  toy's tilt).
- `aitoy_ui_screen()`, `aitoy_ui_set_brightness()` (default 80 %),
  `aitoy_ui_screen_is_on()`.
- `aitoy_ui_set_face_source()`: an outside picture for the resting face; the
  UI keeps it in two more 51,200-byte PSRAM buffers, taken the first time one
  draws. `aitoy_ui_clear_face_source(fn)` goes back to the drawn eyes only
  while `fn` is still the source, so one source never clears another's.
- `aitoy_ui_get_stats()` / `aitoy_ui_reset_stats()`, `aitoy_ui_console()`.

`include/aitoy_keys.h`: `aitoy_keys_init(cb, arg)` (the callback runs on the
key task), `aitoy_keys_set_log()`, and the GPIO-free debouncer the host
checks drive.

## Host renderer

```sh
components/aitoy_ui/host/run.sh [OUTDIR]     # default components/aitoy_ui/host/out
```

It builds the firmware's own drawing, scene and debouncer code
(`ait_gfx.c`, `ait_font.c`, `ait_cam_icon.c`, `ait_scene.c`,
`ait_keys_core.c`) for the host with gcc, and needs only the system zlib for
the PNGs (`zlib1g-dev` on Debian and Ubuntu, `zlib-devel` on Fedora). It
writes `anim_*.png`, `contact_sheet.png` and `animations.png` (both eyes side
by side as a person sees them), and exits 0 when every check passes:

- the mic dot (#E53935) and the camera indicator show on every state, with a
  caption, a hold ring or a warning over it, on a closed face and
  over an outside picture, and a closed face goes dark only once neither is
  due;
- the pair prompt counts as shown only once both panels drew it, and not
  after a failed frame; a hold ring under a prompt or a warning, from before
  its first frame on, is spent until its keys are let go; a warning hides the
  prompt until it ends; an indicator's redraw keeps the prompt and the ring
  shown;
- the keys' debounce, the touch-down time an event carries, hold marks
  (none after a release: a 240 ms talk tap, S1 let go at 9995 ms), contact
  drops under 20 ms in a hold (no end, no new press, none dated after a
  prompt), chord and stuck events, and a press's `up_seq`: with nothing
  shown, from the baseline after a gap (a press right after it and 4 s
  later), a key held, first pressed one sample before, bouncing or releasing
  at the baseline, the showing dropped (0) or replaced over a press under way,
  a key never seen up, a stuck key, and the 32-bit wrap.

The pictures in `docs/ui/` are its `contact_sheet.png` and `animations.png`.
