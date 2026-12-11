/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// RFC 6455 client-side WebSocket framing for the GIGA Link core.
//
// IO-neutral and allocation-free: the encoder writes a frame header into a
// caller buffer and masks a payload in place; the receiver is a streaming
// parser fed arbitrary byte slices (one byte at a time works) that assembles
// one binary message into a caller buffer of bounded size.
//
// Strict by design (the Muse edge sends unmasked, unfragmented binary
// frames; anything else is treated as a protocol error, never guessed at):
//   - server frames must be unmasked, RSV1-3 clear, minimal length encoding,
//     64-bit lengths with the top bit clear;
//   - only Binary (+Continuation), Close, Ping and Pong opcodes; Text frames
//     are refused because Noise traffic is binary-only;
//   - control frames: FIN set, payload <= 125, Close payload 0 or >= 2 bytes;
//   - continuation only inside a fragmented binary message; a new data frame
//     inside one is refused;
//   - a message (sum of fragments) larger than the receiver's limit is refused
//     before any of its payload is stored.
//
// Client masks must come from a CSPRNG (RFC 6455 section 5.3); the encoder
// takes the 4 mask bytes from its caller, and the Link core draws them from
// CryptoBackend::Random for every frame.

#pragma once

#include <cstddef>
#include <cstdint>

#include <xplat/noise/core/Span.h>
#include <xplat/noise/core/Status.h>

namespace giga::link {

namespace nc = musegadgets::noise::core;

enum class WsOpcode : uint8_t {
  Continuation = 0x0,
  Text = 0x1,
  Binary = 0x2,
  Close = 0x8,
  Ping = 0x9,
  Pong = 0xA,
};

// 2 bytes + 8-byte extended length + 4-byte mask.
inline constexpr size_t kWsMaxClientHeaderSize = 14;
inline constexpr size_t kWsMaxControlPayload = 125;

// Size of the client (masked) header for a payload of `payloadLen` bytes.
[[nodiscard]] size_t WsClientHeaderSize(size_t payloadLen) noexcept;

// Writes a masked client frame header. Control opcodes require fin=true and
// payloadLen <= 125. Returns the header size, or InvalidArgument /
// ResourceExhausted (out too small) without writing a partial header.
[[nodiscard]] nc::StatusWithSize WsEncodeClientHeader(
    WsOpcode opcode,
    bool fin,
    size_t payloadLen,
    const uint8_t mask[4],
    nc::ByteSpan out) noexcept;

// XORs `data` with the mask; `maskOffset` is the payload offset of data[0]
// (for masking a payload in pieces).
void WsApplyMask(nc::ByteSpan data, const uint8_t mask[4],
                 size_t maskOffset = 0) noexcept;

class WsReceiver {
 public:
  enum class Event : uint8_t {
    None,    // input consumed, nothing complete yet
    Binary,  // message() holds one complete binary message
    Ping,    // control_payload() holds the ping payload (<= 125)
    Pong,    // control_payload() holds the pong payload
    Close,   // close_code()/control_payload(); the receiver stops accepting
    Error,   // error() says why; the receiver stays failed until Reset()
  };

  enum class Error : uint8_t {
    None,
    ReservedBits,
    MaskedServerFrame,
    UnknownOpcode,
    TextFrame,
    NonMinimalLength,
    LengthOverflow,          // 64-bit length with the top bit set
    MessageTooLarge,         // over the receiver's limit
    ControlFrameTooLarge,
    FragmentedControlFrame,
    UnexpectedContinuation,
    InterleavedDataFrame,
    BadClosePayload,
    AfterClose,              // bytes fed after a Close event
  };

  // `messageBuffer` receives binary payloads; `maxMessage` (<= its size) is
  // the largest message accepted. A zero-size buffer accepts only empty
  // messages.
  WsReceiver(nc::ByteSpan messageBuffer, size_t maxMessage) noexcept;

  WsReceiver(const WsReceiver&) = delete;
  WsReceiver& operator=(const WsReceiver&) = delete;

  // Forget all state (and the error); keeps the buffer and limit.
  void Reset() noexcept;

  // Consumes bytes from `in` until one event completes or `in` runs out.
  // `consumed` is how many bytes were used: on an event the rest of `in` is
  // untouched and must be fed again after the event is handled. A Binary
  // event's message() is valid until the next Feed() or Reset().
  [[nodiscard]] Event Feed(nc::ConstByteSpan in, size_t& consumed) noexcept;

  [[nodiscard]] nc::ConstByteSpan message() const noexcept {
    return nc::ConstByteSpan(buffer_.data(), messageLen_);
  }
  [[nodiscard]] nc::ConstByteSpan control_payload() const noexcept {
    return nc::ConstByteSpan(control_, controlLen_);
  }
  // 1005 (no status) for an empty Close payload.
  [[nodiscard]] uint16_t close_code() const noexcept { return closeCode_; }
  [[nodiscard]] Error error() const noexcept { return error_; }
  // The message length the last data frame header asked for (bytes already
  // held + that frame's payload length), e.g. after MessageTooLarge.
  [[nodiscard]] uint64_t last_requested_length() const noexcept { return lastRequested_; }
  // True between frames of a fragmented binary message.
  [[nodiscard]] bool in_fragmented_message() const noexcept {
    return fragmented_;
  }

 private:
  enum class Stage : uint8_t { Header, Payload, Failed, Closed };

  Event Fail(Error error) noexcept;
  Event HeaderComplete() noexcept;
  Event FrameComplete() noexcept;

  nc::ByteSpan buffer_;
  size_t maxMessage_;

  Stage stage_{Stage::Header};
  uint8_t header_[10]{};
  size_t headerHave_{0};
  size_t headerNeed_{2};

  bool fin_{false};
  WsOpcode opcode_{WsOpcode::Binary};
  uint64_t payloadLen_{0};
  uint64_t payloadHave_{0};
  uint64_t lastRequested_{0};

  bool fragmented_{false};
  size_t messageLen_{0};      // bytes of the current/last binary message
  bool messageReady_{false};  // a delivered message is still in the buffer

  uint8_t control_[kWsMaxControlPayload]{};
  size_t controlLen_{0};
  uint16_t closeCode_{0};
  Error error_{Error::None};
};

}  // namespace giga::link
