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

# reTerminal E1002 daily wake

`tools/board.sh reterminal-e1002-daily` builds the E1002 for a display Muse
updates once a morning (`CONFIG_HOMEHUB_DAILY_WAKE`, `main/daily_wake.h`). The
plain `reterminal-e1002` profile is unchanged and stays connected all day.

## Behaviour

- **Morning window.** The board deep-sleeps and wakes for
  `CONFIG_HOMEHUB_DAILY_WAKE_START_MIN` to `_END_MIN` (default 06:45 to
  07:20) in `CONFIG_HOMEHUB_DAILY_WAKE_TZ` (a POSIX TZ string, default UTC:
  set yours). It sleeps a minute after Muse's image is drawn, or at the
  window's end. Muse needs to send the day's image inside the window: the
  board's guide (`devices/guides/reterminal-e1002-daily.md`) tells it the
  board is offline the rest of the day, but not when the window is: that's a
  build setting the guide can't see. Schedule Muse's morning job to send the
  image a few minutes after the window opens (07:00 with the defaults).
- **Clock.** The schedule (when the window closes, an early wake's sleep,
  the sleep's length) runs on the `Date` header of the server's answers over
  HTTPS and the time since, as soon as one comes; before one, on the clock
  the board slept with when a `Date` had set that. SNTP never decides it (an
  unauthenticated answer could end the morning's wait); it sets the board's
  own clock for TLS and the log, and the `Date` corrects that clock when SNTP
  is silent for a minute after Wi-Fi comes up or more than 10 min off. With
  neither, a wake keeps its no-clock budget and tries again in an hour. On
  one board the sleep timer ran about 1.1 to 1.3 % fast (2 s over 153 s, 9 s
  over 13 min), so a sleep aims 3 % (at least 5 min) early. A scheduled wake
  the `Date` shows is more than 2 min early goes back to sleep until the
  window.
- **Panel.** Once set up, no boot (a wake from the sleep, or a restart) redraws
  the status screen: the panel keeps its picture. The status screen still
  shows while the board is unpaired, and a 5 s setup reset restarts into it.
- **Buttons.** Every button (the green setup button, GPIO3, and the two white
  ones, GPIO4 and GPIO5) wakes it for
  `CONFIG_HOMEHUB_DAILY_WAKE_BUTTON_AWAKE_S` (300 s), and a press while awake
  extends that. A button wake or a restart that is in the window, or reaches
  it, also waits for the window's image, unless that image is already up.
  The green double tap and 5 s hold are unchanged.
- **Never sleeps** while setup is incomplete, in SAFE mode, during an update
  or a new image's health check, a device-token refresh (a sleep could lose
  the rotated refresh token), a network scan, a download or a panel refresh,
  with an unpair or reset still queued, or with a button held. Nor when the
  window opens in under a minute: it stays up into the window instead.
- **History.** Each sleep appends a record (time, reason, awake seconds,
  battery mV, clock drift) to NVS, 48 kept; a power-on boot prints them, so a
  discharge test needs no cable while it runs.

## Measured so far

One E1002, December 2026. On USB power: power-on stays awake 5 min then
sleeps; an early wake re-sleeps to the window; the window wake stays until its
end; the white button wakes it with the picture kept.

On battery, eleven mornings (2 to 12 December, unplugged except for a few
minutes on USB to read the history): every one woke about 06:44, Muse's
`display.draw_file` arrived around 07:01, and the board slept a minute later
(18 to 20 min awake a day). The sleep timer ran 1.0 to 1.5 % fast over a
day, inside the 3 % margin, so each morning also had one early wake (05:41 to
06:21) that went back to sleep within 7 s.

| Unplugged | Start | End | Change |
|---|---|---|---|
| 2 to 3 Dec | 4130 mV | 4074 mV | -56 mV, 2 days |
| 4 to 6 Dec | 4126 mV | 4056 mV | -70 mV, 2.5 days |
| 7 to 8 Dec | 4136 mV | 4056 mV | -80 mV, 2 days |
| 9 to 12 Dec | 4064 mV | 4030 mV | -34 mV, 4 days |

Each stretch starts just after the board was on USB, so its first day
includes the cell settling from the charger; the 9 to 12 December stretch,
which started lower, is closest to the steady rate (about 9 mV a day). The
always-connected build, with modem sleep, lasts about two days.

Still to do: a full discharge test and the board's deep-sleep current.
