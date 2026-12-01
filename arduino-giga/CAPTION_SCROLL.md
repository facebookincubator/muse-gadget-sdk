# Caption scrolling (GIGA 0.4.2)

Long replies use a four-line viewport with a scrollbar on the right of the
text panel. Swipe **up** inside the text to read further down; swipe **down**
to return to earlier lines. Drag the scrollbar thumb, or tap its track, to
jump through the stored response. Short replies need no scrollbar.

Streaming text follows the bottom until you scroll away. Your reading
position stays put while more text arrives; return to the bottom and release
to resume following. A new voice turn or a change from transcript to reply
resets the viewport. The line-range header shows the visible position.

The existing 2 KiB decoded-reply bound is unchanged. Scrolling makes all
stored lines reachable; it does not recover text already marked as clipped
(the header still directs you to the Muse app for that remainder).

## Implementation and safety

`GigaCaptionLogic.h` owns 36 bytes of fixed viewport/gesture state. The display
uses the existing caption buffer and word-wrapper; no per-gesture allocation,
network work, voice-view copy or microphone operation is introduced.

`GigaInput.cpp` assigns each contact once, on its initial touch. A scroll
cannot become a talk hold, Pair press or confirmation by sliding into those
controls. Release is required before another action. Multi-touch, invalid
points, three I2C errors, a pairing prompt, a hidden caption, stale touch
(250 ms) or changed content cancels the scroll. A zero-point coordinate read
while the status still reports a contact is an error, not a release; the same
finger cannot re-arm another control or send a note through that failure.
Text swipes advance whole wrapped lines after a 12-pixel drag threshold.
The thumb allows small finger drift while its position clamps to the line range.

The four text rows and scrollbar fit inside the existing 480×114 caption
panel, separate from the grey microphone control. Numeric `caption_*`
status fields expose line count/offset, follow mode, active drag and gesture
counts—never text or remote identities.

## Validation

- Initial sanitized tests: 136,874 wrapping, range, streaming-follow,
  timestamp-wrap, thumb resizing during streaming, tap jitter and randomized scrollbar checks; 32 checks against the real
  input adapter with a synthetic GT911. No failures.
- Existing voice reply/owner binding, audio capture, pairing and memory gates
  remain part of the native validation. No SDK code outside `arduino-giga/`
  is changed.
- The owner confirmed real text replies on 0.4.1 before this change. A physical
  up/down swipe and thumb test on 0.4.2 still needs confirmation after install.

Firmware updates are application-only. Pairing/identity, Wi-Fi settings,
bootloader, Wi-Fi firmware and user partition remain intact. No captured
speech, response text, personal images or credentials belong in a source
package or this validation note.
