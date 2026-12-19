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

# AI Toy (AIT1) motion: vibration, accelerometer, status LEDs, power off

The toy's vibration motor, its accelerometer, the red and green status LEDs
and power off, in `components/aitoy_motion`: the board files, a portable core
(`core/`, host-checked) and the shared haptics core
(`esp32/components/muse_gadget_ble/haptics`, built in place), which this
component drives the way `mg_ble.c` does on the ESP32 boards.

## Hardware

| Part | Pins |
|---|---|
| Vibration motor | a 10 mm coin motor (ERM) on CN10, fed from LDO_3V3 through R46 (15 ohm) with D8 across it; **P9** (PWM0 channel 3) switches it through R51 into Q2 (MMBT3904) |
| Accelerometer | Silan SC7A20H (LIS3DH-style registers) at I2C address 0x18 on **I2C0: P20 SCL, P21 SDA**, INT1 on **P48** (active low). P42/P43 are the camera's bus |
| LEDs | **P40** red (LED3), **P41** green (LED4), high = on. These pins have no PWM: the LEDs are on or off |
| Power key, charger | S2 (KEY2) on **P12**; 5V_DET on **P51** (USB power); FULL_DET on **P26** (low = charged) |

## Vibration

The gadget offers the motor to the Muse app through the haptics protocol
(`mgcommands.h`, Haptics): `haptics_actuator` (setting 15: an ERM with
strength and timing lists, 30 ms shortest pulse, 10 strengths),
`haptics_enabled`, the `ptt_buzz_*` settings, and the device actions
`haptic_play` / `haptic_stop` with their statuses.

- **Drive:** 20 kHz PWM, above hearing. Strength 1-100 % maps onto 30-70 %
  duty: 30 % is the weakest that spins the motor, 70 % the cap (LDO_3V3 also
  feeds both eye panels). The gadget's own cues use `ptt_buzz_volume_percent`.
- **Safety:** the haptics core refuses an on step over 500 ms, a pass over
  5 s and a request over 10 s, and keeps two duty budgets (5 s on in 10 s,
  20 s in a minute). The board adds a timer that turns the motor off 600 ms
  after an on step nothing ended, so a stalled task can't leave it running.
- **Gates:** nothing plays while a firmware update is received or installs,
  on battery at 10 % or less, or in a talk turn (only the talk buzz plays
  then). A
  client's pattern needs `haptics_enabled` and stops at the disconnect, before
  another central can connect.
  Patterns run on the motion task, never in the Bluetooth or audio path.
- **The gadget's own cues**, and only these: the talk-threshold buzz when a
  push-to-talk turn opens (`ptt_buzz_duration_ms`, at most 500 ms) and one
  50 ms tap when a setup confirmation registers. `vib on|off` turns both off
  or on (saved); while a client is connected they also need its
  `haptics_enabled`.
- **Tests:** the `vib` words play presets or pulses through the shared test
  module (`mg_haptic_test.h`). A test skips `haptics_enabled` and nothing
  else: the core's limits and gates still apply. Any key stops a test that
  plays. They are in every build: they only buzz the toy itself.

## Accelerometer

The sensor runs at 100 Hz in low-power mode, +-4 g. Its own engines raise
INT1 for a double click on any axis and for motion (any axis past 128 mg,
high-pass filtered). Nothing polls at rest: after an interrupt the motion
task reads the sensor every 20 ms until the toy has been still for 2 s.

**Axes.** Board axes are as a person facing the eyes sees the toy standing:
+x to their right, +y up, +z out of the screens. The map from the sensor's
axes is saved; the default (`-x+y-z`) fits the dev board. To work it out on
another mounting: stand the toy upright and still, `motion cal up`; lay it
face up and still, `motion cal face`. `motion map -y+x+z` sets one by hand.
A Nordic UART line whose owner changed since it came saves no map (the
check and the write in one hold of the owner lock).

**Readings:** orientation (`upright`, `upside_down`, `face_up`, `face_down`,
`on_left_side`, `on_right_side`, `tilted`; a new one counts after 300 ms),
tilt from upright, lean right/left and back/forward in degrees (from
low-passed gravity), acceleration in g, moving or still and for how long.

**Gestures:**

| Gesture | Detected as | Does |
|---|---|---|
| Double tap | the sensor's double-click engine, one per 400 ms | lit eyes: the happy bounce (idle faces); dark eyes: they light |
| Shake | 4 alternating peaks past 0.8 g on one axis within 1.5 s | the eyes light and bounce |
| Raise | after 10 s at rest, a 25 degree turn within 1.5 s of moving | the eyes light |

A gesture never confirms a pairing: only the confirm key does.

**Eyes follow the tilt.** Standing (up to about 70 degrees from upright),
both eyes ease toward the lean: up to 9 px sideways, 7 px up or down. Lying
down they look straight out. `motion eyes off` stops it.

### Muse command: sensors.read

Registered with the device session's command table (`components/mg_cmd`).
The payload has each reading as `{value, unit, age_s}`; the sensor is read
first when the last reading is over 1 s old. A sensor that never answered
gives the error `no_readings`.

