# Push-to-talk voice notes (GIGA)

`giga_voice.h` documents the contract: the SDK's own text-reply chat backend
for boards without PSRAM (`esp32/components/muse/muse_chat_link.c`, PR539),
over the live Link session (ServiceType::Daemon): `POST /chat/stream` voice
note (16 kHz mono PCM16 WAV, base64 in the `muse_chat_priv.h` note JSON,
streamed while held), `POST /chat/subscribe` NDJSON replies. No codec, no
other route or token, no capability registration.

## Threads

- Capture thread (one): `giga_voice_press` / `giga_voice_audio` / `giga_voice_release`.
- Any thread: `giga_voice_cancel`.
- UI: `giga_voice_view` (a copy under the network guard; the worker never draws).
- Network worker: `Client::Step`, the LinkCore transport and its callbacks.

Press is refused (returns false, the view is untouched) unless the worker has
published "allowed" (session registered on the current binding, buffers
allocated), no turn is busy, and the previous press has been taken. Presses
are numbered; release/cancel name the press they end; every PCM record carries
its press number. Lock-free SPSC ring with 32-bit wrapping cursors and a
power-of-two size (masked addressing).

`giga_voice_accepting_audio()` (capture thread, lock-free) is true while the
held press may still take PCM: before the worker picks it up (pre-roll) or
while its note streams. Once the turn failed, was sent or ended it is false:
the capture stops without cancelling, so the view keeps its error or reply.
PCM never lingers: the ring zeroes bytes as they are read, a turn's end zeroes
its (and older presses') unread records, and the stage/chunk/ack/row buffers
are wiped. A cancel or binding change wipes the view's strings entirely.

Replies use the Linux SDK's ordered answer window: the acknowledged request's
own `message.user` opens it, and another user's message on that chat closes it.
New parentless/self-parented deltas need that window plus a positive chat match;
explicit note/known-reply parents also bind. A foreign chat is dropped before
sequence bookkeeping, and an explicit foreign parent is refused even on an
already bound reply. A self-parent is not a foreign request and never poisons
the reply id. The ACK's chat id may instead be learned from an exact own-user
row; an unrelated delta cannot teach it. Before the ACK, projected metadata and
at most 8 KiB of text wait in wire order. Losing that bounded queue fails closed.

Subscription JSON is validated incrementally with a 256 KiB counted line cap,
not gathered in a 12 KiB whole-line buffer. Unknown widgets/transcripts are
skipped without allocation; decoded visible text has its own 2 KiB limit.
Dropped or malformed rows close the answer window. An unrelated oversized
row is not reported as a reply too long for the screen.

## Memory (fixed, allocated once at network start; nothing per turn)

| What | Where | Bytes |
|---|---|---|
| PCM backlog (one full supported 20 s note, including record headers) | SDRAM arena | 1,048,576 |
| Client buffers: stage 6,188 + chunk 8,200 + ack 2,049 + projection workspace 12,288 | SDRAM arena | 28,725 |
| Decoder + pre-ACK text pool, reused inside that workspace | SDRAM arena | ~2,680 + 8,192 |
| `Client` object (reply/view, 4 bound replies, bounded projected metadata) inside `Runtime` | SDRAM arena | ~28,084 (32-bit host); verify target watermark |
| `View` copy for the UI (`voiceView`) | internal RAM (.bss) | ~2,412 |

Text bounds: the reply kept is 2,047 bytes (whole UTF-8 characters); a row's
text and a streaming delta are kept to the same 2 KB, and anything cut sets
`View::reply_clipped` (show "... see the Muse app"). The transcript tail is
255 bytes, an error 71.

## Upload backpressure

The ring covers the complete supported 20-second note rather than requiring
Wi-Fi to drain a four-second queue in real time. It stays fixed-size and is
allocated once before capture, only when decoder headroom remains. Audio that
arrives while a write is temporarily busy is preserved in order and drained
afterward. Buffer overflow, a rejected send, or the existing no-progress/turn
deadlines still fails the note; no gap is hidden or falsely completed.

Numeric diagnostics keep the ring's capacity/high-water mark, accepted PCM,
accepted body bytes and the failure class (`backlog_full`, `send_rejected`, or
`no_progress`) after teardown. Transport status separately reports wire TX
progress. None of these metrics logs speech, reply text or remote identities.
A buffer-capacity fix does not prove the cause of a slow radio/TCP connection;
hardware completion remains a separate gate.

## Diagnostics

Only counters and phases: `View::turns`, `completed`, `failures`,
`dropped_audio_bytes`, `phase`, `talk_ms`, and the SDK-worded `error`. Nothing
logs, stores or forwards PCM, transcripts, reply text, tokens or keys; the
view's text lives in RAM until the next turn, a cancel, or a binding change
(which clears it).
