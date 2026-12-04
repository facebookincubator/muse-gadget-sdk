# Voice upload buffering (GIGA 0.4.3)

A real 0.4.2 hold failed with `CAN'T KEEP UP` after 5.248 seconds. Microphone
readback showed clean 16 kHz capture, no FIFO/driver/HAL loss, but a 1,024-byte
PCM queue rejection. The voice worker had consumed only 30,676 PCM bytes and
reported repeated busy writes. No caption gesture had occurred.

The four-second ring therefore could not bridge this upload pause. GIGA now
reserves one fixed 1 MiB SDRAM ring—enough for the full supported 20-second
note and the record headers used by the microphone adapters. It allocates it
once, with decoder headroom checked before capture. No dynamic growth or
persistent audio cache is introduced.

The network still drains the same WAV/base64 chunks through verified TLS and
Noise. Temporary backpressure preserves queued audio in order; real overflow,
failed writes and no-progress deadlines still fail closed. A cancelled/ended
turn wipes its queued PCM, and owner/press/reply binding remains unchanged.

Numeric diagnostics distinguish queue exhaustion, send rejection and timeout,
record the per-press ring high-water mark and accepted byte counts, and expose
actual wire TX progress. No PCM, transcript, response or remote ID is logged.

The change addresses the evidenced queue-capacity mismatch. It is not proof
of the cause of slower Wi-Fi/TCP transfer, and it needs a fresh real recording
to validate successful upload and on-device reply. Caption scrolling, stable
identity, stored pairing and Wi-Fi settings are not changed by this fix.
