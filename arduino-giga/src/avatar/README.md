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

# GIGA avatar client (`src/avatar`)

This module syncs the owner's **normal** personal avatar still over the VM's Gadget API and
decodes it with the SDK's own code: `esp32/main/avatar_webp.c` plus libwebp 1.6.0 scalar,
exactly as `esp32/cmake/avatar_webp.cmake` builds it. The decoded result is RGB565 for the
parent's display facade. Pixel style is not involved.

The integrated GIGA target has been verified with real Muse phone pairing, authenticated
Gadget requests, SDK decoding and normal-avatar display publication. Development USB
side-loads are a separate bench-only path and are never reported as authenticated sync.

| File | What |
|---|---|
| `giga_avatar_client.{h,cpp}` | `giga::avatar::Client`: the identity request, URL policy, Range download, RIFF/WEBP bounds, deadlines, generations, budget, decode, refcounted publishing, and `CacheCapacitySufficient()` |
| `giga_avatar_alloc.{h,c}` | `giga_avatar_set_allocator()`: the one injected arena (alloc/free/free_size/reserve) behind both the SDK WebP allocator and the client's blocks |
| `giga_avatar_link_transport.{h,cpp}` | `LinkTransport`: `Transport` over the GIGA Link core. GET on `ServiceType::Gadget`, with the client's bound as `max_response_body` |
| `shared/giga_avatar_webp.c` | Wrapper that compiles `esp32/main/avatar_webp.c` unmodified. `malloc`/`free` are mapped to the arena in this translation unit only. |
| `shared/giga_avatar_identity.c` | Wrapper that compiles **main's** `esp32/main/avatar_identity.c` unmodified and exposes a C ABI, so `avatar_identity_t` is defined once. It refuses PR539's Daemon parser at compile time. |
| `shared/giga_avatar_matte.c` | Wrapper for `esp32/components/muse/muse_avatar_matte.c`, used only with `AvatarLimits::white_matte` |
| `shared/webp/*.c` | 29 one-line wrappers for `third_party/libwebp` sources, with `HAVE_CONFIG_H=1` and `WEBP_SWAP_16BIT_CSP=1`. `utils.c` alone gets the `muse_webp_*` allocator aliases. |

## Contract (from main 440e06ff's parser and PR539's `avatar_sync.c`)

1. **Identity**: `GET /api/gadget/identity` on the Gadget service.
   - The body is at most 8 KiB and is parsed by `avatar_identity_parse()` (shape bounds,
     strict, no trailing bytes).
   - The still's URL is the `light` one, else the `dark` one. It must start with
     `/api/gadget/identity/avatar?`, be under 512 bytes, and contain no spaces, controls,
     `"`, `\` or `#`.
   - The revision is `updated_ms`.
   - No Daemon `/identity` and no `/fs/raw` route is ever requested.
2. **Unchanged URL and a non-empty revision**: `UpToDate`, with no download. Without a
   revision, the bytes are revalidated.
3. **Range download**: `GET <url>` with `Range: bytes=a-b`. Every range names bytes that
   exist, so a server that answers 416 to a range reaching past the end (instead of clamping
   it) serves the whole download. PR539's first request, `bytes=0-4095` before the length was
   known, was refused 416 by such a server for any file under 4 KiB.
   - **Header first**: `bytes=0-11`, the 12-byte RIFF header. It must read `RIFF....WEBP`
     and announce a total (RIFF size + 8) of 12 B to 512 KiB. That request's
     `max_response_body` is one chunk (4 KiB), so a server that ignores Range may answer it
     with a 200 carrying the whole file, which must be exactly the total.
   - **Then chunks**: `bytes=12-…`, at most 4 KiB each, the last ending on byte total − 1.
     Each must be exactly the bytes asked for.
   - **Status**: 206, or 200 only for the whole file in reply to the header request.
   - **Content-Range**: if present, it must be one well-formed `bytes a-b/N` with a-b the
     request and N the RIFF total. A server whose length disagrees with the RIFF header (a
     truncated file, trailing bytes) is refused at the first reply.
   - **Anything else** is `BadResponse`: short, long, out of place, inconsistent, repeated
     headers, a body before the head, a second head, or a reply over the bound. Non-2xx is
     `HttpError`, including a 416 (its `bytes */N` length is recorded).
   - **Whole-file fallback, once per download**: a server that refuses even `bytes=0-11`
     with 416 `bytes */N` (12 B ≤ N ≤ 512 KiB) is asked once with a plain GET and no Range.
     The client reserves exactly N bytes before opening it (`NoMemory` otherwise), and
     LinkCore resets the stream past N. The reply must be a 200 of exactly N bytes whose RIFF
     header announces N, with any Content-Length or Content-Range agreeing. The 10 s request
     timeout restarts with each body chunk; the 60 s download deadline still applies.
   - **Diagnostics** (`AvatarStats`, numbers only, never a URL, revision, header value or
     file byte), for the latest sync:
     - `sync_identity_bytes` and `sync_file_bytes`: body bytes received. Unlike the
       cumulative `bytes_received`, the two are kept apart.
     - `reported_total`: the length a Content-Range named. `last_encoded` is the RIFF total.
     - `failed_phase`, `failed_offset`, `failed_length`: the request that ended a failed
       sync. Phase 1 is the identity, 2 the file.
     - `whole_fallbacks` (all syncs).
     - `http_error_code`: a non-2xx body's JSON `"code"` only when it is a plain token
       (`[A-Za-z0-9_.-]`, 1–48 characters).
     - `accept_ranges`: unknown, bytes, none or other.
