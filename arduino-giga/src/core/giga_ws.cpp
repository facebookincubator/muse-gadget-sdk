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

#include "giga_ws.h"

#include <cstring>

namespace giga::link {
namespace {

[[nodiscard]] constexpr bool IsControl(WsOpcode op) noexcept {
  return (static_cast<uint8_t>(op) & 0x8u) != 0;
}

[[nodiscard]] constexpr bool IsKnownOpcode(uint8_t op) noexcept {
  return op == 0x0 || op == 0x1 || op == 0x2 || op == 0x8 || op == 0x9 ||
      op == 0xA;
}

}  // namespace

size_t WsClientHeaderSize(size_t payloadLen) noexcept {
  if (payloadLen <= 125) {
    return 2 + 4;
  }
  if (payloadLen <= 0xFFFFu) {
    return 2 + 2 + 4;
  }
  return 2 + 8 + 4;
}

nc::StatusWithSize WsEncodeClientHeader(
    WsOpcode opcode,
    bool fin,
    size_t payloadLen,
    const uint8_t mask[4],
    nc::ByteSpan out) noexcept {
  const uint8_t op = static_cast<uint8_t>(opcode);
  if (mask == nullptr || !IsKnownOpcode(op)) {
    return nc::StatusWithSize(nc::Status::InvalidArgument(), 0);
  }
  if (IsControl(opcode) && (!fin || payloadLen > kWsMaxControlPayload)) {
    return nc::StatusWithSize(nc::Status::InvalidArgument(), 0);
  }
  const size_t size = WsClientHeaderSize(payloadLen);
  if (out.data() == nullptr || out.size() < size) {
    return nc::StatusWithSize(nc::Status::ResourceExhausted(), 0);
  }
  uint8_t* p = out.data();
  p[0] = static_cast<uint8_t>((fin ? 0x80u : 0x00u) | op);
  size_t at = 2;
  if (payloadLen <= 125) {
    p[1] = static_cast<uint8_t>(0x80u | payloadLen);
  } else if (payloadLen <= 0xFFFFu) {
    p[1] = 0x80u | 126u;
    p[2] = static_cast<uint8_t>(payloadLen >> 8);
    p[3] = static_cast<uint8_t>(payloadLen);
    at = 4;
  } else {
    p[1] = 0x80u | 127u;
    const uint64_t len = static_cast<uint64_t>(payloadLen);
    for (int i = 0; i < 8; ++i) {
      p[2 + i] = static_cast<uint8_t>(len >> (56 - 8 * i));
    }
    at = 10;
  }
  std::memcpy(p + at, mask, 4);
  return nc::StatusWithSize(nc::OkStatus(), size);
}

void WsApplyMask(nc::ByteSpan data, const uint8_t mask[4],
                 size_t maskOffset) noexcept {
  if (data.data() == nullptr || mask == nullptr) {
    return;
  }
  for (size_t i = 0; i < data.size(); ++i) {
    data[i] = static_cast<uint8_t>(data[i] ^ mask[(maskOffset + i) & 3u]);
  }
}

WsReceiver::WsReceiver(nc::ByteSpan messageBuffer, size_t maxMessage) noexcept
    : buffer_(messageBuffer),
      maxMessage_(maxMessage <= messageBuffer.size() ? maxMessage
                                                     : messageBuffer.size()) {
  if (buffer_.data() == nullptr) {
    maxMessage_ = 0;
  }
}

void WsReceiver::Reset() noexcept {
  stage_ = Stage::Header;
  std::memset(header_, 0, sizeof(header_));
  headerHave_ = 0;
  headerNeed_ = 2;
  fin_ = false;
  opcode_ = WsOpcode::Binary;
  payloadLen_ = 0;
  payloadHave_ = 0;
  fragmented_ = false;
  messageLen_ = 0;
  messageReady_ = false;
  std::memset(control_, 0, sizeof(control_));
  controlLen_ = 0;
  closeCode_ = 0;
  error_ = Error::None;
}

WsReceiver::Event WsReceiver::Fail(Error error) noexcept {
  stage_ = Stage::Failed;
  error_ = error;
  messageLen_ = 0;
  controlLen_ = 0;
  return Event::Error;
}

WsReceiver::Event WsReceiver::Feed(nc::ConstByteSpan in,
                                   size_t& consumed) noexcept {
  consumed = 0;
  if (stage_ == Stage::Failed) {
    return Event::Error;
  }
  if (stage_ == Stage::Closed) {
    return in.empty() ? Event::None : Fail(Error::AfterClose);
  }
  if (in.data() == nullptr && !in.empty()) {
    return Event::None;
  }
  if (messageReady_) {
    // The previous binary message is no longer the caller's.
    messageReady_ = false;
    messageLen_ = 0;
  }

  while (consumed < in.size()) {
    if (stage_ == Stage::Header) {
      header_[headerHave_++] = in[consumed++];
      if (headerHave_ == 2) {
        const uint8_t b0 = header_[0];
        const uint8_t b1 = header_[1];
        if ((b0 & 0x70u) != 0) {
          return Fail(Error::ReservedBits);
        }
        const uint8_t op = b0 & 0x0Fu;
        if (!IsKnownOpcode(op)) {
          return Fail(Error::UnknownOpcode);
        }
        if ((b1 & 0x80u) != 0) {
          return Fail(Error::MaskedServerFrame);
        }
        fin_ = (b0 & 0x80u) != 0;
        opcode_ = static_cast<WsOpcode>(op);
        const uint8_t len7 = b1 & 0x7Fu;
        if (opcode_ == WsOpcode::Text) {
          return Fail(Error::TextFrame);
        }
        if (IsControl(opcode_)) {
          if (!fin_) {
            return Fail(Error::FragmentedControlFrame);
          }
          if (len7 > kWsMaxControlPayload) {
            return Fail(Error::ControlFrameTooLarge);
          }
          if (opcode_ == WsOpcode::Close && len7 == 1) {
            return Fail(Error::BadClosePayload);
          }
        } else if (opcode_ == WsOpcode::Continuation) {
          if (!fragmented_) {
            return Fail(Error::UnexpectedContinuation);
          }
        } else if (fragmented_) {  // Binary inside a fragmented message
          return Fail(Error::InterleavedDataFrame);
        }
        headerNeed_ = len7 == 126 ? 4 : len7 == 127 ? 10 : 2;
        payloadLen_ = len7;
      }
      if (headerHave_ == headerNeed_) {
        Event ev = HeaderComplete();
        if (ev != Event::None) {
          return ev;
        }
      }
      continue;
    }

    // Payload.
    const uint64_t left = payloadLen_ - payloadHave_;
    const size_t avail = in.size() - consumed;
    const size_t n = left < avail ? static_cast<size_t>(left) : avail;
    if (n > 0 && IsControl(opcode_)) {
      std::memcpy(control_ + payloadHave_, in.data() + consumed, n);
    } else if (n > 0) {
      std::memcpy(buffer_.data() + messageLen_, in.data() + consumed, n);
      messageLen_ += n;
    }
    payloadHave_ += n;
    consumed += n;
    if (payloadHave_ == payloadLen_) {
      Event ev = FrameComplete();
      if (ev != Event::None) {
        return ev;
      }
    }
  }
  return Event::None;
}

WsReceiver::Event WsReceiver::HeaderComplete() noexcept {
  if (headerNeed_ == 4) {
    payloadLen_ = (static_cast<uint64_t>(header_[2]) << 8) | header_[3];
    if (payloadLen_ < 126) {
      return Fail(Error::NonMinimalLength);
    }
  } else if (headerNeed_ == 10) {
    if ((header_[2] & 0x80u) != 0) {
      return Fail(Error::LengthOverflow);
    }
    uint64_t len = 0;
    for (int i = 0; i < 8; ++i) {
      len = (len << 8) | header_[2 + i];
    }
    if (len <= 0xFFFFu) {
      return Fail(Error::NonMinimalLength);
    }
    payloadLen_ = len;
  }
  payloadHave_ = 0;
  if (IsControl(opcode_)) {
    controlLen_ = static_cast<size_t>(payloadLen_);
  } else {
    if (opcode_ == WsOpcode::Binary) {
      messageLen_ = 0;  // a new message
    }
    lastRequested_ = static_cast<uint64_t>(messageLen_) +
        (payloadLen_ > UINT64_MAX - messageLen_ ? UINT64_MAX - messageLen_ : payloadLen_);
    if (payloadLen_ > static_cast<uint64_t>(maxMessage_ - messageLen_)) {
      return Fail(Error::MessageTooLarge);
    }
  }
  stage_ = Stage::Payload;
  if (payloadLen_ == 0) {
    return FrameComplete();
  }
  return Event::None;
}

WsReceiver::Event WsReceiver::FrameComplete() noexcept {
  stage_ = Stage::Header;
  headerHave_ = 0;
  headerNeed_ = 2;
  switch (opcode_) {
    case WsOpcode::Binary:
    case WsOpcode::Continuation:
      if (!fin_) {
        fragmented_ = true;
        return Event::None;
      }
      fragmented_ = false;
      messageReady_ = true;
      return Event::Binary;
    case WsOpcode::Ping:
      return Event::Ping;
    case WsOpcode::Pong:
      return Event::Pong;
    case WsOpcode::Close:
      closeCode_ = static_cast<uint16_t>(
          controlLen_ >= 2 ? (control_[0] << 8) | control_[1] : 1005);
      stage_ = Stage::Closed;
      return Event::Close;
    case WsOpcode::Text:
      break;
  }
  return Fail(Error::TextFrame);
}

}  // namespace giga::link
