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

// giga_ws: client header encoding, masking, and the strict streaming receiver.

#include <cstring>

#include "giga_ws.h"
#include "test_registry.h"
#include "test_support.h"

namespace giga::test {
namespace {

using gl::WsOpcode;
using gl::WsReceiver;
using Ev = WsReceiver::Event;
using Err = WsReceiver::Error;

// A server frame. lenForm: 0 = minimal, 126/127 = force that encoding.
Bytes Frame(uint8_t opcode, const Bytes& payload, bool fin = true, uint8_t rsv = 0,
            bool masked = false, int lenForm = 0) {
  Bytes f;
  f.push_back(static_cast<uint8_t>((fin ? 0x80 : 0) | rsv | opcode));
  const uint8_t m = masked ? 0x80 : 0;
  const size_t n = payload.size();
  if ((lenForm == 0 && n <= 125)) {
    f.push_back(static_cast<uint8_t>(m | n));
  } else if ((lenForm == 0 && n <= 0xFFFF) || lenForm == 126) {
    f.push_back(static_cast<uint8_t>(m | 126));
    f.push_back(static_cast<uint8_t>(n >> 8));
    f.push_back(static_cast<uint8_t>(n));
  } else {
    f.push_back(static_cast<uint8_t>(m | 127));
    for (int i = 0; i < 8; ++i) f.push_back(static_cast<uint8_t>(static_cast<uint64_t>(n) >> (56 - 8 * i)));
  }
  if (masked) {
    f.insert(f.end(), {0, 0, 0, 0});
  }
  f.insert(f.end(), payload.begin(), payload.end());
  return f;
}

// Feeds everything; returns the events in order (stops after Error/Close).
std::vector<Ev> FeedAll(WsReceiver& rx, const Bytes& in, std::vector<Bytes>* messages = nullptr,
                        size_t step = SIZE_MAX) {
  std::vector<Ev> evs;
  size_t at = 0;
  int guard = 0;
  while (at < in.size() && guard++ < 1000000) {
    const size_t n = std::min(step, in.size() - at);
    size_t used = 0;
    Ev ev = rx.Feed(nc::ConstByteSpan(in.data() + at, n), used);
    at += used;
    if (ev != Ev::None) {
      evs.push_back(ev);
      if (ev == Ev::Binary && messages) {
        messages->emplace_back(rx.message().data(), rx.message().data() + rx.message().size());
      }
      if (ev == Ev::Error || ev == Ev::Close) break;
    } else if (used == 0) {
      break;
    }
  }
  return evs;
}

Err FirstError(const Bytes& in, size_t cap = 1024) {
  Bytes buf(cap);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), cap);
  auto evs = FeedAll(rx, in);
  return !evs.empty() && evs.back() == Ev::Error ? rx.error() : Err::None;
}

}  // namespace

TEST(ws_encode_header_lengths) {
  const uint8_t mask[4] = {0xA1, 0xB2, 0xC3, 0xD4};
  uint8_t out[16];
  struct Case {
    size_t len;
    size_t size;
  } cases[] = {{0, 6}, {125, 6}, {126, 8}, {65535, 8}, {65536, 14}, {1u << 20, 14}};
  for (const auto& c : cases) {
    CHECK(gl::WsClientHeaderSize(c.len) == c.size);
    nc::StatusWithSize r = gl::WsEncodeClientHeader(WsOpcode::Binary, true, c.len, mask, nc::ByteSpan(out, sizeof(out)));
    CHECK(r.ok() && r.size() == c.size);
    CHECK(out[0] == 0x82);
    CHECK((out[1] & 0x80) != 0);  // masked
    CHECK(std::memcmp(out + c.size - 4, mask, 4) == 0);
    if (c.len <= 125) {
      CHECK((out[1] & 0x7F) == c.len);
    } else if (c.len <= 0xFFFF) {
      CHECK((out[1] & 0x7F) == 126 && ((out[2] << 8) | out[3]) == static_cast<int>(c.len));
    } else {
      uint64_t v = 0;
      for (int i = 0; i < 8; ++i) v = v << 8 | out[2 + i];
      CHECK((out[1] & 0x7F) == 127 && v == c.len);
    }
  }
}

