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

# M5Stack Stack-Chan (CoreS3 Edition)

![M5Stack Stack-Chan running Muse Gadget](images/m5stack-stackchan.jpg)

Full board support for the **M5Stack Stack-Chan** desktop robot, pairing the **M5Stack CoreS3** controller with the **Stack-Chan motorized pan/tilt base**.

This port brings Muse's conversational AI presence into a physical robot with expressive pan/tilt head kinematics, pitch stall protection, dynamic RGB LED animations, and battery/power-saving management.

---

## Hardware Overview

| Component | Specification |
|---|---|
| **SoC** | ESP32-S3 (Dual-core Xtensa LX7 @ 240 MHz, 2.4 GHz Wi-Fi 4, BLE 5.0) |
| **Memory** | 16 MB Quad SPI Flash, 8 MB Quad PSRAM |
| **Display** | 2.0-inch 320x240 ILI9342C IPS LCD (Capacitive Touch via FT6336U) |
| **Audio Input** | Dual ES7210 PDM Microphones |
| **Audio Output** | AW88298 1W I2S Class-D Power Amplifier + Internal Cavity Speaker |
| **Power Management** | AXP2101 PMIC + AW9523B IO Expander |
| **Battery** | 550 mAh 3.7V Lithium Battery (integrated inside the robot base) |
| **Servos** | 2x Feetech SCS0009 Serial Bus Servos (UART1 @ 1 Mbps, GPIO 6 TX / GPIO 7 RX) |
| **RGB Lighting** | 12x WS2812C RGB LEDs (controlled via PY32L020 base coprocessor at I2C `0x6F`) |

---

## Features

### 1. Expressive Head Movements & Stall Protection
The pan/tilt servos dynamically reflect Muse's conversational state while staying within M5Stack's recommended safe range (`5°–85°` vertical; `Yaw 460`, `Pitch 690`, pitch clamped to `[636, 880]`):
- **Idle (`MUSE_MODE_IDLE`):** Centers smoothly (`Yaw 460`, `Pitch 690`), settling into a natural neutral stance.
- **Listening (`MUSE_MODE_LISTENING`):** Once the motion task sees listening, it sends no new posture: the head keeps the goals it was last sent, with no tilt or nod (a move already under way finishes). That helps a held `PWR` press or on-screen hold stay under the finger: both are on the CoreS3, which is the head.
- **Thinking (`MUSE_MODE_THINKING`):** Curious tilted head posture (`Yaw ±25`, `Pitch +20 ± 12`) simulating active contemplation.
- **Speaking (`MUSE_MODE_SPEAKING`):** Conversational nodding and tilting modulated in real time by voice energy levels (`muse_state_level()`).
- **Pitch Stall Protection:** Polls SCS0009 feedback (position, load, and current) during pitch motion and dynamically tightens runtime limits if a mechanical stall is detected inside the fixed window; a stall that contradicts the limit on the other side sends that one back to the fixed window, so the two never cross. Every goal is clamped to that window (pitch 636–880, yaw 200–720) where it is sent.

