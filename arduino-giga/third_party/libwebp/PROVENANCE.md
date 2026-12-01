# libwebp 1.6.0 decoder subset (GIGA target)

Vendored, **unmodified**, from the upstream release archive that
`esp32/cmake/avatar_webp.cmake` pins:

- URL: `https://github.com/webmproject/libwebp/archive/refs/tags/v1.6.0.tar.gz`
- SHA-256 of the archive: `93a852c2b3efafee3723efd4636de855b46f9fe1efddd607e1f42f60fc8f2136`
  (verified before extraction; 339 files, 8,072,041 bytes uncompressed)
- License: BSD-3-Clause (`COPYING`), with the additional patent grant in
  `PATENTS`; contributors in `AUTHORS`. Keep all three with the sources.

## What is here

Exactly the decoder sources `avatar_webp.cmake` builds (29 `.c` files):

- `src/dec/*.c` (all 10)
- `src/dsp/`: alpha_processing, cpu, dec, dec_clip_tables, filters, lossless,
  rescaler, upsampling, yuv
- `src/utils/`: bit_reader_utils, color_cache_utils, filters_utils,
  huffman_utils, palette, quant_levels_dec_utils, rescaler_utils,
  random_utils, thread_utils, utils

and only the headers those sources (and `esp32/main/avatar_webp.c`) include
on a scalar build: `src/dec`, `src/dsp`, `src/utils`, `src/webp` (28 files).
No encoder, mux, demux, sharpyuv, SIMD (SSE/NEON/MIPS) or thread sources.

One file is **added**, not upstream: `src/webp/config.h`, a one-line comment.
It is byte-for-byte the file `avatar_webp.cmake` generates
(`file(WRITE .../src/webp/config.h ...)`): with `HAVE_CONFIG_H=1` and this
empty config, libwebp enables no optional CPU features (no SSE2/SSE4.1/AVX2/
NEON) and no threads (`WEBP_USE_THREAD` undefined).

## How it is compiled

Not directly: Arduino compiles only the library's `src/`. Each source has a
one-line wrapper in `src/avatar/shared/webp/` that defines the cmake's
per-source flags and `#include`s the file here unchanged:

- every source: `HAVE_CONFIG_H=1`, `WEBP_SWAP_16BIT_CSP=1` (RGB565 output in
  native little-endian order, as on the ESP32)
- `src/utils/utils.c` only: `malloc`/`calloc`/`free` mapped to
  `muse_webp_malloc`/`muse_webp_calloc`/`muse_webp_free` (the SDK allocator
  in `esp32/main/avatar_webp.c`), never as global flags.

Include directories required: `third_party/libwebp` and
`third_party/libwebp/src` (as the cmake's `${root}` and `${root}/src`).

## Integrity

SHA-256 of every vendored file, identical to the archive's copies (checked
with `sha256sum` against the extracted release; `src/webp/config.h` excepted
as added):

