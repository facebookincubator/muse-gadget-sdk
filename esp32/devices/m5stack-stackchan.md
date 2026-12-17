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
- **Listening (`MUSE_MODE_LISTENING`):** Tilts slightly upward toward the user (`Pitch +25`) with gentle nodding.
- **Thinking (`MUSE_MODE_THINKING`):** Curious tilted head posture (`Yaw ±25`, `Pitch +20 ± 12`) simulating active contemplation.
- **Speaking (`MUSE_MODE_SPEAKING`):** Conversational nodding and tilting modulated in real time by voice energy levels (`muse_state_level()`).
- **Pitch Stall Protection:** Polls SCS0009 feedback (position, load, and current) during pitch motion and dynamically tightens runtime limits if a mechanical stall is detected inside the fixed window. Every goal is clamped to that window (pitch 636–880, yaw 200–720) where it is sent.

### 2. Auto-Torque Battery Conservation
Feetech bus servos consume ~300–500 mA when holding PID position. To ensure long battery runtime and prevent servo heating:
- When the robot enters `MUSE_MODE_IDLE`, servos settle in center for ~1.4 seconds before **automatically releasing holding torque** (`scs_set_torque(false)`).
- Released servos stop drawing holding current (servo power stays on).
- Active torque instantly re-engages the moment the user initiates listening, thinking, or speaking.
- On low battery (≤ 20% or ≤ 3500 mV on battery power), servo torque is released and base LEDs turn off automatically.
- While the screen is asleep (or the robot is powering off), torque is released and the LEDs are off, and nothing is written to the servos or LEDs until it wakes.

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
