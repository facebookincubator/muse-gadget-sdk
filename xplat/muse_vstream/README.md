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

# xplat/muse_vstream: the video receive ring

The receive side of a video stream, whatever carries it (musegadgets BLE
Data writes, the Wi-Fi video stream): the bytes a transport receives go into
a ring, and the decoder takes them out one frame at a time, resyncing after
lost bytes. The frame format is in
[`protocols/VIDEO.md`](../../protocols/VIDEO.md). One producer and one
consumer, no lock between them, no platform code. A restart doesn't wait for
the consumer: `muse_vstream_start()` hands the old stream's unread bytes back
to the producer at once, so a frame that `muse_vstream_pop()` is copying out
then can come out with the old frame's header and some of the new stream's
bytes. A transport that needs every frame whole restarts a stream only once
its consumer is out of `pop()`.

The ESP32 SDK builds it (`esp32/components/muse_vstream`), and its host tests
run it (`test_mg_ble`, `test_muse_video`, `test_video_*` in `esp32/tests`).
