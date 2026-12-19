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

# AI Toy (AIT1) camera

Muse can take a picture with the toy's camera: it calls the gadget's
`camera.capture` command, the gadget saves the JPEG in Muse's files and answers
with its path. Code: `components/aitoy_camera`; the command path under it is
`components/mg_cmd`.

The command is a build option, `CONFIG_MG_CAMERA_COMMAND` in
`projects/aitoy/ap/Kconfig.projbuild`: off by default, as the ESP32 SDK's
camera options are, and turned on in the AI Toy's
`projects/aitoy/ap/config/bk7258_ap/defconfig`. Without it the gadget
registers no camera command; the `cam?` and `cam probe` console words stay.

## Hardware

The board's DVP camera connector takes a GC2145 module (2 MP); the SDK's sensor
auto-detect also knows the GC0308, GC0328C, HM1055, OV2640 and SC101. JPEG
comes from the BK7258's hardware encoder.

| Signal | Pin | |
|---|---|---|
| DVP_PWR_CTL | P49 | enables the camera's 2.8 V and core regulators; pulled down: off at boot |
| DVP_RST | P28 | the sensor's reset |
| PWDNB | - | strapped low: on whenever powered |
| SCCB (I2C) | SCL P42, SDA P43 | the SDK's simulated I2C 0 (`CONFIG_SIM_I2C0_SCL_GPIO`, `CONFIG_SIM_I2C0_SDA_GPIO`, `CONFIG_DVP_CAMERA_I2C_ID=2`) |
| MCLK, PCLK, HSYNC, VSYNC | P27, P29, P30, P31 | |
| D0-D7 | P32-P39 | |

## A capture

The camera is powered only while it takes a picture:

1. The eyes show the camera indicator (a camera on a green disc, right eye;
   it lights a dark screen) and the red LED comes on, before the sensor
   powers. If the indicator isn't on a lit panel within 400 ms, the capture
   fails (`the camera indicator didn't show`) and the sensor stays off.
2. P49 high, the SDK's DVP controller opens the sensor (MJPEG, 20 fps up to
   864x480, 15 fps above), the encoder gets a size window for the quality.
3. Frames are skipped for 700 ms while exposure and white balance settle, then
   each frame's mean brightness is read from its JPEG; the first frame that
   holds steady is kept (1.5 s at most).
4. Everything is closed and powered off, the pins left so nothing drives the
   unpowered sensor; the indicator and the LED go off.

Buffers are in PSRAM (three frames during a capture: about 300 KB at 640x480,
950 KB at 1600x1200); a capture that would leave less than 512 KB free is
refused. Audio, Bluetooth and the eyes keep running during a capture.

## camera.capture

- Params, all optional: `width`, `height` (the nearest size the sensor takes:
  480x320, 480x480, 640x480 default, 800x480, 864x480, 1280x720, 1600x1200),
  `quality` 1-100 (default 50). Timeout 60 s.
- The picture is uploaded to Muse's files (`POST /fs/upload` on the device
  session) as `workspace/devices/camera/<name>-<UTC yyyymmdd-hhmmss>Z.jpg`
  (`-boot<ms>` before the phone has set the clock), and the result names it:
  `{"format":"jpeg","path":"workspace/devices/camera/...jpg","width":640,"height":480,"bytes":20112,"luma":96}`.
  `luma` is the mean brightness 0-255; under about 40 is a dark room or a
  covered lens.
- When the upload can't go, a small picture (under 12 KB, 480x320 at falling
  quality) comes inline instead:
  `{"format":"jpeg-base64","width":480,"height":320,"bytes":9876,"data_base64":"...","luma":96,"note":"not saved to your files (...); sent inline"}`.
- The picture goes only to a central that passed this connection's token
  proof, or to the owner's Muse over the toy's own Wi-Fi session; it is checked
  when the call comes and again before the picture leaves (`camera output needs
  this connection's token proof`). A console's `cmd camera.capture` is the
  device's own call: its picture goes only to Muse's files. Bench builds open
  it to any central.