```json
{"orientation":{"value":"upright","unit":"pose","age_s":0},"tilt":{"value":6,"unit":"deg","age_s":0},
 "lean_right":{"value":1,"unit":"deg","age_s":0},"lean_back":{"value":6,"unit":"deg","age_s":0},
 "accel_x":{"value":-0.02,"unit":"g","age_s":0},"accel_y":{"value":0.98,"unit":"g","age_s":0},
 "accel_z":{"value":0.10,"unit":"g","age_s":0},"motion":{"value":"still","unit":"state","age_s":0},
 "still_for":{"value":42,"unit":"s","age_s":0},"double_taps":{"value":1,"unit":"count","age_s":0},
 "shakes":{"value":0,"unit":"count","age_s":0},"raises":{"value":0,"unit":"count","age_s":0}}
```

`motion json` prints the same payload on the console.

## LEDs

| LED | Shows |
|---|---|
| red | **solid while the mic or the camera is live**: the privacy light, over everything else. Otherwise an 80 ms flash every 30 s on battery at 10 % or less |
| green | charging (USB, not full): 1.5 s on, 1.5 s off; charged: solid; the Muse app connecting on battery: two short flashes; otherwise dark |

The red LED follows the mic dot (`aitoy_leds_mic`) and the camera
(`aitoy_leds_privacy`); either lights it, at once. The charger pins are read every second, so a plug-in shows at
once. In a release build nothing can force the LEDs; a bench build's
`led red|green on|off|auto` can, for board checks.

## Power off

- **How:** hold S1 + S3 for 3 s (the "Hold to power off" ring from 0.6 s),
  the `power.off` word, or the Muse app's `power_off` device action.
- **Not while an update installs** (verifying through committed):
  `@power.off: an update is installing: not now`.
- **Only for the owner it was asked under:** one asked before an owner
  change (a re-setup, a Forget, an unpair) isn't done after it (`@power.off:
  asked before an owner change: not done`), and a Nordic UART line whose
  owner changed since it came is refused. From its owner check to the
  restart no owner change can land: they wait for the same lock.
- **What happens:** the eyes shut at once, the motor, the LEDs (but the red
  privacy light while a capture or the mic still runs) and the accelerometer
  stop, the phone is let go, and the chip restarts into a boot that does
  nothing but arm the wake sources and enter deep sleep (so the audio and
  video power domains, the Bluetooth controller and the buses are idle). If a
  wake source doesn't register (three tries each), or deep sleep doesn't
  start within 5 s, the toy restarts normally instead.
- **Wake** (a fresh boot): S2 (P12), or a USB plug-in (5V_DET rising; a toy
  powered off while on USB stays off until it is unplugged and plugged in
  again). A bench build also wakes on the RTC, after 120 s or the time
  `power.off <secs>` gives (10-3600) for that one power off.

## Console words

On the UART shell (`ap_cmd <word>`), the Nordic UART line console and the USB
console. Replies are log lines (tag `motion`). Settings marked saved are kept
in flash; the rest are RAM only. In a release build the Nordic UART takes them
only from a central that passed this connection's token proof: before it, it
takes only `mg`, `ota?` and `wifi?` and answers anything else
`@? <word>: proof required`.

| Word | What | Builds |
|---|---|---|
| `vib <tap\|double\|long\|ring\|success\|error\|MS> [PCT]` | a vibration test: a preset or a pulse of MS ms, at PCT strength | all |
| `vib stop`, `vib on\|off`, `vib?` | stop a test; the gadget's own cues (saved); status: gates, duty, strength, safety stops | all |
| `motion?` | pose, tilt, readings, counters, map | all |
| `motion log on\|off` | a line every 250 ms while moving, and pose, moving and still events | all |
| `motion eyes on\|off`, `motion tap N`, `motion regs`, `motion json` | the eyes follow the tilt; the double-tap threshold (1/32 g steps); the sensor's registers; the sensors.read payload | all |
| `motion map [+x+y+z]`, `motion cal up\|face` | the sensor's axes on the board (saved) | all |
| `led?` | both LEDs and why | all |
| `led red\|green on\|off\|auto` | force an LED on or off, or back to automatic | bench |
| `power.off` | power off | all |
| `power.off <secs>` | power off, waking on the RTC after secs | bench |

A release build answers the bench words `... is a bench build word`.

## Check it

- **Host:** `components/aitoy_motion/host/run.sh` (plain `cc`, `CC=` to
  change; ASan/UBSan where they run, else it says they were skipped): the
  axis maps and calibration, the sensors.read payload, the privacy light's
  precedence, the motor's duty cap, and the power off across an owner change
  (`aitoy_power.c`: one asked under a former owner isn't done, and a commit
  waiting while it runs lands only after it), and the map words across one
  (a former owner's Nordic UART line writes nothing). The haptics
  core's limits and gates
  have their own tests with the ESP32 SDK.
- **Board:** the boot log shows `vib: motor on P9 ...` and `motion: SC7A20 up
  ...: <pose>`. `vib long` buzzes for 0.4 s. `motion?` reads `face_up` with
  z near 1 g lying face up, `upright` with y near 1 g standing. `led?` reads
  `red on (privacy)` during a push-to-talk turn. `power.off` shuts the eyes
  and S2 brings the toy back.
