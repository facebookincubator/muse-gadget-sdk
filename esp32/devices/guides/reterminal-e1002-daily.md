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
# Seeed reTerminal E1002 (daily wake)

A 7.3 inch, 800 by 480 e-paper display with six ink colours: black, white,
red, yellow, blue and green. It keeps its last image without power.

## Sleep

It deep-sleeps most of the day to save its battery. It wakes once a day for
a morning window, set when its firmware was built, and goes back to sleep a
minute after an image is drawn or when the window ends. Any of its buttons
wakes it for a few minutes. While it sleeps it doesn't respond: that's
normal, not a fault. Send the day's image during the morning window, or ask
the user to press a button to wake it. Each image stays on the screen until
the next one, through its sleep and restarts.

## Drawing

Use display.draw_file for an image in the Muse workspace, or display.draw_url
for an image already hosted at a URL, at 800 by 480. Use the six ink colours
for sharp text and diagrams; other colours are dithered. A full refresh
takes about 30 seconds and flashes: send one complete screen at a time.

## Network

If it lists `device.discover`, it's a bridge to the home network while
awake. The scan runs from the gadget and takes up to about 90 seconds: work
from the last result rather than starting another, which also keeps it from
staying awake longer.

## Recovery

- If it doesn't wake from a button press, its battery may be flat: plug it
  into USB power.
- Holding the green button for 5 seconds forgets its pairing and Wi-Fi; set
  it up again in the Muse app.

## Limits

- It has no shell or files Muse can reach: it does only what its commands
  offer.
- Commands work only while it's awake and connected.
