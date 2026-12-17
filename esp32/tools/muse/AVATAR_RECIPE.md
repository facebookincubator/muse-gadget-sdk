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

# Your avatar on your board

A board's default avatar is drawn by `avatar/muse_pixel.c`: a
procedural 64x64 pixel-art renderer with an animation for each state (boot,
idle, listening, thinking, speaking, error, off, and a happy reaction when
you pet it). Your Muse has its own avatar, and it can redraw that avatar as
a new `muse_pixel.c`.

This recipe starts from the default avatar's code, but your avatar should be
your own, with its own name and look. The default avatar is Meta's character,
and the Apache License doesn't grant rights to it.

Your avatar goes in `components/muse/avatar/muse_pixel.c`. When that file
exists, the firmware build and the preview tools use it in place of the default avatar.
The directory is gitignored, so your avatar stays on your machine. To go
back to the default avatar, run `python3 tools/muse/avatar.py --restore default`
(see below).

## The quick way

Plug in the board (one with the full UI that chats over USB: `CHAT_BOARDS` in
`avatar.py` lists them), then run:

```sh
cd esp32
python3 tools/muse/avatar.py
```

It asks your Muse for your avatar through the board, so your computer needs
no token. Then it checks the file, builds the firmware and flashes it. That
takes a few minutes, most of it waiting for Muse. To change the avatar
afterwards, describe what to change:

```sh
python3 tools/muse/avatar.py --edit "make the ears bigger and the eyes green"
```

What it does, step by step:

1. Finds the board on USB and asks it for its state (`>status` on its
   console). It stops if the board isn't on Wi-Fi or can't reach your Muse
   (it needs to be paired in the Muse app, or have a device token), and says
   what to set up.
2. Sends your Muse `tools/muse/avatar_prompt.md` with the current renderer
   attached, as a typed message through the board (`tools/muse/chat.py`).
   Muse replies with a new `muse_pixel.c`.
3. Saves the reply as `components/muse/avatar/last_reply.md`, and checks the
   file in it before touching your avatar. A reply cut off on the way is never
   used. It builds the file on your computer with warnings as errors, runs every
   animation with the address sanitizer, and renders one GIF per animation.
   Then it builds the firmware with the file, with `tools/muse/board.sh build`
   in a copy of this tree (with the `protocols/` and `xplat/` beside
   it that the build reads), reusing your own build's configuration for that board
   (`build-muse-*/sdkconfig`), or the defaults if you have no build of it yet.
   If a check finds an error in the avatar, it sends the errors back to Muse
   and asks for a fixed file, twice at most. Any failure leaves your avatar as
   it was. The first comment in the
   file says what Muse drew, and the tool prints it.
4. Only once it all passes, saves the file as
   `components/muse/avatar/muse_pixel.c` (the file it replaces becomes
   `muse_pixel.c.prev`) and its GIFs in `components/muse/avatar/gifs/`.
5. Flashes the firmware it built and checked. With `--no-flash`, that build
   stays in `~/.cache/muse-gadgets/builds/<checkout>-<cksum>/avatar/firmware-BOARD/`,
   beside your own builds and outside the tree (it holds your SDK token), with
   the hashes of its avatar and app image in `VERIFIED`, and the tool prints
   the command that flashes it. A later run that fails leaves it; a new avatar
   replaces it.
   Your own `build-muse-*/` isn't rebuilt: `tools/muse/board.sh flash` there
   flashes the avatar before until a `board.sh build` picks up the new one.

Options: `--no-flash` stops after the build and keeps it, `--port` picks the board when
more than one is plugged in, and `--reply FILE` skips asking Muse and uses a
reply you saved yourself.

### Going back, and what's where

```sh
python3 tools/muse/avatar.py --status
python3 tools/muse/avatar.py --restore previous
python3 tools/muse/avatar.py --restore default
```

`--restore previous` goes back to `muse_pixel.c.prev`, and the avatar you
have becomes the previous one, so running it again goes forward.
`--restore default` goes back to the default avatar, keeping yours as
`muse_pixel.c.prev`. Either one checks the avatar it goes back to like a new
one (on your computer, and with `--board` in a firmware build), changes
nothing if a check fails, and then builds and flashes like a new avatar
(`--no-flash` and `--board` work the same). For the default avatar, it
checks `avatar/muse_pixel.c` as it is when the check starts, and stops if
that file has changed by the time the firmware is built and the switch is
made. It doesn't lock the file against editors.