- A call that ended or whose owner changed (a re-setup, a Forget, an unpair)
  takes no picture: it is checked before the indicator, as the sensor powers
  and before each smaller inline picture (`cancelled: the call ended or the
  gadget's owner changed`), and a picture taken for a former owner never goes
  up (`the gadget's owner changed: the picture was dropped`).
- A host's 1200-baud restart (docs/storage.md) is refused while a capture
  runs, and none starts once it is decided (`the gadget is restarting`).
- Other errors: `busy: the camera is taking another picture`, `no camera sensor
  answered`, `the sensor doesn't take this size`, `no good frame in time`, `not
  enough memory for the picture`.

## Console words

On the UART shell (`cam ...`, or `ap_cmd cam ...` from the CP's) and the
Nordic UART line console. In a release build the Nordic UART takes them only
from a central that passed this connection's token proof: before it, it takes
only `mg`, `ota?` and `wifi?` and answers anything else
`@? <word>: proof required`.

| Word | What |
|---|---|
| `cam?` | state, sensor and its id, counts, the last capture |
| `cam probe` | powers the sensor, reads its id, powers it off: `@cam probe ok: sensor gc2145, id 0x2145`; a Nordic UART line's goes only for the owner it came under |
| `cmd camera.capture [width=W] [height=H] [quality=Q]` | runs the Muse command on the device (components/mg_cmd): the picture goes to Muse's files when a device session is open, and the console prints the answer's size (a bench build: its start); over the Nordic UART a release build runs `cmd` only for a central that passed the token proof, and the call ends with the owner it came under, as Muse's |

The same words in every build: no console word or network port hands out a
picture.

## Muse commands on this board

`camera.capture` is one entry of the gadget's command table
(`components/mg_cmd/include/mg_bk_cmd.h`), which the gadget registers with its
Muse VM over the device session (through the Muse app, or the toy's own Wi-Fi
session), the way the ESP32 boards do (`esp32/AGENTS.md`, "Adding a command").
Any component can add one:

```c
#include "mg_bk_cmd.h"   /* PRIV_REQUIRES mg_cmd json */

static void read_cmd(uint32_t call, const cJSON *params, void *arg)
{
	mg_bk_cmd_ok_copy(call, "{\"motion\":{\"x\":0.01,\"y\":-0.02,\"z\":0.98,\"unit\":\"g\",\"age_s\":0}}");
}

static const mg_bk_cmd_t SENSORS = {
	.name = "sensors.read",
	.description = "Read the toy's motion sensor: acceleration in g. Returns ...",
	.params = "{\"optional\":{\"which\":{\"type\":\"string\",\"description\":\"motion\"}}}",
	.fn = read_cmd,
};

void my_start(void) { mg_bk_cmd_register(&SENSORS); }
```

- The handler runs on the protocol's worker with its lock held: never block in
  it. Answer exactly once, now or later from any task (`mg_bk_cmd_ok`,
  `mg_bk_cmd_ok_copy`, `mg_bk_cmd_error`); slow work runs on its own task, as
  the camera's does.
- Validate `params` yourself; nothing checks them against `.params`.
- Mic or camera output: check `mg_bk_cmd_output_ok()` when the call comes and
  again right before the output goes.
- Files for Muse (a picture, a recording) go up with
  `mg_bk_cmd_call_request(call, "POST", "/fs/upload", ...)` and the answer
  names the path; never a large base64 payload. On -6 (the call is gone or
  its owner changed) drop the media: nothing goes. Before slow work or
  powering a sensor for a call, check `mg_bk_cmd_left_ms(call) > 0`. Keep
  `mg_bk_cmd_request` for the device's own work with its own lifecycle.
- Keep descriptions short and plain: Muse decides from the description alone
  when to call a command, and the whole registration stays under 16 KB
  (`MGC_REGISTER_MAX`).

## Check it

- Host: `components/aitoy_camera/host/run.sh` (plain `cc` and `python3`;
  `ffmpeg` for the brightness check, skipped without it): base64 and the
  inline payload, the upload's path and multipart body, the result's path
  escaped for JSON (the VM names it), the mean luma against ffmpeg's decode.
- Board: `cam probe` names the sensor and shows the camera indicator while it
  runs; asking Muse "take a picture with my AI Toy" saves a picture to Muse's
  files and Muse describes it.