### 2. Auto-Torque Battery Conservation
Feetech bus servos consume ~300–500 mA when holding PID position. To ensure long battery runtime and prevent servo heating:
- When the robot enters `MUSE_MODE_IDLE`, servos settle in center for ~1.4 seconds before **automatically releasing holding torque** (`scs_set_torque(false)`).
- Released servos stop drawing holding current (servo power stays on).
- Active torque instantly re-engages the moment the user initiates listening, thinking, or speaking.
- On low battery (≤ 20% or ≤ 3500 mV on battery power), servo torque is released and the LEDs turn off automatically. A reading with no percentage (the fuel gauge off, or its control not read) keeps the last percentage's verdict until a reading with one, or USB.
- While the screen is asleep (or the robot is powering off), torque is released and the LEDs are off, and nothing is written to the servos or LEDs until it wakes (but a black that didn't go, written again until it goes).

### 3. RGB LEDs (12x WS2812C, two rows of 6)
- **Power:** the LEDs run on the CoreS3's 5 V bus. At boot the board switches it on the way M5Stack's own firmware
  does: the CoreS3's boost (`BOOST_EN`, AW9523 P1_7) first, then its switch onto the M-Bus 5 V (`BUS_OUT_EN`, P0_1),
  precharged with eight short pulses. The AXP2101's DCDC under-voltage power-off is held off meanwhile and, unlike
  M5Stack's script, put back on after (to its power-on value, whatever an interrupted switch-on or another firmware
  left). The hold-off, the restore, the boost and the switch's close and open are read back from the chips; the
  pulses go by their writes' status. Without the bus on, the PY32 takes the colours but the LEDs stay dark. The bus
  then stays on for the whole boot, on battery and with the screen dark too (its standby draw hasn't been measured),
  as with M5Stack's firmware; with no body answering, it goes off again.
- **When it fails:** if the bus can't be switched on, the LEDs stay dark and the firmware carries on without them
  (on USB the head still moves with the bus off; not checked on battery alone). If the body's power can't be
  confirmed (the AXP2101 unreadable in three reads, or the bus not confirmed off or the protection not confirmed on
  after about a second of retries), the servos are told to let go and nothing else drives the body until the next
  boot (the LEDs stay as they were); the firmware goes on starting the screen and voice. In SAFE mode the servos are
  told to let go, the bus is switched off (the boost only once the switch reads open), and the protection goes back
  on if it was left off.
- **Dark when it should be:** with the LEDs powered, they go dark at idle's settle even when torque was already
  off, and stay dark through a boot on a low battery or before the first battery reading.
- **Idle:** Off to conserve battery (saves ~80 mA).
- **Listening:** Glowing soft cyan/blue pulsing.
- **Thinking:** Gentle purple/magenta shimmering glow.
- **Speaking:** Responsive turquoise glow modulated by voice amplitude.

### 4. Dual-Mode Input
- Touch-to-talk: hold the on-screen mic.
- Physical push-to-talk: press the lateral `PWR` button on the CoreS3.

### 5. Muse control of the head and LEDs

The gadget registers three commands with Muse (`CONFIG_MUSE_STACKCHAN_COMMANDS`, on by default; not beside the
opt-in WebAssembly apps, which with them would pass link.register's 8 KB). The motion task plays them, so they keep
the servos' window, the pitch stall protection and the power guards, and the head goes back to its own patterns
afterwards.

| Command | Parameters (default) | What it does |
|---|---|---|
| `stackchan.look` | `yaw` -80 to 80, `pitch` -15 to 55, `hold_s` 0-60 (5), `move_ms` 200-3000 (700) | Eases the head to the pose, holds it, then blends back over 0.6 s |
| `stackchan.gesture` | `name` nod, shake or look_around; `count` 1-5 (2, look_around 1) | Nod about 12 degrees down, shake about 20 degrees each way, look around about 45 degrees each way |
| `stackchan.lights` | `r`, `g`, `b` 0-255; `hold_s` 0-600 (10, 0 ends it) | The 12 LEDs in one colour, at most 168 of 255, then the status colours again |

Numbers are whole. Degrees are from the resting pose: negative yaw turns to Stack-Chan's own left, positive pitch
looks up. A goal past the ranges above (yaw -180 to 180 and pitch -90 to 90 are taken) is clamped to them and the
reply says so (`clamped`); limits a pitch stall has set since can stop the head short of that. Moves queue, four
waiting behind the running one (a fifth answers `busy`); a move's reply gives `starts_in_ms` and `duration_ms` at once,
estimates that don't wait for the head. A look's hold lasts through the gestures queued after it, and a look queued
after it waits it out. A gesture plays around the pose it starts from, with room for its swing inside the window, and
ends there. With torque off a move starts from where the servos say the head is (a servo that hasn't answered
after five tries: from its last goal). A dim colour shows at least the LEDs' dimmest step. `stackchan.look` takes
`{}` for every default; without params it's refused.

A refused command answers `ok: false` with the reason as its error (for example "busy: four moves are waiting
already" or "Stack-Chan is listening"). A dark screen wakes for a move or a colour (not for a colour's `hold_s` 0),
and what was planned before it went dark ends first. The screen going dark (on battery the screen's own timeout,
5 minutes unless set otherwise, so a hold longer than that ends with it), a power-off (from its goodbye on), a low
battery (20 % or less, or 3.5 V or less, on battery) or a missing base ends or refuses them. Colours are refused
when the body's 5 V didn't come on at boot (see the LEDs, above), and both commands when the body's power couldn't
be confirmed. While it listens the head holds still where it is, from the talk press itself (the mic capturing,
before the screen shows listening) to its end, and on builds with calls while a call's microphone is open: head
commands are refused, a move under way or queued ends, and the head's own patterns wait too; the lights still
work.

---

## Building from Source

With ESP-IDF v6.0.3 active:

```bash
cd esp32
./tools/muse/board.sh build stackchan
```

Then flash that build:
```bash
./tools/muse/board.sh flash stackchan /dev/cu.usbmodem2101
```

### Entering Download Mode (If Needed)
If the board does not restart into the bootloader automatically:
1. Connect via USB-C (the base USB-C port is recommended so cable tension does not interfere with motor movement).
2. Press and hold the **RST** button (next to the microSD card slot) for **3 seconds**.
3. Release when the green indicator LED lights up. The device is now in ROM Download Mode.

---

## Provisioning Your SDK Token (Zero-Recompile)

You do **not** need to recompile the firmware to add your private SDK token. The token is stored in NVS over serial:

### Step 1: Obtain Token
Generate your token from [gadgets.muse.ai/settings/sdk-tokens](https://gadgets.muse.ai/settings/sdk-tokens) (begins with `mgst_`).

### Step 2: Send Token Over Serial
Using a serial terminal (115200 baud) or Python:

```python
import serial, time

s = serial.Serial("/dev/cu.usbmodem2101", 115200, timeout=1)
time.sleep(1)
s.write(b">sdk_token=mgst_YOUR_TOKEN_HERE\n")
time.sleep(1)
print(s.read_all().decode(errors="replace"))
s.close()
```

The device will respond with `@sdk_token ok` and restart to use the token; then pair it with Muse.

---

## Hardware Pinout Reference

| Function | Pin / Interface | Notes |
|---|---|---|
| **Servos TX** | `GPIO 6` | UART1 TX @ 1 Mbps |
| **Servos RX** | `GPIO 7` | UART1 RX @ 1 Mbps (Feetech SCS0009 bus) |
| **Base I2C SDA** | `GPIO 12` | CoreS3 internal I2C bus |
| **Base I2C SCL** | `GPIO 11` | CoreS3 internal I2C bus |
| **Base Expander** | I2C `0x6F` | PY32L020 coprocessor (Pin 0 `VM_EN` servo power, Pin 13 12x WS2812C) |
| **PMIC** | I2C `0x34` | AXP2101 Power Management |
| **IO Expander** | I2C `0x58` | AW9523B |
| **Display SPI** | `GPIO 35, 36, 37` | 320x240 ILI9342C |
| **Touch I2C** | `GPIO 12, 11` | FT6336U Capacitive Touch (`0x38`) |
| **Audio Codec** | `GPIO 12, 11, I2S` | ES7210 PDM ADC + AW88298 I2S DAC |

---

## Power & Battery Best Practices

1. **Physical Power Switch:** The Stack-Chan base includes a physical slide switch on the rear/bottom. Ensure it is switched to **ON** to enable battery power and charging.
2. **Connector Seating:** Firmly press the CoreS3 screen unit evenly down into the Stack-Chan base to ensure complete contact across the 30-pin M-Bus connector.
3. **Charging Port:** Connect a 5V/2A USB-C charger directly to the CoreS3 side port (or base port) to charge the 550 mAh battery. Battery percentage and charging indicator are accessible via **Settings → Battery**.

### Screen, low battery and volume

The power is read every 2 s, with the screen lit or dark.

- **USB keeps the screen on.** While the latest reading (the regular one, or a low-battery power-off's own recheck) shows USB (the AXP2101's VBUS), charging or charged, the screen stays on: a dark one lights within a moment, and Display > Sleep now is hidden (a click on it as USB comes does nothing: it's checked against the same reading as it goes to sleep). A bench nap (`>nap`, as if on battery) and a power read that failed (power unknown until the next good one) hold nothing. Display > Sleep when charged is hidden; Display > **Screen timeout on battery** (5 minutes until you pick another) counts on battery only, from the last touch or press, or from the reading that first shows the unplug, a pairing prompt on screen or not. The head stays still while idle (no idle glance). This board's 320×240 screen takes the compact layout, which has no passcode lock.
- **Low battery.** On battery, five good gauge readings in a row strictly below 5 % (about 10 s) power the robot off cleanly: the goodbye, then the AXP2101's power-off. A good reading needs the AXP2101's status, its fuel gauge reading back on and its percentage; the battery voltage is read when it can be and plays no part. Exactly 5 %, a gauge that's off or whose control can't be read, an unknown percentage, a failed read or USB starts the count again. The battery is read again before the goodbye and after it (these rechecks only call the shutdown off or let it go on; they aren't among the five), and at the cut the AXP2101's fuel gauge is checked on, then its percentage read (it cuts only below 6 %), then its status (VBUS) read last, just before the power-off command. Once the shutdown has begun, USB plugged in on the way, a gauge that's off, a percentage of 6 % or more (the cutoff plus 1 %: a gauge back at exactly 5 % doesn't call it off) or a failed read calls the power-off off, as does a motion task that hasn't acknowledged its stop request within 0.5 s. That acknowledgement is the motion task's own, between its servo and LED writes: it says nothing of where the head is or whether the servos have stopped. The power-off goes by the last VBUS sample, which is a sample, not an interlock: USB plugged in between it and the AXP2101 acting on the command isn't seen.
- **A low-battery power-off called off.** The robot stays on. Called off by a recheck, or by the cut's own check (USB, a gauge that's off or at 6 % or more), its caption goes; when the cut fails (a read or the power-off command fails, or the motion task didn't acknowledge its stop), "Couldn't power off" takes the place of its "Goodbye!" (in both cases only while no other caption has been set since, even the same text; one that has stays). A call the goodbye ended stays ended, the display and audio are only taken down by the cut itself, and the next shutdown needs five low readings again. The power key's edges the AXP2101 latched while the power-off held the input task up (the call's end, the goodbye, the motion wait, the half-second after a cut that didn't happen) count for no press (see the power key, below). So a press made during the goodbye can't confirm a prompt: let go and press again.
- **The power key.** A press counts only from a complete read of the AXP2101's key latch (read, then cleared, both without an I2C error), and goes out only if, with that read, its clear and the hold-off update all done, no more than 0.25 s has passed since the last complete read began. After a read or clear that failed, a read later than that (the input task held up), the first read after boot, or a low-battery power-off called off, the latch is drained first: read and cleared, then read again to check it's empty, and no press counts until that succeeds, however long it takes. A release a read saw still ends a press, once, even when the clear after it failed; a failed read reports nothing. The AXP2101's 10 s hold-to-off follows the key (off while PWR is held, whatever the press does (a talk can outlast it), on again at its release); an update of it that fails is tried again at each read until it's taken, and makes up no press or release.
- **Not checked on hardware.** This cut-off has been host-tested only: it hasn't been run down to 5 % on a bench. The gauge's value right after a battery-only cold start (its register resets to 0 %) has not been checked on hardware, and with USB connected the low-battery cutoff never runs.
- **Volume.** The speaker starts at 90 % until a volume is saved, in Settings or from the phone; a saved one always wins.
- **Power off** in Settings works as before, on USB too. Asked for together with a low-battery shutdown, Power off goes first: the low-battery run is ended and its marker for the next boot erased (best effort; a failed erase never holds the power-off up).