`--status` needs no board and changes nothing. It says which avatar the next
firmware build on this computer uses, the previous one, and any checked build
kept for flashing. It also says what this tool last flashed to each board,
from its record in `components/muse/avatar/flashed`. That record says what was
written, not what the board runs now. The board doesn't report which image it
runs, and it may have been flashed since, by `board.sh`, another tool or
another computer. Likewise, after flashing, the tool reports that the flash
finished and whether the board answered after booting. To see your avatar,
look at the board.

It needs Python 3 with `pyserial` and `pillow`, a C compiler, and ESP-IDF
(see `../../AGENTS.md`). An agent in a sandbox needs the sandbox off to open
the serial port.

### What the exit status means

| Status | Meaning |
|---|---|
| 0 | Done |
| 1 | Muse's file didn't work, or the build or flash failed. The message says which |
| 2 | No board found, the board doesn't answer, or it can't chat over USB (or another `avatar.py` is still running) |
| 3 | The board isn't on Wi-Fi or isn't connected to your Muse |

When the board doesn't answer, it's usually running firmware from before
serial chat. Add `--board s3` (or `--board s3-18`, `--board s3-216`, `--board aipi`, `--board sticks3`,
`--board stopwatch`, `--board cores3`, `--board rorolee`, `--board watcher`) and the tool flashes current firmware
first, then carries on.

The SenseCAP Watcher chats on its CH342 port ending in `3`, with firmware
that has `MUSE_CONSOLE_UART`. That bridge drops bytes from whole packets, so
`tools/muse/chat.py` writes to it 64 bytes at a time, and sends a newline or
two first to wake it from light sleep. Sending the prompt takes a few seconds
longer than on the other boards.

## By hand

The C6 has no PSRAM, so it can't chat over USB. On it, or if you'd rather do
it yourself:

1. Paste `tools/muse/avatar_prompt.md` into Muse and attach
   `avatar/muse_pixel.c`, which Muse starts from.
2. Save the whole reply to a file, then check it and build it:

   ```sh
   python3 tools/muse/avatar.py --reply reply.md --board c6
   ```

   This checks the file and builds the firmware with it, and only once both
   pass saves it as your avatar and flashes it. With `--no-flash` it doesn't
   need the board: it stops after saving and keeps the checked build to
   flash later. The file can hold the whole reply or just the C file.

You can also save the C file straight to `components/muse/avatar/muse_pixel.c`
and build as usual with `tools/muse/board.sh build <board>`. The build log
says `Custom avatar: components/muse/avatar/muse_pixel.c` when it picks up your file.

## Checking the result

- Preview without a board:
  `python3 tools/muse/make_gifs.py /tmp/avatar_gifs` draws your avatar (or
  the default avatar, with `--default`). There's one GIF for each of boot, idle,
  listening, thinking, working, speaking, happy, off and error, plus
  `speaking_*` ones for long, short, paused, interrupted and silent replies.
  Check each against the animation beats in `avatar_prompt.md`.
- If a state looks wrong, run `avatar.py --edit` with the GIF's name and what
  to change. Muse then edits its file rather than starting over.
- Timing on the device: the UI logs nothing per frame, so if the art is
  heavy, time `muse_pixel_render` on the C6 with `esp_timer_get_time()`. It
  should stay under 40 ms (under 10 ms on the S3).

## Talking to Muse through the board

`tools/muse/chat.py` sends any message to your Muse through the board and
prints the reply as it streams in:

```sh
python3 tools/muse/chat.py "What does your avatar look like?"
python3 tools/muse/chat.py --status     # the board's state, as JSON
```

Lines that start with `>` on the board's USB console are commands. `status`
prints the board's state. `chat+=TEXT` adds a line of a message, and
`chat=TEXT` adds the last line and sends it (with `\n`, `\t` and `\\`
escapes). `chat.cancel` drops the message or the turn in progress. The board
acknowledges each line and streams the reply back as `@chat {...}` JSON
lines, which `muse_hatch_text_turn` in `components/muse/muse_chat.h`
describes. A typed turn isn't spoken aloud, and pressing the talk button
cancels it. `power` prints the battery meter as `@power {...}` and
`power.reset` starts it over; `tools/muse/power.py` turns it into a report.
