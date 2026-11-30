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
# OLIGHKER-ESP32-AIO-01-EPD420-4C-MUSE

This board has a 400 by 300 e-paper display with black, white, red and
yellow ink. The display shows the device and connection state. It keeps
its last image without power.

Use display.draw_file for an image in the Muse workspace, or
display.draw_url for an image already hosted at a URL. Send a baseline
JPEG or high-byte-first RGB565 matching the screen size. Use the four
ink colors for sharp text and diagrams. Other colors are dithered. A
full refresh takes several seconds and can flash. Send one complete
screen at a time. Use display.show_animation to restore the status screen.
