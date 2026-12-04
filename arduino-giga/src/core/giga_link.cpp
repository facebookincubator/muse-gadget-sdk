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

#include "giga_link.h"

#include <cstring>

namespace giga::link {
namespace {

constexpr int kMaxPollRounds = 16;
constexpr int kMaxReadsPerPump = 8;
// The smallest inbound bound that still holds a Noise message 2.
constexpr size_t kMinInboundWsPayload = 256;
constexpr size_t kMinScratch = 256;

[[nodiscard]] bool Overlap(nc::ByteSpan a, nc::ByteSpan b) noexcept {
  if (a.empty() || b.empty()) {
    return false;
  }
  const uintptr_t a0 = reinterpret_cast<uintptr_t>(a.data());
  const uintptr_t b0 = reinterpret_cast<uintptr_t>(b.data());
  return a0 < b0 + b.size() && b0 < a0 + a.size();
}

void Zero(nc::ByteSpan s) noexcept {
  if (s.data() != nullptr && !s.empty()) {
    volatile uint8_t* p = s.data();
    for (size_t i = 0; i < s.size(); ++i) {
      p[i] = 0;
    }
  }
}

[[nodiscard]] bool SupportedService(nc::ServiceType s) noexcept {
  return s == nc::ServiceType::Gadget || s == nc::ServiceType::Daemon;
}

[[nodiscard]] nc::StringView ResetReason(nc::ResetCode code) noexcept {
  switch (code) {
    case nc::ResetCode::Cancelled:
      return nc::StringView("cancelled");
    case nc::ResetCode::Timeout:
      return nc::StringView("timeout");
    case nc::ResetCode::ProtocolError:
      return nc::StringView("protocol error");
    default:
      return nc::StringView();
  }
}

// A Start* failure on a frame the core built itself: the backend (RNG) if it
// says so, otherwise the core's own sizing.
[[nodiscard]] CloseReason StartFailureReason(nc::Status s) noexcept {
  return s.IsUnavailable() || s.IsInternal() ? CloseReason::CryptoFailure
                                             : CloseReason::InternalError;
}

}  // namespace

LinkCore::LinkCore(nc::CryptoBackend& backend, Clock& clock) noexcept
    : backend_(backend), clock_(clock) {}

LinkCore::~LinkCore() noexcept {
  if (state_ == LinkState::Handshaking || state_ == LinkState::Established) {
    Fail(CloseReason::LocalClose);
  }
}

// ---- Setup ------------------------------------------------------------------

bool LinkCore::ValidateBuffers(const LinkBuffers& b,
                               const LinkLimits& l) const noexcept {
  const nc::ByteSpan all[] = {b.ws_tx,       b.ws_rx,       b.transport_scratch,
                              b.reassembly,  b.svc_scratch, b.env_scratch,
                              b.control_tx,  b.control_rx};
  constexpr size_t kCount = sizeof(all) / sizeof(all[0]);
  for (size_t i = 0; i < kCount; ++i) {
    if (all[i].data() == nullptr || all[i].empty()) {
      return false;
    }
    for (size_t j = i + 1; j < kCount; ++j) {
      if (Overlap(all[i], all[j])) {
        return false;
      }
    }
  }
  if (l.max_inbound_ws_payload < kMinInboundWsPayload ||
      l.max_inbound_ws_payload > kMaxInboundWsPayloadCeiling) {
    return false;
  }
  if (b.ws_rx.size() < l.max_inbound_ws_payload ||
      b.transport_scratch.size() <
          l.max_inbound_ws_payload - nc::Transport::kTagSize) {
    return false;
  }
  if (b.svc_scratch.size() < kMinScratch || b.env_scratch.size() < kMinScratch) {
    return false;
  }
  const size_t txNeed =
      kWsTxHeadroom + b.env_scratch.size() + kOutboundFrameOverhead;
  if (b.ws_tx.size() < txNeed ||
      b.ws_tx.size() < kWsTxHeadroom + nc::InitiatorHandshake::kMinMessage3Size ||
      b.ws_tx.size() < kWsTxHeadroom + kWsMaxControlPayload) {
    return false;
  }
  if (b.control_tx.size() < 5 || l.control_chunk_max < 5) {
    return false;
  }
  return true;
}

LinkResult LinkCore::Begin(ByteStream& stream,
                           const LinkBuffers& buffers,
                           const LinkLimits& limits,
                           const LinkCallbacks& callbacks) noexcept {
  if (callbackDepth_ != 0) {
    return LinkResult::Reentrant;
  }
  if (state_ == LinkState::Handshaking || state_ == LinkState::Established) {
    return LinkResult::NotReady;
  }
  if (!ValidateBuffers(buffers, limits)) {
    return LinkResult::InvalidArgument;
  }

  io_ = &stream;
  buf_ = buffers;
  limits_ = limits;
  cb_ = callbacks;
  stats_ = LinkStats{};
  for (auto& s : streams_) {
    s = Stream{};
  }
  for (auto& r : resets_) {
    r = PendingReset{};
  }
  nextStreamId_ = kFirstRequestStreamId;
  controlState_ = ControlState::None;
  controlStatus_ = 0;
  controlDeadlineMs_ = 0;
  controlTxLen_ = controlTxSent_ = 0;
  ctrlHeadLen_ = 0;
  ctrlMsgLen_ = ctrlMsgHave_ = ctrlSkip_ = 0;
  ctrlInMessage_ = false;
  txOffset_ = txLen_ = 0;
  rxStashOff_ = rxStashLen_ = 0;
  pongPending_ = false;
  pongLen_ = 0;
  msg3Pending_ = false;
  closeReason_ = CloseReason::None;

  session_.emplace(backend_);
  rx_.emplace(buf_.ws_rx, limits_.max_inbound_ws_payload);

  const uint64_t now = clock_.NowMs();
  beganMs_ = lastRxMs_ = lastTxMs_ = txProgressMs_ = lastPingMs_ = now;
  state_ = LinkState::Handshaking;

  nc::StatusWithSize msg1 = session_->WriteHandshakeMessage1(nc::ByteSpan(
      buf_.ws_tx.data() + kWsTxHeadroom, buf_.ws_tx.size() - kWsTxHeadroom));
  if (!msg1.ok()) {
    stats_.last_noise_status = static_cast<uint8_t>(msg1.status().code());
    Fail(CloseReason::CryptoFailure);
    return LinkResult::Failed;
  }
  if (!QueueWsFrame(WsOpcode::Binary, msg1.size())) {
    return LinkResult::Failed;
  }
  return LinkResult::Ok;
}

// ---- Poll ---------------------------------------------------------------------

LinkState LinkCore::Poll() noexcept {
  if (callbackDepth_ != 0 ||
      (state_ != LinkState::Handshaking && state_ != LinkState::Established)) {
    return state_;
  }
  const uint64_t now = clock_.NowMs();
  for (int round = 0; round < kMaxPollRounds; ++round) {
    const uint32_t before = work_;
    if (!PumpTx(now)) {
      return state_;
    }
    if (txLen_ == 0 && !FillTx(now)) {
      return state_;
    }
    if (!PumpTx(now)) {
      return state_;
    }
    if (!PumpRx(now)) {
      return state_;
    }
    if (work_ == before) {
      break;
    }
  }
  CheckTimeouts(now);
  return state_;
}

bool LinkCore::PumpTx(uint64_t now) noexcept {
  while (txLen_ > 0) {
    size_t written = 0;
    const IoStatus s = io_->Write(
        nc::ConstByteSpan(buf_.ws_tx.data() + txOffset_, txLen_), written);
    if (s == IoStatus::Closed) {
      Fail(CloseReason::PeerClosed);
      return false;
    }
    if (s == IoStatus::Error || written > txLen_) {
      Fail(CloseReason::IoError);
      return false;
    }
    if (s == IoStatus::WouldBlock || written == 0) {
      return true;
    }
    txOffset_ += written;
    txLen_ -= written;
    txProgressMs_ = lastTxMs_ = now;
    ++work_;
  }
  return true;
}

bool LinkCore::QueueWsFrame(WsOpcode opcode, size_t payloadLen) noexcept {
  uint8_t mask[4];
  nc::Status rnd = backend_.Random(nc::ByteSpan(mask, sizeof(mask)));
  if (!rnd.ok()) {
    stats_.last_noise_status = static_cast<uint8_t>(rnd.code());
    Fail(CloseReason::CryptoFailure);
    return false;
  }
  const size_t header = WsClientHeaderSize(payloadLen);
  nc::StatusWithSize h = WsEncodeClientHeader(
      opcode, true, payloadLen, mask,
      nc::ByteSpan(buf_.ws_tx.data() + kWsTxHeadroom - header, header));
  if (!h.ok() || h.size() != header) {
    Fail(CloseReason::InternalError);
    return false;
  }
  WsApplyMask(nc::ByteSpan(buf_.ws_tx.data() + kWsTxHeadroom, payloadLen), mask);
  txOffset_ = kWsTxHeadroom - header;
  txLen_ = header + payloadLen;
  txProgressMs_ = clock_.NowMs();
  ++stats_.ws_frames_tx;
  ++work_;
  return true;
}

bool LinkCore::QueueControlFrame(WsOpcode opcode,
                                 nc::ConstByteSpan payload) noexcept {
  if (payload.size() > kWsMaxControlPayload) {
    Fail(CloseReason::InternalError);
    return false;
  }
  if (!payload.empty()) {
    std::memcpy(buf_.ws_tx.data() + kWsTxHeadroom, payload.data(),
                payload.size());
  }
  return QueueWsFrame(opcode, payload.size());
}

bool LinkCore::FillTx(uint64_t now) noexcept {
  if (txLen_ != 0) {
    return true;
  }
  const nc::ByteSpan txPayload(buf_.ws_tx.data() + kWsTxHeadroom,
                               buf_.ws_tx.size() - kWsTxHeadroom);

  if (msg3Pending_) {
    msg3Pending_ = false;
    // Empty payload: the bearer went in the upgrade's Authorization header.
    nc::StatusWithSize msg3 =
        session_->WriteHandshakeMessage3(nc::ConstByteSpan(), txPayload);
    if (!msg3.ok()) {
      stats_.last_noise_status = static_cast<uint8_t>(msg3.status().code());
      Fail(CloseReason::CryptoFailure);
      return false;
    }
    if (!QueueWsFrame(WsOpcode::Binary, msg3.size())) {
      return false;
    }
    state_ = LinkState::Established;
    lastRxMs_ = now;  // the idle clock starts with the session
    if (cb_.on_established != nullptr) {
      CallbackScope scope(*this);
      cb_.on_established(cb_.ctx);
    }
    return true;
  }

  if (pongPending_) {
    pongPending_ = false;
    return QueueControlFrame(WsOpcode::Pong,
                             nc::ConstByteSpan(pongPayload_, pongLen_));
  }

  if (state_ != LinkState::Established) {
    return true;
  }

  for (int step = 0; step < 3; ++step) {
    if (session_->HasOutboundWebSocketPayload()) {
      nc::StatusWithSize out = session_->WriteNextOutboundWebSocketPayload(txPayload);
      if (!out.ok()) {
        stats_.last_noise_status = static_cast<uint8_t>(out.status().code());
        Fail(out.status().IsResourceExhausted() ? CloseReason::InternalError
                                                : CloseReason::CryptoFailure);
        return false;
      }
      return QueueWsFrame(WsOpcode::Binary, out.size());
    }

    // A queued reset, oldest first.
    PendingReset* reset = nullptr;
    for (auto& r : resets_) {
      if (r.id != 0) {
        reset = &r;
        break;
      }
    }
    if (reset != nullptr) {
      nc::ResetView view{reset->code, ResetReason(reset->code)};
      nc::StatusWithSize r = session_->StartOutboundReset(
          reset->service, reset->id, view, buf_.svc_scratch, buf_.env_scratch);
      *reset = PendingReset{};
      if (!r.ok()) {
        stats_.last_noise_status = static_cast<uint8_t>(r.status().code());
        Fail(StartFailureReason(r.status()));
        return false;
      }
      ++stats_.resets_tx;
      continue;
    }

    // The next piece of the control message.
    if (controlTxLen_ != 0 && (controlState_ == ControlState::Opening ||
                               controlState_ == ControlState::Open)) {
      size_t chunkMax = limits_.control_chunk_max;
      const size_t bodyMax = MaxBodyChunk();
      if (bodyMax < chunkMax) {
        chunkMax = bodyMax;
      }
      size_t n = controlTxLen_ - controlTxSent_;
      if (n > chunkMax) {
        n = chunkMax;
      }
      nc::BodyChunkView chunk{
          nc::ConstByteSpan(buf_.control_tx.data() + controlTxSent_, n), false};
      nc::StatusWithSize r = session_->StartOutboundBodyChunk(
          controlService_, kControlStreamId, chunk, buf_.svc_scratch,
          buf_.env_scratch);
      if (!r.ok() || n == 0) {
        stats_.last_noise_status = static_cast<uint8_t>(r.status().code());
        Fail(n == 0 ? CloseReason::InternalError : StartFailureReason(r.status()));
        return false;
      }
      controlTxSent_ += n;
      if (controlTxSent_ == controlTxLen_) {
        Zero(nc::ByteSpan(buf_.control_tx.data(), controlTxLen_));
        controlTxLen_ = controlTxSent_ = 0;
        ++stats_.control_messages_tx;
      }
      continue;
    }
    break;
  }

  if (limits_.keepalive_interval_ms != 0) {
    const uint64_t interval = limits_.keepalive_interval_ms;
    const bool txIdle = now - lastTxMs_ >= interval;
    const bool rxIdle =
        now - lastRxMs_ >= interval && now - lastPingMs_ >= interval;
    if (txIdle || rxIdle) {
      lastPingMs_ = now;
      ++stats_.pings_tx;
      return QueueControlFrame(WsOpcode::Ping, nc::ConstByteSpan());
    }
  }
  return true;
}

bool LinkCore::PumpRx(uint64_t now) noexcept {
  for (int i = 0; i < kMaxReadsPerPump; ++i) {
    if (rxStashOff_ == rxStashLen_) {
      size_t n = 0;
      const IoStatus s =
          io_->Read(nc::ByteSpan(rxStash_, sizeof(rxStash_)), n);
      if (s == IoStatus::Closed) {
        Fail(CloseReason::PeerClosed);
        return false;
      }
      if (s == IoStatus::Error || n > sizeof(rxStash_)) {
        Fail(CloseReason::IoError);
        return false;
      }
      if (s == IoStatus::WouldBlock || n == 0) {
        return true;
      }
      rxStashOff_ = 0;
      rxStashLen_ = n;
      lastRxMs_ = now;
      ++work_;
    }
    size_t used = 0;
    const WsReceiver::Event ev = rx_->Feed(
        nc::ConstByteSpan(rxStash_ + rxStashOff_, rxStashLen_ - rxStashOff_),
        used);
    rxStashOff_ += used;
    if (ev != WsReceiver::Event::None) {
      ++work_;
      if (!OnWsEvent(ev, now)) {
        return false;
      }
    }
  }
  return true;
}

bool LinkCore::OnWsEvent(WsReceiver::Event ev, uint64_t now) noexcept {
  switch (ev) {
    case WsReceiver::Event::None:
      return true;
    case WsReceiver::Event::Binary:
      ++stats_.ws_messages_rx;
      return OnBinary(rx_->message(), now);
    case WsReceiver::Event::Ping: {
      ++stats_.pings_rx;
      const nc::ConstByteSpan p = rx_->control_payload();
      if (!p.empty()) {
        std::memcpy(pongPayload_, p.data(), p.size());
      }
      pongLen_ = p.size();
      pongPending_ = true;  // only the latest ping is answered (RFC 6455 5.5.3)
      return true;
    }
    case WsReceiver::Event::Pong:
      ++stats_.pongs_rx;
      return true;
    case WsReceiver::Event::Close: {
      // Best effort: echo the status code once, then end.
      if (txLen_ == 0) {
        const nc::ConstByteSpan p = rx_->control_payload();
        if (QueueControlFrame(WsOpcode::Close, p.subspan(0, p.size() >= 2 ? 2 : 0))) {
          size_t written = 0;
          (void)io_->Write(
              nc::ConstByteSpan(buf_.ws_tx.data() + txOffset_, txLen_), written);
        }
      }
      if (state_ != LinkState::Closed) {
        Fail(CloseReason::PeerClosed);
      }
      return false;
    }
    case WsReceiver::Event::Error:
      stats_.last_ws_error = static_cast<uint8_t>(rx_->error());
      if (rx_->error() == WsReceiver::Error::MessageTooLarge) {
        stats_.too_large_where = static_cast<uint8_t>(TooLargeWhere::WebSocketMessage);
        stats_.too_large_bytes = rx_->last_requested_length();
      }
      Fail(rx_->error() == WsReceiver::Error::MessageTooLarge
               ? CloseReason::FrameTooLarge
               : CloseReason::ProtocolError);
      return false;
  }
  return true;
}

bool LinkCore::OnBinary(nc::ConstByteSpan message, uint64_t now) noexcept {
  if (state_ == LinkState::Handshaking) {
    if (msg3Pending_ || !session_.has_value()) {
      Fail(CloseReason::ProtocolError);  // data before the handshake finished
      return false;
    }
    return OnHandshakeMessage2(message, now);
  }
  if (message.size() > stats_.max_ws_message_rx) {
    stats_.max_ws_message_rx = static_cast<uint32_t>(message.size());
  }

  nc::ClientSessionInboundResult r = session_->ProcessInboundWebSocketPayload(
      message,
      nc::ByteSpan(buf_.transport_scratch.data(),
                   limits_.max_inbound_ws_payload - nc::Transport::kTagSize),
      buf_.reassembly,
      nc::Span<nc::HeaderView>(headers_, kMaxResponseHeaders));
  switch (r.frame_status) {
    case nc::InboundFrameStatus::Complete:
      if (r.size > stats_.max_service_message_rx) {
        stats_.max_service_message_rx = static_cast<uint32_t>(r.size);
      }
      return DispatchFrame(r.frame, now);
    case nc::InboundFrameStatus::NeedMore:
      if (r.status.ok()) {
        return true;  // part of a message split across transport frames
      }
      stats_.last_noise_status = static_cast<uint8_t>(r.status.code());
      // The decrypted frame always fits transport_scratch (ValidateBuffers:
      // >= max_inbound_ws_payload - tag), so a refusal here is reassembly.
      stats_.too_large_where = static_cast<uint8_t>(
          r.status.IsResourceExhausted() ? TooLargeWhere::Reassembly : TooLargeWhere::TransportFrame);
      stats_.too_large_bytes = static_cast<uint64_t>(r.size) + message.size();
      Fail(CloseReason::FrameTooLarge);
      return false;
    case nc::InboundFrameStatus::Violation:
      break;
  }
  stats_.last_noise_status = static_cast<uint8_t>(r.status.code());
  Fail(CloseReason::ProtocolError);
  return false;
}

bool LinkCore::OnHandshakeMessage2(nc::ConstByteSpan message,
                                   uint64_t now) noexcept {
  size_t extra = 0;
  nc::Status st = session_->ReadHandshakeMessage2(
      message, buf_.transport_scratch, extra);
  // The responder's payload is not used; do not keep it around.
  Zero(nc::ByteSpan(buf_.transport_scratch.data(),
                    extra <= buf_.transport_scratch.size()
                        ? extra
                        : buf_.transport_scratch.size()));
  if (!st.ok()) {
    stats_.last_noise_status = static_cast<uint8_t>(st.code());
    if (st.IsResourceExhausted()) {
      stats_.too_large_where = static_cast<uint8_t>(TooLargeWhere::Handshake);
      stats_.too_large_bytes = message.size();
    }
    Fail(st.IsResourceExhausted() ? CloseReason::FrameTooLarge
                                  : CloseReason::HandshakeFailed);
    return false;
  }
  msg3Pending_ = true;
  return FillTx(now);
}

// ---- Inbound service frames -------------------------------------------------------

bool LinkCore::DispatchFrame(const nc::DecodedServiceFrame& frame,
                             uint64_t now) noexcept {
  if (frame.stream_id == kControlStreamId &&
      (controlState_ == ControlState::Opening ||
       controlState_ == ControlState::Open)) {
    return OnControlFrame(frame);
  }
  Stream* s = frame.stream_id >= kFirstRequestStreamId
      ? FindStream(frame.stream_id)
      : nullptr;
  if (s == nullptr) {
    ++stats_.unknown_stream_frames;  // cancelled, finished or never ours
    return true;
  }
  OnRequestFrame(*s, frame, now);
  return true;
}

bool LinkCore::OnControlFrame(const nc::DecodedServiceFrame& frame) noexcept {
  switch (frame.kind) {
    case nc::ServiceFrameKind::Response:
      if (controlState_ != ControlState::Opening) {
        Fail(CloseReason::ProtocolError);  // a second head
        return false;
      }
      controlStatus_ = frame.response.status;
      if (frame.response.status != 200) {
        Fail(CloseReason::ControlRejected);
        return false;
      }
      controlDeadlineMs_ = 0;
      SetControlState(ControlState::Open, 200);
      OnControlBytes(frame.response.body);
      if (frame.response.end_body) {
        Fail(CloseReason::ControlEnded);
        return false;
      }
      return true;
    case nc::ServiceFrameKind::BodyChunk:
      if (controlState_ != ControlState::Open) {
        Fail(CloseReason::ProtocolError);  // body before the head
        return false;
      }
      OnControlBytes(frame.body_chunk.data);
      if (frame.body_chunk.end_body) {
        Fail(CloseReason::ControlEnded);
        return false;
      }
      return true;
    case nc::ServiceFrameKind::Reset:
      Fail(CloseReason::ControlReset);
      return false;
    default:
      Fail(CloseReason::ProtocolError);
      return false;
  }
}

void LinkCore::OnControlBytes(nc::ConstByteSpan data) noexcept {
  size_t i = 0;
  while (i < data.size()) {
    const size_t left = data.size() - i;
    if (ctrlSkip_ != 0) {
      const size_t n = left < ctrlSkip_ ? left : ctrlSkip_;
      ctrlSkip_ -= static_cast<uint32_t>(n);
      i += n;
      continue;
    }
    if (!ctrlInMessage_) {
      ctrlHead_[ctrlHeadLen_++] = data[i++];
      if (ctrlHeadLen_ < 4) {
        continue;
      }
      ctrlHeadLen_ = 0;
      const uint32_t len = static_cast<uint32_t>(ctrlHead_[0]) |
          static_cast<uint32_t>(ctrlHead_[1]) << 8 |
          static_cast<uint32_t>(ctrlHead_[2]) << 16 |
          static_cast<uint32_t>(ctrlHead_[3]) << 24;
      if (len > buf_.control_rx.size()) {
        ctrlSkip_ = len;
        ++stats_.control_skipped;
        continue;
      }
      ctrlMsgLen_ = len;
      ctrlMsgHave_ = 0;
      ctrlInMessage_ = true;
      if (len != 0) {
        continue;
      }
    } else {
      const size_t want = ctrlMsgLen_ - ctrlMsgHave_;
      const size_t n = left < want ? left : want;
      std::memcpy(buf_.control_rx.data() + ctrlMsgHave_, data.data() + i, n);
      ctrlMsgHave_ += static_cast<uint32_t>(n);
      i += n;
      if (ctrlMsgHave_ < ctrlMsgLen_) {
        continue;
      }
    }
    // A whole message.
    ctrlInMessage_ = false;
    ++stats_.control_messages_rx;
    if (cb_.on_control_message != nullptr) {
      CallbackScope scope(*this);
      cb_.on_control_message(
          cb_.ctx, nc::ConstByteSpan(buf_.control_rx.data(), ctrlMsgLen_));
    }
    Zero(nc::ByteSpan(buf_.control_rx.data(), ctrlMsgLen_));
  }
}

void LinkCore::OnRequestFrame(Stream& s, const nc::DecodedServiceFrame& frame,
                              uint64_t now) noexcept {
  s.last_activity_ms = now;
  RequestEvent ev;
  ev.stream_id = s.id;
  switch (frame.kind) {
    case nc::ServiceFrameKind::Response: {
      if (s.head_seen) {
        const nc::ServiceType service = s.service;
        const int64_t id = s.id;
        FinishStream(s, RequestEnd::ProtocolError);
        QueueReset(id, service, nc::ResetCode::ProtocolError);
        return;
      }
      s.head_seen = true;
      s.deadline_ms = 0;
      s.body_bytes += frame.response.body.size();
      if (s.max_body != 0 && s.body_bytes > s.max_body) {
        const nc::ServiceType service = s.service;
        const int64_t id = s.id;
        FinishStream(s, RequestEnd::TooLarge);
        QueueReset(id, service, nc::ResetCode::Cancelled);
        return;
      }
      ev.kind = RequestEventKind::Head;
      ev.status = frame.response.status;
      ev.headers = frame.response.headers;
      ev.data = frame.response.body;
      ev.end_body = frame.response.end_body;
      {
        CallbackScope scope(*this);
        s.callback(s.ctx, ev);
      }
      if (frame.response.end_body) {
        FinishStream(s, RequestEnd::Complete);
      }
      return;
    }
    case nc::ServiceFrameKind::BodyChunk: {
      if (!s.head_seen) {
        const nc::ServiceType service = s.service;
        const int64_t id = s.id;
        FinishStream(s, RequestEnd::ProtocolError);
        QueueReset(id, service, nc::ResetCode::ProtocolError);
        return;
      }
      s.body_bytes += frame.body_chunk.data.size();
      if (s.max_body != 0 && s.body_bytes > s.max_body) {
        const nc::ServiceType service = s.service;
        const int64_t id = s.id;
        FinishStream(s, RequestEnd::TooLarge);
        QueueReset(id, service, nc::ResetCode::Cancelled);
        return;
      }
      ev.kind = RequestEventKind::Body;
      ev.data = frame.body_chunk.data;
      ev.end_body = frame.body_chunk.end_body;
      {
        CallbackScope scope(*this);
        s.callback(s.ctx, ev);
      }
      if (frame.body_chunk.end_body) {
        FinishStream(s, RequestEnd::Complete);
      }
      return;
    }
    case nc::ServiceFrameKind::Reset:
      FinishStream(s, RequestEnd::ResetByPeer, frame.reset.code);
      return;
    default:
      FinishStream(s, RequestEnd::ProtocolError);
      return;
  }
}

// ---- Timeouts -----------------------------------------------------------------------

bool LinkCore::CheckTimeouts(uint64_t now) noexcept {
  if (state_ == LinkState::Handshaking && limits_.handshake_timeout_ms != 0 &&
      now - beganMs_ >= limits_.handshake_timeout_ms) {
    Fail(CloseReason::HandshakeTimeout);
    return false;
  }
  if (txLen_ != 0 && limits_.write_stall_timeout_ms != 0 &&
      now - txProgressMs_ >= limits_.write_stall_timeout_ms) {
    Fail(CloseReason::WriteStall);
    return false;
  }
  if (limits_.rx_idle_timeout_ms != 0 &&
      now - lastRxMs_ >= limits_.rx_idle_timeout_ms) {
    Fail(CloseReason::RxIdleTimeout);
    return false;
  }
  if (controlState_ == ControlState::Opening && controlDeadlineMs_ != 0 &&
      now >= controlDeadlineMs_) {
    Fail(CloseReason::ControlTimeout);
    return false;
  }
  for (auto& s : streams_) {
    if (s.id == 0) {
      continue;
    }
    const bool headLate = !s.head_seen && s.deadline_ms != 0 && now >= s.deadline_ms;
    const bool idle = s.head_seen && s.idle_timeout_ms != 0 &&
        now - s.last_activity_ms >= s.idle_timeout_ms;
    if (headLate || idle) {
      const nc::ServiceType service = s.service;
      const int64_t id = s.id;
      FinishStream(s, RequestEnd::Timeout);
      QueueReset(id, service, nc::ResetCode::Timeout);
    }
  }
  return true;
}

// ---- Streams ----------------------------------------------------------------------

LinkCore::Stream* LinkCore::FindStream(int64_t id) noexcept {
  if (id == 0) {
    return nullptr;
  }
  for (auto& s : streams_) {
    if (s.id == id) {
      return &s;
    }
  }
  return nullptr;
}

void LinkCore::FinishStream(Stream& s, RequestEnd end,
                            nc::ResetCode code) noexcept {
  const Stream gone = s;
  s = Stream{};
  if (gone.id == 0 || gone.callback == nullptr) {
    return;
  }
  RequestEvent ev;
  ev.stream_id = gone.id;
  ev.kind = RequestEventKind::Done;
  ev.end = end;
  ev.reset_code = code;
  CallbackScope scope(*this);
  gone.callback(gone.ctx, ev);
}

void LinkCore::QueueReset(int64_t id, nc::ServiceType service,
                          nc::ResetCode code) noexcept {
  if (state_ != LinkState::Established) {
    return;
  }
  for (auto& r : resets_) {
    if (r.id == 0) {
      r = PendingReset{id, service, code};
      return;
    }
  }
  // Unreachable: OpenRequest refuses new streams while resets are queued, so
  // there is never more than one pending reset per stream slot.
  Fail(CloseReason::InternalError);
}

void LinkCore::SetControlState(ControlState state, int32_t status) noexcept {
  controlState_ = state;
  if (cb_.on_control_state != nullptr) {
    CallbackScope scope(*this);
    cb_.on_control_state(cb_.ctx, state, status);
  }
}

size_t LinkCore::ActiveRequests() const noexcept {
  size_t n = 0;
  for (const auto& s : streams_) {
    n += s.id != 0 ? 1 : 0;
  }
  return n;
}

// ---- API --------------------------------------------------------------------------

LinkResult LinkCore::ApiGuard(bool needEstablished) const noexcept {
  if (callbackDepth_ != 0) {
    return LinkResult::Reentrant;
  }
  if (state_ == LinkState::Closed) {
    return LinkResult::Failed;
  }
  if (needEstablished && state_ != LinkState::Established) {
    return LinkResult::NotReady;
  }
  return LinkResult::Ok;
}

bool LinkCore::CanStartSend() const noexcept {
  return state_ == LinkState::Established && session_.has_value() &&
      !session_->HasOutboundWebSocketPayload();
}

LinkResult LinkCore::StartResult(nc::StatusWithSize r) noexcept {
  if (r.ok()) {
    return LinkResult::Ok;
  }
  if (r.status().IsResourceExhausted() || r.status().IsOutOfRange()) {
    return LinkResult::TooLarge;
  }
  if (r.status().IsFailedPrecondition()) {
    return LinkResult::Busy;
  }
  if (r.status().IsInvalidArgument()) {
    return LinkResult::InvalidArgument;
  }
  // Anything else is the backend failing (the framer's chunk id comes from
  // its RNG): fail closed rather than retry on a suspect generator.
  stats_.last_noise_status = static_cast<uint8_t>(r.status().code());
  Fail(CloseReason::CryptoFailure);
  return LinkResult::Failed;
}

size_t LinkCore::MaxBodyChunk() const noexcept {
  const size_t svc = buf_.svc_scratch.size();
  const size_t env = buf_.env_scratch.size();
  size_t x = svc < env ? svc : env;
  for (int i = 0; i < 8 && x > 0; ++i) {
    nc::ServiceFrameView frame;
    frame.stream_id = INT64_MAX;  // the widest varint any stream id can take
    frame.kind = nc::ServiceFrameKind::BodyChunk;
    frame.body_chunk.data = nc::ConstByteSpan(buf_.svc_scratch.data(), x);
    frame.body_chunk.end_body = true;
    const size_t f = nc::EncodedServiceFrameSize(frame);
    const size_t e = nc::ServiceRequestEnvelopeSize(nc::ServiceType::Gadget, f);
    const size_t over1 = f > svc ? f - svc : 0;
    const size_t over2 = e > env ? e - env : 0;
    const size_t over = over1 > over2 ? over1 : over2;
    if (over == 0) {
      return x;
    }
    x = x > over ? x - over : 0;
  }
  return 0;
}

OpenRequestResult LinkCore::OpenRequest(const RequestOptions& o) noexcept {
  LinkResult g = ApiGuard(true);
  if (g != LinkResult::Ok) {
    return {g, 0};
  }
  if (o.callback == nullptr || o.verb.empty() || o.path.empty() ||
      !SupportedService(o.service)) {
    return {LinkResult::InvalidArgument, 0};
  }
  Stream* slot = nullptr;
  for (auto& s : streams_) {
    if (s.id == 0) {
      slot = &s;
      break;
    }
  }
  if (slot == nullptr) {
    return {LinkResult::NoStream, 0};
  }
  for (const auto& r : resets_) {
    if (r.id != 0) {
      return {LinkResult::Busy, 0};  // the reset goes out first
    }
  }
  if (!CanStartSend()) {
    return {LinkResult::Busy, 0};
  }
  const int64_t id = nextStreamId_;
  nc::ApplicationRequestView req;
  req.verb = o.verb;
  req.path = o.path;
  req.headers = o.headers;
  req.body = o.body;
  req.end_body = o.end_body;
  LinkResult r = StartResult(session_->StartOutboundApplicationRequest(
      o.service, id, req, buf_.svc_scratch, buf_.env_scratch));
  if (r != LinkResult::Ok) {
    return {r, 0};
  }
  ++nextStreamId_;
  const uint64_t now = clock_.NowMs();
  *slot = Stream{};
  slot->id = id;
  slot->service = o.service;
  slot->callback = o.callback;
  slot->ctx = o.ctx;
  slot->deadline_ms = o.timeout_ms != 0 ? now + o.timeout_ms : 0;
  slot->last_activity_ms = now;
  slot->idle_timeout_ms = o.idle_timeout_ms;
  slot->max_body = o.max_response_body;
  slot->request_body_ended = o.end_body;
  ++stats_.requests_opened;
  return {LinkResult::Ok, id};
}

LinkResult LinkCore::SendBody(int64_t streamId, nc::ConstByteSpan data,
                              bool endBody) noexcept {
  LinkResult g = ApiGuard(true);
  if (g != LinkResult::Ok) {
    return g;
  }
  Stream* s = streamId >= kFirstRequestStreamId ? FindStream(streamId) : nullptr;
  if (s == nullptr) {
    return LinkResult::NoStream;
  }
  if (s->request_body_ended) {
    return LinkResult::NotReady;
  }
  if ((data.empty() && !endBody) || (data.data() == nullptr && !data.empty())) {
    return LinkResult::InvalidArgument;
  }
  if (!CanStartSend()) {
    return LinkResult::Busy;
  }
  nc::BodyChunkView chunk{data, endBody};
  LinkResult r = StartResult(session_->StartOutboundBodyChunk(
      s->service, streamId, chunk, buf_.svc_scratch, buf_.env_scratch));
  if (r == LinkResult::Ok && endBody) {
    s->request_body_ended = true;
  }
  return r;
}

LinkResult LinkCore::Cancel(int64_t streamId) noexcept {
  LinkResult g = ApiGuard(false);
  if (g != LinkResult::Ok) {
    return g;
  }
  Stream* s = streamId >= kFirstRequestStreamId ? FindStream(streamId) : nullptr;
  if (s == nullptr) {
    return LinkResult::NoStream;
  }
  const nc::ServiceType service = s->service;
  *s = Stream{};  // no callback: the caller asked
  QueueReset(streamId, service, nc::ResetCode::Cancelled);
  return state_ == LinkState::Closed ? LinkResult::Failed : LinkResult::Ok;
}

LinkResult LinkCore::OpenControl(nc::StringView path,
                                 nc::Span<const nc::HeaderView> headers,
                                 nc::ServiceType service) noexcept {
  LinkResult g = ApiGuard(true);
  if (g != LinkResult::Ok) {
    return g;
  }
  if (path.empty() || !SupportedService(service)) {
    return LinkResult::InvalidArgument;
  }
  if (controlState_ != ControlState::None) {
    return LinkResult::NotReady;
  }
  if (!CanStartSend()) {
    return LinkResult::Busy;
  }
  nc::ApplicationRequestView req;
  req.verb = nc::StringView("POST");
  req.path = path;
  req.headers = headers;
  req.end_body = false;
  LinkResult r = StartResult(session_->StartOutboundApplicationRequest(
      service, kControlStreamId, req, buf_.svc_scratch, buf_.env_scratch));
  if (r != LinkResult::Ok) {
    return r;
  }
  controlService_ = service;
  controlStatus_ = 0;
  controlDeadlineMs_ = limits_.control_open_timeout_ms != 0
      ? clock_.NowMs() + limits_.control_open_timeout_ms
      : 0;
  SetControlState(ControlState::Opening, 0);
  return LinkResult::Ok;
}

LinkResult LinkCore::SendControlMessage(nc::ConstByteSpan json) noexcept {
  LinkResult g = ApiGuard(true);
  if (g != LinkResult::Ok) {
    return g;
  }
  if (controlState_ != ControlState::Opening &&
      controlState_ != ControlState::Open) {
    return LinkResult::NotReady;
  }
  if (json.empty() || json.data() == nullptr) {
    return LinkResult::InvalidArgument;
  }
  if (controlTxLen_ != 0) {
    return LinkResult::Busy;
  }
  if (json.size() > buf_.control_tx.size() - 4 || json.size() > UINT32_MAX) {
    return LinkResult::TooLarge;
  }
  const uint32_t len = static_cast<uint32_t>(json.size());
  uint8_t* p = buf_.control_tx.data();
  p[0] = static_cast<uint8_t>(len);
  p[1] = static_cast<uint8_t>(len >> 8);
  p[2] = static_cast<uint8_t>(len >> 16);
  p[3] = static_cast<uint8_t>(len >> 24);
  std::memcpy(p + 4, json.data(), json.size());
  controlTxLen_ = json.size() + 4;
  controlTxSent_ = 0;
  return LinkResult::Ok;
}

// ---- Teardown ---------------------------------------------------------------------

void LinkCore::Close() noexcept {
  if (callbackDepth_ != 0) {
    return;
  }
  if (state_ == LinkState::Handshaking || state_ == LinkState::Established) {
    Fail(CloseReason::LocalClose);
  }
}

void LinkCore::Fail(CloseReason reason) noexcept {
  if (state_ == LinkState::Closed || state_ == LinkState::Idle) {
    return;
  }
  closeReason_ = reason;
  Teardown();
}

void LinkCore::Teardown() noexcept {
  const bool controlLive = controlState_ == ControlState::Opening ||
      controlState_ == ControlState::Open;
  state_ = LinkState::Closed;

  for (auto& s : streams_) {
    if (s.id != 0) {
      FinishStream(s, RequestEnd::SessionClosed);
    }
  }
  if (controlLive) {
    SetControlState(ControlState::Ended, controlStatus_);
  }

  session_.reset();  // ClientSession/Transport zeroize their keys
  rx_.reset();

  Zero(buf_.ws_tx);
  Zero(buf_.ws_rx);
  Zero(buf_.transport_scratch);
  Zero(buf_.reassembly);
  Zero(buf_.svc_scratch);
  Zero(buf_.env_scratch);
  Zero(buf_.control_tx);
  Zero(buf_.control_rx);
  Zero(nc::ByteSpan(rxStash_, sizeof(rxStash_)));
  Zero(nc::ByteSpan(pongPayload_, sizeof(pongPayload_)));
  for (auto& h : headers_) {
    h = nc::HeaderView{};
  }
  for (auto& r : resets_) {
    r = PendingReset{};
  }
  txOffset_ = txLen_ = 0;
  rxStashOff_ = rxStashLen_ = 0;
  pongPending_ = false;
  pongLen_ = 0;
  msg3Pending_ = false;
  controlTxLen_ = controlTxSent_ = 0;
  ctrlHeadLen_ = 0;
  ctrlMsgLen_ = ctrlMsgHave_ = ctrlSkip_ = 0;
  ctrlInMessage_ = false;
  controlDeadlineMs_ = 0;

  if (cb_.on_closed != nullptr) {
    CallbackScope scope(*this);
    cb_.on_closed(cb_.ctx, closeReason_);
  }
}

}  // namespace giga::link
