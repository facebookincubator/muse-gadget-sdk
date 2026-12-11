# Gadget identity parser provenance

These two files are the SDK's Gadget-service parser adopted during the GIGA
port from SDK main revision `440e06ff` (the recorded source revision), rather
than PR #539's older Daemon identity parser. They are target-local and preserve
the upstream Apache-2.0 notices. No wholesale newer-main merge is required.

The exact vendored bytes are pinned by SHA-256:

- `avatar_identity.c`: `31da5b60c60d96a26eb860d506c715d2c9ced7f8bbd8edd408b446936efd2c44`
- `avatar_identity.h`: `2e273ebcb988c121e0e111ed84ba75c6322b79959630459643a6589a2b32e8af`

The parser requires `/api/gadget/identity` and avatar URLs beneath
`/api/gadget/identity/avatar?`. `src/avatar/shared/giga_avatar_identity.c`
compiles it through a small C ABI, avoiding collision with PR #539's older
`avatar_identity_t`. The wrapper refuses the wrong contract instead of falling
back to Daemon `/identity` or `/fs/raw` routes. File hashes, not an unverified
claim of a full upstream commit, identify this vendored copy precisely.