```
f251be89fd442bd9d701360730aea163cc8e2076ff03528f59267dc2c4f8b60a  AUTHORS
5aec868f669e384a22372a4e8a1a6cd7d44c64cd451f960ca69cc170d1e13acf  COPYING
cc3273e0694ea5896145e0677699b53471b03ea43021ddc50e7923fbb9f5023c  PATENTS
fdc26ce284c26ad819a7ce7c35f7bb4b146b844cafcabf9c6c421a8178c4101e  src/dec/alpha_dec.c
051d1ec0195bb7fd5e44b18dc3f0c8a928f5597c4e28cb36d47de35ef532a41c  src/dec/alphai_dec.h
448981ff77aae496fae9ec1c9292011f5239f58704cf3a89899ab153d1072963  src/dec/buffer_dec.c
89eb36f74a027e5e40176ba73d8e1e95e62803cb3de97bd798922079f412a2f6  src/dec/common_dec.h
0cf084285d0fb94e9f27ba7a4c5381afcff13d3fb0bfa2123a73ce31a6f2be72  src/dec/frame_dec.c
3665583e435c97f94baf8589e67286bdb390358e0702183f056b3ce6aafd84e1  src/dec/idec_dec.c
5f5c1c75d6440bcf44f7d39a8fc9012f8781c0ac621b918d27b29b3c86723328  src/dec/io_dec.c
08b20b9b4b8352f4cd46c672730a2687c6e8c9873599460670950de0a81d9ee4  src/dec/quant_dec.c
d49bcf9ea2e7b2bdee239be9848aaae90f3be83f392500fa9b2f163132f59320  src/dec/tree_dec.c
548c31dc8a3eae05b1ec285e2da750aba159079d4fadee4b5f0f73b34fba7856  src/dec/vp8_dec.c
2e34adde9a6d4ae4bba16a03d9d604a49b90dfc30dbec7e436b9934a24120e37  src/dec/vp8_dec.h
56422f4c59e25d44b0e7045a8e6c80f196862dcc77a9948054ac0b1e1c093d00  src/dec/vp8i_dec.h
49e4aec24d95d70df3c53e9ae53d5f3bc5646012d9f1d0968a5f88936f310653  src/dec/vp8l_dec.c
4f1bc8d0a4ad64816f5d19ed6ef95533d00fb548b1b51a7ba85b65d88fd6ae14  src/dec/vp8li_dec.h
76c61ca30205025c758cc215af96296ecc5cde882c1d668ded9e89d7d2bae80c  src/dec/webp_dec.c
78a7d476c29c7c2ca41ca88f2d9111e33855b8b7c6eb186f23ab01585f252475  src/dec/webpi_dec.h
dd3ffe4d16382e4175ab9c9b96ababc4e0363a01d9d98737b20869c51df62444  src/dsp/alpha_processing.c
cd231d22bb17d9ec9a6f17daa3429be2a3e03adb5eb1472807857e43622c684c  src/dsp/cpu.c
272cb2a8aa81d6355afecdea7ea344c90c2df58e6f51e01aa8bc4bf866d0be59  src/dsp/cpu.h
ceea12ceb6266d129e97448da20394769b003b1b29a1a0b20f09c9e837b425d3  src/dsp/dec.c
4581e8fe4a4a71a1b247adfad0cb84831378d2fe405a2c057c41b0ae0fe17c0e  src/dsp/dec_clip_tables.c
de2cd2249ac7354e303deaff8691a32c6758fb41d9acba922d3b91141709b8d8  src/dsp/dsp.h
57ae0d3cac9588febbf8e232232d8e417336dad5bf5e84560a4eaa4cf02b540c  src/dsp/filters.c
bd5a856ad112eb33b3e470b483d48f86c8250728b36dfe1d137f5b36a2c70b76  src/dsp/lossless.c
1e37c5f845073710fd7ccaabbc9b7b8d1a3a1cd17e09e49ffcea9b09f5723258  src/dsp/lossless_common.h
3c0883abadfd6ca043e60c212a129e35633c9deb7fdaacb214a5680666b1bc8a  src/dsp/lossless.h
47e45d83fbb3eec2ede6b02e107f1df83de693282d5441d4a8d41b13c52f236e  src/dsp/rescaler.c
21b05126aff3fbe902655a7081e3a538f8d1ca6cc9e0907c607e1c4c50ba0a9f  src/dsp/upsampling.c
1d334957aee6eb67862e7c06f60ffd19b7661f3fce831385de1ba408dc426311  src/dsp/yuv.c
5805c01f84a677e50bf0d16cd903b78d25c2a0c46fe17c67ce0e48f11f3d512b  src/dsp/yuv.h
2fd9be790a86039e443e5f49f61dc2cc5cb8e8d313cbb40e164362fa4db23241  src/utils/bit_reader_inl_utils.h
f639602d395ff4a02ea351b04d3b92ae170751889a9d313e1b196ddb883521f3  src/utils/bit_reader_utils.c
e08a177ee1ae47c945fe0f029673c6edba09c69bd81e2fae8f6e3ed671bd79d5  src/utils/bit_reader_utils.h
c7dd35a6d3cee5ff7f928d900a5bdc02b20cc7018f3a9f7a2f87ae8e87457e8f  src/utils/color_cache_utils.c
82ba22d02e8d03c5785237badb9784d32ad8a0e78b12724ffe744892fd902032  src/utils/color_cache_utils.h
7bdca5f4b45730eecdb92b2ece48618a664466065886e0e0115b122ecd2fc748  src/utils/endian_inl_utils.h
dfbd55abe3c7e4684e2b8fe5efe0093b19d55cd3b7b982685cdbf31370eba1ff  src/utils/filters_utils.c
72c0dbf2ef0a33813030cfa471ffc425ae2c9b716ebff07d73681362b3fe92b3  src/utils/filters_utils.h
15c1d89d7567c2121bae05ce8dea6deba160945dd398bc6d6b9a88b40ba523eb  src/utils/huffman_utils.c
6a4c855766558f22a0ee204089fb86c3dcca548ed0f44a85e8d6cdf0f73cc177  src/utils/huffman_utils.h
26e90df0dc0b2bc7a251d2dc021f923af7f1529f8dddeeb80ea50b7dd6c31c9a  src/utils/palette.c
a4a08586739af0748fdb8dcb53501b1ea74b2fa1589f8170c95ad3082283e7f6  src/utils/palette.h
d453e3595e19123e9af2696201bf55e404477d6ca3628d9324f5830ea3e73417  src/utils/quant_levels_dec_utils.c
bb046261ae6e07530a0aedbb9f73e8e83924815734119dca8c88afa4e1588350  src/utils/quant_levels_dec_utils.h
b41422c972d1b76ee1f99fbf419d5e026ec2baa0a4fe08bb7939c31d083c7b28  src/utils/random_utils.c
c30dac4531cbb06de6463854175c106d8f1de10e64b00fa47e62f8d12d15f0cb  src/utils/random_utils.h
8a3afac6a5a917a0508c1d8f2c1daf595f0d77bc66b3ed9136c5af9e432c8431  src/utils/rescaler_utils.c
ea2e5cb89d1c6050613f758a91f9a35c53b5e0d9d4dfa9245e837b3e2c4835ae  src/utils/rescaler_utils.h
474b6d6cc3f8c3197af2d31cb1cdc7d6e88db964db260f2e7d5e9916b2e65594  src/utils/thread_utils.c
dbac595ac7ea89f43fe6b796ed0e2b6944e3d2326caf35aaeb58f3289b918bf1  src/utils/thread_utils.h
c8d90b4ccd536136ac710321c2632912a1f6ee2492a423e14ab9deb159490a56  src/utils/utils.c
9770471e412a9429fef2c1b3b8adb12e5e8716b79ae87ab28a3a220a285b5dd8  src/utils/utils.h
e554551d085f234e930f36b5879a77ef58bfea34c48ebfd620426e63b224025c  src/webp/decode.h
928e8d3ed502baa0f47ed10913ee018ed6172afcd4f308e0ea005a126b83f27e  src/webp/encode.h
6f26d54038b770c5f9ddcd8f8e2da05d43c92168cb30f0e7060240f90df5fd7f  src/webp/format_constants.h
ca789c9fe2edc52f759cb3888e9171ee44b5c12f2db21458f96176d578bc897e  src/webp/mux_types.h
992d2ffe864adb6d80cc91b7a062074d167ed96772f28d104a650148eca31794  src/webp/types.h
```
