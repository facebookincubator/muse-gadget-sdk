/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// Streaming projection of the Muse /chat/subscribe NDJSON stream (one JSON
// object per line) into the fields the GIGA voice client needs, in bounded
// memory whatever a line holds. Every byte is validated (RFC 8259 JSON, strict
// UTF-8, escapes, surrogate pairs, numbers, nesting <= 32); unknown members of
// any size are stepped over without being kept.
//
// Fields (public SDK: linux/src/musegadget/muse_turn.py, service.py,
// link_client.py; esp32/components/muse/muse_chat_session.cpp):
//   type, seq    root only (seq: a non-negative integer, else 0)
//   event        root "event", else root "event_name"
//   msg          payload.message_id, else root message_id, else payload.id
//                (the reference's order; a root "id" is never a message id)
//   reply_to     payload reply_to_message_id, payload parent_message_id,
//                root reply_to_message_id, root parent_message_id
//   session, role, ready   payload over root (display_text_ready: only false clears)
//   text         payload display_text > content > text, then root's; strings
//                only, decoded, clipped to 2047 bytes on a UTF-8 boundary
// An id-like value (msg, reply_to, session) that is empty or null is absent
// (the reference reads them with `or`); any other non-string, or one over 79
// bytes, makes the line's identity unusable (fail closed).
//
// One callback per non-empty line, from Feed(), never mid-line: a decoded
// event, or `dropped` (no ids, no text) for a line that is malformed, over
// kLineMax, or whose identity is unusable. A recognized key twice in one scope
// is malformed (no last-one-wins).
#include <cstddef>
#include <cstdint>

namespace giga::voice {

struct WireEvent {
  char type[16] = {};
  char event[24] = {};
  char msg[80] = {};
  char reply_to[80] = {};
  char session[80] = {};
  char role[16] = {};
  char text[2048] = {};
  uint64_t seq = 0;
  uint32_t wire_bytes = 0;  // the line's length without its newline (saturating); never its content
  bool ready = true;
  bool clipped = false;
  bool usable_ids = true;
  bool dropped = false;
  bool over_limit = false;
  bool malformed = false;
};

// Numbers and event class names only: never an id or text.
struct EventDecoderMetrics {
  uint64_t wire_bytes = 0;    // bytes fed, newlines included
  uint32_t lines = 0;         // non-empty lines ended
  uint32_t empty_lines = 0;   // empty or whitespace-only (no callback)
  uint32_t events = 0;        // decoded events delivered
  uint32_t dropped = 0;       // = over_limit + malformed + unusable_ids
  uint32_t over_limit = 0;
  uint32_t malformed = 0;
  uint32_t unusable_ids = 0;
  uint32_t clipped = 0;       // events whose text was clipped
  uint32_t largest_line = 0;  // bytes without the newline (saturating)
  uint32_t largest_dropped = 0;
  char largest_dropped_event[24] = {};  // its event name, if read before the drop
  char last_dropped_event[24] = {};
};

class EventDecoder {
 public:
  static constexpr size_t kLineMax = 256 * 1024;  // the SDK's other clients' line limit
  static constexpr unsigned kMaxDepth = 32;
  using Emit = void (*)(void* ctx, const WireEvent& event);

  EventDecoder() noexcept { Reset(); }
  // A new stream: every member back to its default (also after the object's
  // bytes were zeroed), held text, keys and ids wiped, metrics cleared.
  void Reset() noexcept;
  // Any split of the stream across calls gives the same callbacks. `end`: the
  // stream ended; a last line without a newline is delivered too. `emit` may be
  // null; it must not call Feed() or Reset(); its event is valid during the call.
  void Feed(const uint8_t* data, size_t len, void* ctx, Emit emit, bool end = false) noexcept;
  const EventDecoderMetrics& metrics() const noexcept { return metrics_; }

 private:
  void ResetLine() noexcept;
  void EndLine(void* ctx, Emit emit) noexcept;
  void Byte(uint8_t c) noexcept;
  void Fail() noexcept;
  bool Push(uint8_t kind) noexcept;
  void Pop() noexcept;
  void BeginValue(uint8_t c) noexcept;
  void BeginString(bool key) noexcept;
  void StringByte(uint8_t c) noexcept;
  void PutCode(uint32_t cp) noexcept;
  void EndString() noexcept;
  void Classify() noexcept;
  bool NumberByte(uint8_t c) noexcept;
  void LiteralByte(uint8_t c) noexcept;

  WireEvent ev_;
  EventDecoderMetrics metrics_;
  char key_[24];
  char tmp_[80];
  uint8_t kinds_[kMaxDepth];
  const char* lit_;
  uint64_t seqVal_;
  uint32_t lineBytes_;
  uint32_t hex_, hiSur_, u8cp_, u8min_;
  uint32_t seenRoot_, seenPayload_;
  uint16_t textLen_;
  uint8_t keyLen_, tmpLen_, tmpCap_, depth_, state_, sink_, esc_, u8need_, numState_, litPos_;
  uint8_t field_, fieldScope_;
  uint8_t msgPrio_, replyPrio_, sessionPrio_, rolePrio_, readyPrio_, textPrio_, eventPrio_;
  bool content_, skip_, overLimit_, malformed_, idBad_, keyOver_, tmpOver_, inKey_, payloadOpen_, seqOk_;
};

// The GIGA places the decoder in the voice client's 12 KiB row workspace.
static_assert(sizeof(EventDecoder) <= 12288, "EventDecoder must fit the voice client's row workspace");
static_assert(alignof(EventDecoder) <= 8, "EventDecoder needs at most 8-byte alignment");

}  // namespace giga::voice