TEST(ws_encode_rejects_bad_control_and_small_buffer) {
  const uint8_t mask[4] = {1, 2, 3, 4};
  uint8_t out[16];
  CHECK(gl::WsEncodeClientHeader(WsOpcode::Ping, false, 0, mask, nc::ByteSpan(out, 16)).status().IsInvalidArgument());
  CHECK(gl::WsEncodeClientHeader(WsOpcode::Pong, true, 126, mask, nc::ByteSpan(out, 16)).status().IsInvalidArgument());
  CHECK(gl::WsEncodeClientHeader(static_cast<WsOpcode>(0x3), true, 0, mask, nc::ByteSpan(out, 16)).status().IsInvalidArgument());
  CHECK(gl::WsEncodeClientHeader(WsOpcode::Binary, true, 0, nullptr, nc::ByteSpan(out, 16)).status().IsInvalidArgument());
  CHECK(gl::WsEncodeClientHeader(WsOpcode::Binary, true, 70000, mask, nc::ByteSpan(out, 13)).status().IsResourceExhausted());
  CHECK(gl::WsEncodeClientHeader(WsOpcode::Close, true, 2, mask, nc::ByteSpan(out, 6)).ok());
}

TEST(ws_mask_roundtrip_with_offset) {
  const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
  Bytes data(37);
  for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * 7);
  Bytes whole = data;
  gl::WsApplyMask(nc::ByteSpan(whole.data(), whole.size()), mask);
  Bytes pieces = data;
  gl::WsApplyMask(nc::ByteSpan(pieces.data(), 5), mask, 0);
  gl::WsApplyMask(nc::ByteSpan(pieces.data() + 5, 32), mask, 5);
  CHECK(whole == pieces);
  CHECK(whole[1] == (data[1] ^ 0x22));
  gl::WsApplyMask(nc::ByteSpan(whole.data(), whole.size()), mask);
  CHECK(whole == data);
}

TEST(ws_receive_whole_and_bytewise) {
  const Bytes payload = Str("hello noise");
  Bytes in = Frame(0x2, payload);
  for (size_t step : {SIZE_MAX, size_t{1}, size_t{3}}) {
    Bytes buf(64);
    WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 64);
    std::vector<Bytes> msgs;
    auto evs = FeedAll(rx, in, &msgs, step);
    CHECK(evs.size() == 1 && evs[0] == Ev::Binary);
    CHECK(msgs.size() == 1 && msgs[0] == payload);
  }
}

TEST(ws_receive_back_to_back_stops_at_each_event) {
  Bytes in = Frame(0x2, Str("one"));
  Bytes two = Frame(0x2, Str("two"));
  in.insert(in.end(), two.begin(), two.end());
  Bytes buf(64);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 64);
  size_t used = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(in.data(), in.size()), used) == Ev::Binary);
  CHECK(used == 5);
  CHECK(Bytes(rx.message().data(), rx.message().data() + rx.message().size()) == Str("one"));
  size_t used2 = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(in.data() + used, in.size() - used), used2) == Ev::Binary);
  CHECK(Bytes(rx.message().data(), rx.message().data() + rx.message().size()) == Str("two"));
}

TEST(ws_receive_fragmented_with_interleaved_ping) {
  Bytes in = Frame(0x2, Str("abc"), false);
  Bytes ping = Frame(0x9, Str("p"));
  Bytes mid = Frame(0x0, Str("def"), false);
  Bytes last = Frame(0x0, Str("gh"), true);
  in.insert(in.end(), ping.begin(), ping.end());
  in.insert(in.end(), mid.begin(), mid.end());
  in.insert(in.end(), last.begin(), last.end());
  Bytes buf(16);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 16);
  std::vector<Bytes> msgs;
  size_t at = 0;
  size_t used = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(in.data(), in.size()), used) == Ev::Ping);
  CHECK(rx.in_fragmented_message());
  CHECK(Bytes(rx.control_payload().data(), rx.control_payload().data() + 1) == Str("p"));
  at += used;
  auto evs = FeedAll(rx, Bytes(in.begin() + static_cast<long>(at), in.end()), &msgs);
  CHECK(evs.size() == 1 && evs[0] == Ev::Binary);
  CHECK(msgs.size() == 1 && msgs[0] == Str("abcdefgh"));
  CHECK(!rx.in_fragmented_message());
}

TEST(ws_receive_extended_lengths) {
  Bytes p16(200, 0x42), p64(70000, 0x24);
  Bytes buf(80000);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 80000);
  std::vector<Bytes> msgs;
  Bytes in = Frame(0x2, p16);
  Bytes in64 = Frame(0x2, p64);
  in.insert(in.end(), in64.begin(), in64.end());
  auto evs = FeedAll(rx, in, &msgs, 4096);
  CHECK(evs.size() == 2);
  CHECK(msgs.size() == 2 && msgs[0] == p16 && msgs[1] == p64);
}

TEST(ws_receive_zero_length_and_pong) {
  Bytes buf(8);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 8);
  Bytes in = Frame(0x2, Bytes());
  Bytes pong = Frame(0xA, Str("x"));
  in.insert(in.end(), pong.begin(), pong.end());
  std::vector<Bytes> msgs;
  auto evs = FeedAll(rx, in, &msgs);
  CHECK(evs.size() == 2 && evs[0] == Ev::Binary && evs[1] == Ev::Pong);
  CHECK(msgs.size() == 1 && msgs[0].empty());
}

