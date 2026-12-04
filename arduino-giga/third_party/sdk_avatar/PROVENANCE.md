# Pinned SDK avatar helpers

This target-local subset preserves the GIGA's tested RGB565/A8 renderer, white
matting and cache/decoder ABI from SDK PR #539 commit
`ae7869d53db45a860c6761396badafea0423f388`. Current upstream main removed the
A8/matting entry points and changed the cache identity layout. The GIGA consumes
these helpers locally rather than restoring or changing the ESP32 implementation.

The files below are byte-identical to that revision and retain their original
notices. The cache routines supply shared CRC/helpers; GIGA personal avatars
remain RAM-only. The older identity header is used only for that helper ABI,
not for network identity parsing (the target's Gadget parser is separate).

| Target file | Original path | SHA-256 |
|---|---|---|
| `muse_avatar.h` | `esp32/components/muse/muse_avatar.h` | `249768d0e08057c83ea81f251bf871eba09afb310a55a26e16aff744b3d39472` |
| `muse_avatar_render.h` | `esp32/components/muse/muse_avatar_render.h` | `dcc2f0fd1970cef650e27f30a4e50fcef890e991e222484a2939c95846a38519` |
| `muse_avatar_render.c` | `esp32/components/muse/muse_avatar_render.c` | `2c251c0c643853fa346bc0bf27bbf9e171d9c553979a09eafbd7b878aeaeaa10` |
| `muse_avatar_matte.h` | `esp32/components/muse/muse_avatar_matte.h` | `f6856693ad8352dd268335bcb2fe7e4420a807f0ea316a8b40f0cd220721505f` |
| `muse_avatar_matte.c` | `esp32/components/muse/muse_avatar_matte.c` | `e15922cf42cf72756f5ea2f3d3ff135dbb966828a06e4e2bc42bd42894787d90` |
| `avatar_cache.h` | `esp32/main/avatar_cache.h` | `e4ae82616599ff0165f4b0845bba7dffe498f948ecc0efe806e27cd71e4659ad` |
| `avatar_cache.c` | `esp32/main/avatar_cache.c` | `8f9bd72f3bcbc3da5fb36b811333a34cbef547fbfaf22abd4a30223114bb6594` |
| `avatar_identity.h` | `esp32/main/avatar_identity.h` | `4b03fbeb3239ec4c3ab5a0d2e978812d6a6d25693e69a590bfe6e1bf1010fe30` |
| `avatar_webp.h` | `esp32/main/avatar_webp.h` | `9795cb22f2f2aa9bd6d598a02c4cda4c14437d579af685daf20d63f538155416` |
| `avatar_webp.c` | `esp32/main/avatar_webp.c` | `84ecff0e3a38b0efe4412cae9688a97cd225d99dc57fbc412341146e232408df` |