4. **Deadlines**: 10 s per request (no reply ⇒ the request is cancelled, `Timeout`) and 60 s
   per download.
5. **Decode**: `avatar_webp_decode(bytes, len, 466, budget)`.
   - Images are scaled, never cropped, to at most 466 px, as native RGB565.
   - Alpha is composited onto black, and images with alpha are capped at 320 px.
   - Animated WebP is refused.
   - The budget is `avatar_sync.c`'s `allocation_budget()` on the arena: a peak of 1.5 MiB
     (4 MiB with the matte), less what is already live, never into the reserve. A zero
     budget fails closed.
6. **Publish**: identical pixels are not republished. Readers pin with `Acquire`/`Release`,
   and a replaced image stays valid until its last pin is released.

**Retention.** Transport failures, HTTP errors, timeouts, bad responses, `NoMemory`,
`DecodeFailed`, an invalid identity and an **absent avatar** all keep the last good image.

**Generations.** A change of `Generations::Owner()` (pairing, account or VM) cancels the
download and drops the image; `Acquire()` also refuses an image from an older owner. A change
of `Generations::Credential()` (token rotation) cancels the download only.

## Integration (parent)

- **Repository layout**: the wrappers include the SDK by relative path
  (`../../../../esp32/...`, `../../../../third_party/...`). Build the Arduino library from
  the repository checkout, with `arduino-giga/` beside `esp32/`, not from an installed copy.
- **Include dirs** (Arduino adds only `src/`), for example through `arduino-cli
  --build-property compiler.c.extra_flags=... compiler.cpp.extra_flags=...`:
  - `-I<repo>/arduino-giga/third_party/libwebp`
  - `-I<repo>/arduino-giga/third_party/libwebp/src`
  - `-I<repo>/arduino-giga/third_party/cjson`
  - plus the noise_core include dir the Link core already needs.
- **Identity parser**: the wrapper defaults to the pinned Gadget-service parser in
  `third_party/gadget_identity/`. It does not use PR539's older Daemon parser.
  `GIGA_AVATAR_IDENTITY_SOURCE` is an optional host-test override, not required for the
  packaged target. CRC-helper reuse does not enable the old raw-avatar cache.
- **cJSON**: compile `third_party/cjson/cJSON.c` exactly once in the image, as for the
  account module. Install its hooks (`InstallJsonAllocator`) if it should use the arena.
- **Compiler**: C11 (`avatar_webp.c` uses `<stdatomic.h>` and `max_align_t`) and C++17. No
  global `malloc`/`free` defines, and no `HAVE_CONFIG_H` or SIMD or thread flags: the
  wrappers set them per file.
- **Allocator**, once at boot, before any decode:
  ```cpp
  static void *alloc(void *, size_t n) { return giga_alloc(n); }
  static void release(void *, void *p) { giga_free(p); }
  static size_t remaining(void *) { return giga_memory_free(); }
  giga_avatar_allocator_t a = {NULL, alloc, release, remaining, 1024 * 1024};
  giga_avatar_set_allocator(&a);   // preserve 1 MiB INSIDE the 5.5 MiB SDK arena
  ```
  `free_size` is optional; without it the reserve is not enforced.
- **Worker loop**:
  ```cpp
  static uint8_t identityBuf[giga::avatar::kIdentityMaxBytes], chunkBuf[giga::avatar::kChunkMaxBytes];
  giga::avatar::LinkTransport transport(link, 10000);
  giga::avatar::Client avatar(transport, clock, generations, identityBuf, sizeof identityBuf,
                              chunkBuf, sizeof chunkBuf);
  transport.SetClient(&avatar);
  avatar.RequestSync();                          // after link.register is acked; then e.g. every 15 min
  for (;;) { link.Poll(); avatar.Poll(); ... }
  const giga::avatar::Image* img = avatar.Acquire();   // RGB565 w x h (+ optional A8); NULL: show built-in
  ... draw with the SDK renderer ...; avatar.Release(img);
  ```
  `Generations` must change `Owner()` on unpair, re-pair, account change or VM change, and
  `Credential()` on token rotation. Call everything from the one worker thread.
- **Cache: none (RAM only).** The client never writes storage. After a reset it refetches
  once credentials are restored.
  - `CacheCapacitySufficient(128 KiB, 466, 466)` is false. The PR539 A/B cache needs
    2 × (704 + 434,312) + 704 = 870,736 bytes for a 466 px still.
  - Do not format, resize or borrow the Wi-Fi firmware, OTA or other QSPI partitions for it.
  - A future cache needs enough capacity and its own reviewed owner binding; never write a
    cache file with a made-up binding.

**Sizes.** Object sizes and decode peaks depend on the ABI, image and matte profile.
The allocator checks its peak budget and in-arena reserve on every allocation. The final
board validation report records the measured headroom and decoder peak.

## Build and test (host only)

```sh
cmake -S arduino-giga/tests/avatar -B build-avatar -G Ninja \
      -DMUSE_SDK_ROOT=<repo root>
cmake --build build-avatar && ctest --test-dir build-avatar --output-on-failure
# -DGIGA_SANITIZE=ON for ASan+UBSan (clang). OpenSSL 3 enables the end-to-end test over the Link core.
```

The harness compiles the wrappers through a symlink staging tree in the build directory, so
the relative includes resolve exactly as they will in the repository.

**Fixtures** are synthetic: the SDK's `esp32/tests/avatar_webp/fixtures` (`red`, `alpha`,
`animated`, `gradient1600`) and `tests/avatar/fixtures/make_fixtures.py` (lossless 120×80
noise, 28,906 B; a 96 px white-background disk).