TEST(ws_receive_close) {
  Bytes buf(8);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 8);
  Bytes in = Frame(0x8, {0x03, 0xE8, 'b', 'y', 'e'});
  in.push_back(0x82);  // anything after Close
  size_t used = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(in.data(), in.size()), used) == Ev::Close);
  CHECK(rx.close_code() == 1000);
  size_t used2 = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(in.data() + used, in.size() - used), used2) == Ev::Error);
  CHECK(rx.error() == Err::AfterClose);
  WsReceiver rx2(nc::ByteSpan(buf.data(), buf.size()), 8);
  Bytes empty = Frame(0x8, Bytes());
  CHECK(rx2.Feed(nc::ConstByteSpan(empty.data(), empty.size()), used) == Ev::Close);
  CHECK(rx2.close_code() == 1005);
}

TEST(ws_receive_strict_errors) {
  CHECK(FirstError(Frame(0x2, Str("a"), true, 0x40)) == Err::ReservedBits);
  CHECK(FirstError(Frame(0x2, Str("a"), true, 0x10)) == Err::ReservedBits);
  CHECK(FirstError(Frame(0x2, Str("a"), true, 0, true)) == Err::MaskedServerFrame);
  CHECK(FirstError(Frame(0x3, Str("a"))) == Err::UnknownOpcode);
  CHECK(FirstError(Frame(0xB, Str("a"))) == Err::UnknownOpcode);
  CHECK(FirstError(Frame(0x1, Str("text"))) == Err::TextFrame);
  CHECK(FirstError(Frame(0x2, Bytes(10), true, 0, false, 126)) == Err::NonMinimalLength);
  CHECK(FirstError(Frame(0x2, Bytes(300), true, 0, false, 127)) == Err::NonMinimalLength);
  Bytes huge = {0x82, 127, 0x80, 0, 0, 0, 0, 0, 0, 1};
  CHECK(FirstError(huge) == Err::LengthOverflow);
  CHECK(FirstError(Frame(0x2, Bytes(1025))) == Err::MessageTooLarge);
  Bytes ctl = {0x89, 126, 0x00, 0x7E};
  CHECK(FirstError(ctl) == Err::ControlFrameTooLarge);
  CHECK(FirstError(Frame(0x9, Str("p"), false)) == Err::FragmentedControlFrame);
  CHECK(FirstError(Frame(0x0, Str("c"))) == Err::UnexpectedContinuation);
  Bytes inter = Frame(0x2, Str("a"), false);
  Bytes inter2 = Frame(0x2, Str("b"));
  inter.insert(inter.end(), inter2.begin(), inter2.end());
  CHECK(FirstError(inter) == Err::InterleavedDataFrame);
  CHECK(FirstError(Frame(0x8, Str("x"))) == Err::BadClosePayload);
}

TEST(ws_receive_limit_counts_all_fragments) {
  Bytes in = Frame(0x2, Bytes(600), false);
  Bytes more = Frame(0x0, Bytes(600), true);
  in.insert(in.end(), more.begin(), more.end());
  CHECK(FirstError(in, 1024) == Err::MessageTooLarge);
  CHECK(FirstError(in, 1200) == Err::None);
}

TEST(ws_receive_error_is_sticky_until_reset) {
  Bytes buf(16);
  WsReceiver rx(nc::ByteSpan(buf.data(), buf.size()), 16);
  Bytes bad = Frame(0x1, Str("t"));
  size_t used = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(bad.data(), bad.size()), used) == Ev::Error);
  Bytes good = Frame(0x2, Str("ok"));
  CHECK(rx.Feed(nc::ConstByteSpan(good.data(), good.size()), used) == Ev::Error);
  CHECK(used == 0);
  rx.Reset();
  CHECK(rx.Feed(nc::ConstByteSpan(good.data(), good.size()), used) == Ev::Binary);
}

TEST(ws_receive_zero_capacity_buffer) {
  WsReceiver rx(nc::ByteSpan(), 100);
  Bytes empty = Frame(0x2, Bytes());
  size_t used = 0;
  CHECK(rx.Feed(nc::ConstByteSpan(empty.data(), empty.size()), used) == Ev::Binary);
  Bytes one = Frame(0x2, Str("x"));
  CHECK(rx.Feed(nc::ConstByteSpan(one.data(), one.size()), used) == Ev::Error);
  CHECK(rx.error() == Err::MessageTooLarge);
}

}  // namespace giga::test
