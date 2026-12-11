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

// GIGA Link core: one Muse Noise session over a WebSocket byte stream.
//
// Platform-neutral and allocation-free. It reuses the SDK's unmodified
// noise_core (ClientSession: Noise_XX_25519_AESGCM_SHA256 handshake,
// transport, ordered transport framing, ServiceCodec) and adds what
// esp32/main/noise_control.cpp does around it, minus everything ESP-IDF:
//
//   - RFC 6455 client framing on an injected non-blocking byte stream
//     (giga_ws.h), masks from the injected CryptoBackend;
//   - Noise XX messages 1/2/3 with an EMPTY message-3 payload (the bearer
//     token travels in the WebSocket upgrade's Authorization header, which
//     the platform layer sends before Begin(); see noise_upgrade.h);
//   - the control stream (stream 1, POST /api/gadget/control on the Gadget
//     service by default) carrying u32-LE length-prefixed JSON messages in
//     both directions;
//   - up to kMaxRequestStreams concurrent request streams (ids from 16 up)
//     on the Gadget or Daemon service, with response head/headers/body
//     delivery, bounded body size, timeouts, cancel and resets;
//   - keepalive pings, pong replies, receive-idle / write-stall / handshake
//     timeouts, and fail-closed teardown that ends every stream exactly once
//     and zeroes every buffer it was lent.
//
// Threading: one serialized worker. Call every method from the same thread
// (or under the caller's own lock). Callbacks run inside Poll()/Close() on
// that thread; they must not call back into LinkCore (calls made from a
// callback return LinkResult::Reentrant) and must copy what they keep: every
// span they get is valid only during the call.
//
// The core never logs and never inspects payloads beyond the framing it
// owns; tokens and JSON are the caller's.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>

#include <xplat/noise/core/ClientSession.h>
#include <xplat/noise/core/CryptoBackend.h>
#include <xplat/noise/core/ServiceCodec.h>
#include <xplat/noise/core/Span.h>
#include <xplat/noise/core/Status.h>

#include "giga_ws.h"

namespace giga::link {

// ---- Injected platform interfaces -----------------------------------------

enum class IoStatus : uint8_t {
  Ok,          // some or all bytes moved (count in the out-parameter)
  WouldBlock,  // nothing can move now; try again on a later Poll()
  Closed,      // orderly end of stream (TLS close_notify / FIN)
  Error,       // transport failure
};

// The byte stream of a TLS connection positioned just after a verified
// "101 Switching Protocols" response to the /v1/noise upgrade (the platform
// layer does TCP, TLS with certificate verification, and the upgrade).
// Non-blocking: return WouldBlock rather than wait. Partial transfers are
// fine. Neither call may retain the span.
class ByteStream {
 public:
  virtual ~ByteStream() = default;
  virtual IoStatus Write(nc::ConstByteSpan data, size_t& written) = 0;
  virtual IoStatus Read(nc::ByteSpan out, size_t& read) = 0;
};

// Monotonic milliseconds (wrap-free for the life of the device).
class Clock {
 public:
  virtual ~Clock() = default;
  virtual uint64_t NowMs() = 0;
};

// ---- Configuration ----------------------------------------------------------

// The default bound for one inbound WebSocket payload (the ESP32 SDK's on
// boards without large buffers). LinkLimits may raise it up to the ceiling.
inline constexpr size_t kMaxInboundWsPayload = 12u * 1024u;
// The largest WebSocket payload a Noise transport message can be (65535
// bytes: the largest encoded transport frame plus its AEAD tag). A server may
// send any message up to this; a larger one is a protocol violation.
inline constexpr size_t kMaxInboundWsPayloadCeiling =
    nc::OrderedTransportFramer::kMaxEncodedFrameSize + nc::Transport::kTagSize;
static_assert(kMaxInboundWsPayloadCeiling == 65535, "Noise transport message bound");
inline constexpr size_t kMaxRequestStreams = 3;
inline constexpr int64_t kControlStreamId = 1;
inline constexpr int64_t kFirstRequestStreamId = 16;
inline constexpr size_t kMaxResponseHeaders = 16;
// Room in front of every outbound WebSocket payload for its frame header.
inline constexpr size_t kWsTxHeadroom = kWsMaxClientHeaderSize;
// Bytes of noise_core transport-frame fields around one outbound envelope.
inline constexpr size_t kOutboundFrameOverhead =
    nc::OrderedTransportFramer::kProtoOverhead + nc::Transport::kTagSize;

struct LinkLimits {
  // One inbound WebSocket message, kMinInboundWsPayload..
  // kMaxInboundWsPayloadCeiling (default 12 KiB). ws_rx and
  // transport_scratch must hold it; a service message spread over several
  // transport frames is bounded by the reassembly buffer instead.
  size_t max_inbound_ws_payload = kMaxInboundWsPayload;
  uint32_t handshake_timeout_ms = 15000;  // Begin() until msg2 is processed
  uint32_t write_stall_timeout_ms = 15000;  // pending bytes not moving
  uint32_t keepalive_interval_ms = 60000;   // ping when idle; 0: never
  uint32_t rx_idle_timeout_ms = 150000;     // nothing received; 0: never
  uint32_t control_open_timeout_ms = 15000;  // OpenControl() until its head
  size_t control_chunk_max = 8192;  // control BodyChunk data, prefix included
};

// Every buffer is the caller's (SDRAM on the GIGA), must not overlap any
// other, and must stay valid from Begin() until the session is Closed. The
// core zeroes all of them when the session closes.
struct LinkBuffers {
  // Outbound WebSocket frame: kWsTxHeadroom + the largest encrypted payload.
  // Needs >= kWsTxHeadroom + env_scratch.size() + kOutboundFrameOverhead.
  nc::ByteSpan ws_tx;
  // One inbound WebSocket message (fragments reassembled):
  // >= limits.max_inbound_ws_payload.
  nc::ByteSpan ws_rx;
  // Decrypted transport frame: >= max_inbound_ws_payload - 16. Also holds
  // the (discarded) message-2 payload during the handshake.
  nc::ByteSpan transport_scratch;
  // Service messages split across several transport frames are reassembled
  // here; a larger message ends the session (FrameTooLarge).
  nc::ByteSpan reassembly;
  // Outbound service frame encoding (reusable once a Start call returns).
  nc::ByteSpan svc_scratch;
  // Outbound request envelope. noise_core keeps a view into it until the
  // message has been written out; the core owns that lifetime.
  nc::ByteSpan env_scratch;
  // One outbound control message: 4-byte length prefix + JSON.
  nc::ByteSpan control_tx;
  // One inbound control message (JSON without its prefix). Longer messages
  // are skipped whole so the stream stays in step (stats().control_skipped).
  nc::ByteSpan control_rx;
};

// ---- Results, states, events --------------------------------------------------

enum class LinkResult : uint8_t {
  Ok,
  Busy,             // the single outbound slot is in use: Poll(), then retry
  NoStream,         // all request streams in use / unknown stream id
  NotReady,         // wrong session or stream state for this call
  InvalidArgument,
  TooLarge,         // does not fit the lent buffers
  Reentrant,        // called from inside a LinkCore callback
  Failed,           // the session failed (see close_reason())
};

enum class LinkState : uint8_t { Idle, Handshaking, Established, Closed };

enum class CloseReason : uint8_t {
  None,
  LocalClose,        // Close() called
  PeerClosed,        // WebSocket Close frame, or orderly end of stream
  IoError,
  HandshakeFailed,   // msg2 did not authenticate/decrypt: treat as auth failure
  HandshakeTimeout,
  ProtocolError,     // malformed WebSocket, Noise transport or service frame
  FrameTooLarge,     // an inbound frame/message exceeded the lent buffers
                     // (stats().too_large_where / too_large_bytes say which)
  RxIdleTimeout,
  WriteStall,
  CryptoFailure,     // the backend failed (RNG, seal)
  ControlRejected,   // non-200 head on the control stream (control_status())
  ControlReset,      // the server reset the control stream
  ControlEnded,      // the server ended the control stream (re-register)
  ControlTimeout,    // no control head within control_open_timeout_ms
  InternalError,     // the core could not encode a frame it owns
};

enum class ControlState : uint8_t { None, Opening, Open, Ended };

enum class RequestEventKind : uint8_t {
  Head,  // status, headers and any inline body
  Body,  // a body chunk
  Done,  // last event for the stream: end says how it ended
};

enum class RequestEnd : uint8_t {
  Complete,       // the server ended the body
  ResetByPeer,    // the server reset the stream (reset_code)
  Timeout,        // no head within timeout_ms, or idle past idle_timeout_ms
  TooLarge,       // body exceeded max_response_body (stream reset)
  ProtocolError,  // out-of-order frames on this stream (stream reset)
  SessionClosed,  // the session ended (close_reason())
};

struct RequestEvent {
  int64_t stream_id{0};
  RequestEventKind kind{RequestEventKind::Done};
  int32_t status{0};                         // Head
  nc::Span<const nc::HeaderView> headers;    // Head
  nc::ConstByteSpan data;                    // Head (inline body) / Body
  bool end_body{false};                      // Head / Body: no more data
  RequestEnd end{RequestEnd::Complete};      // Done
  nc::ResetCode reset_code{nc::ResetCode::Unspecified};  // Done/ResetByPeer
};

using RequestCallback = void (*)(void* ctx, const RequestEvent& event);

struct RequestOptions {
  nc::ServiceType service{nc::ServiceType::Gadget};
  nc::StringView verb;
  nc::StringView path;
  nc::Span<const nc::HeaderView> headers;
  nc::ConstByteSpan body;   // optional inline body in the request frame
  bool end_body{true};      // false: more body follows via SendBody()
  uint32_t timeout_ms{10000};       // until the response head; 0: none
  uint32_t idle_timeout_ms{30000};  // between frames after the head; 0: none
  size_t max_response_body{0};      // 0: unbounded by the core
  RequestCallback callback{nullptr};  // required
  void* ctx{nullptr};
};

struct OpenRequestResult {
  LinkResult result{LinkResult::Failed};
  int64_t stream_id{0};
};

struct LinkCallbacks {
  void* ctx{nullptr};
  void (*on_established)(void* ctx){nullptr};
  void (*on_control_state)(void* ctx, ControlState state, int32_t status){
      nullptr};
  // One complete inbound control message (JSON, prefix removed).
  void (*on_control_message)(void* ctx, nc::ConstByteSpan message){nullptr};
  void (*on_closed)(void* ctx, CloseReason reason){nullptr};
};

enum class TooLargeWhere : uint8_t {
  None = 0,
  WebSocketMessage = 1,  // over limits.max_inbound_ws_payload (ws_rx)
  TransportFrame = 2,    // the decrypted frame did not fit transport_scratch
  Reassembly = 3,        // a split service message did not fit reassembly
  Handshake = 4,         // message 2 did not fit transport_scratch
};

// Counters only: no payloads, no tokens.
struct LinkStats {
  uint32_t ws_messages_rx{0};
  uint32_t ws_frames_tx{0};
  uint32_t pings_rx{0};
  uint32_t pongs_rx{0};
  uint32_t pings_tx{0};
  uint32_t unknown_stream_frames{0};  // frames for no live stream (dropped)
  uint32_t control_messages_rx{0};
  uint32_t control_messages_tx{0};
  uint32_t control_skipped{0};        // inbound control messages too long
  uint32_t requests_opened{0};
  uint32_t resets_tx{0};
  uint8_t last_noise_status{0};       // StatusCode of the failure, if any
  // Sizes seen (bytes): the largest inbound WebSocket message and the largest
  // complete service message (single-frame or reassembled).
  uint32_t max_ws_message_rx{0};
  uint32_t max_service_message_rx{0};
  // On FrameTooLarge: which bound refused it, and the size that was needed
  // (WebSocket: the message length asked for; reassembly: the bytes held
  // before the frame that did not fit, plus that frame's WebSocket length).
  uint8_t too_large_where{0};         // TooLargeWhere
  uint64_t too_large_bytes{0};
  uint8_t last_ws_error{0};           // WsReceiver::Error of the failure
};

// ---- The core -------------------------------------------------------------------

class LinkCore {
 public:
  LinkCore(nc::CryptoBackend& backend, Clock& clock) noexcept;
  ~LinkCore() noexcept;

  LinkCore(const LinkCore&) = delete;
  LinkCore& operator=(const LinkCore&) = delete;

  // Starts a session on `stream` (already upgraded) and queues Noise msg1.
  // InvalidArgument for bad buffers/limits; NotReady if a session is live.
  // The stream, buffers and callbacks must outlive the session.
  [[nodiscard]] LinkResult Begin(ByteStream& stream,
                                 const LinkBuffers& buffers,
                                 const LinkLimits& limits,
                                 const LinkCallbacks& callbacks) noexcept;

  // Moves bytes both ways, processes complete messages, sends queued
  // resets/control chunks/pongs/keepalives, and enforces timeouts. Bounded
  // work per call. Returns the state after the call.
  LinkState Poll() noexcept;

  // Ends the session now (LocalClose): every live stream gets Done
  // (SessionClosed), the control stream Ended, then on_closed. Sends nothing;
  // the caller closes the TLS connection. Idempotent.
  void Close() noexcept;

  [[nodiscard]] LinkState state() const noexcept { return state_; }
  [[nodiscard]] CloseReason close_reason() const noexcept {
    return closeReason_;
  }
  [[nodiscard]] bool IsEstablished() const noexcept {
    return state_ == LinkState::Established;
  }
  // True when a request/body/control send can start now.
  [[nodiscard]] bool CanStartSend() const noexcept;
  [[nodiscard]] ControlState control_state() const noexcept {
    return controlState_;
  }
  [[nodiscard]] int32_t control_status() const noexcept {
    return controlStatus_;
  }
  [[nodiscard]] size_t ActiveRequests() const noexcept;
  [[nodiscard]] const LinkStats& stats() const noexcept { return stats_; }

  // Opens a request stream. The request (headers and inline body included)
  // is encoded into the core's scratch before this returns, so the caller's
  // strings and bytes may be reused immediately.
  [[nodiscard]] OpenRequestResult OpenRequest(
      const RequestOptions& options) noexcept;

  // Queues one body chunk on a request opened with end_body=false. `data`
  // is copied before this returns. Busy: Poll() and retry.
  [[nodiscard]] LinkResult SendBody(int64_t streamId,
                                    nc::ConstByteSpan data,
                                    bool endBody) noexcept;

  // Forgets the stream now (no further callbacks for it) and queues a
  // Reset(Cancelled) to the server. Later frames for it are dropped.
  [[nodiscard]] LinkResult Cancel(int64_t streamId) noexcept;

  // Opens the control stream (stream 1): `path` is normally
  // "/api/gadget/control" on ServiceType::Gadget. Control messages may be
  // queued right away; they follow the open in order.
  [[nodiscard]] LinkResult OpenControl(
      nc::StringView path,
      nc::Span<const nc::HeaderView> headers,
      nc::ServiceType service = nc::ServiceType::Gadget) noexcept;

  // Copies one control message (JSON for link.register, an invoke result,
  // link.heartbeat...) into control_tx with its u32-LE length prefix and
  // sends it as BodyChunks of at most control_chunk_max bytes, never
  // interleaved with another control message. Busy while the previous one
  // is still going out.
  [[nodiscard]] LinkResult SendControlMessage(nc::ConstByteSpan json) noexcept;
  [[nodiscard]] bool ControlSendIdle() const noexcept {
    return controlTxLen_ == 0;
  }

  // A `data` size one SendBody() always takes with the lent scratch, for any
  // stream id and end flag (the widest varints); slightly more can fit.
  [[nodiscard]] size_t MaxBodyChunk() const noexcept;

 private:
  struct Stream {
    int64_t id{0};  // 0: free
    nc::ServiceType service{nc::ServiceType::Gadget};
    RequestCallback callback{nullptr};
    void* ctx{nullptr};
    uint64_t deadline_ms{0};       // head deadline (0: none)
    uint64_t last_activity_ms{0};
    uint32_t idle_timeout_ms{0};
    size_t max_body{0};
    size_t body_bytes{0};
    bool head_seen{false};
    bool request_body_ended{false};
  };

  struct PendingReset {
    int64_t id{0};  // 0: empty
    nc::ServiceType service{nc::ServiceType::Gadget};
    nc::ResetCode code{nc::ResetCode::Cancelled};
  };

  // Guards API calls made from inside callbacks.
  class CallbackScope {
   public:
    explicit CallbackScope(LinkCore& core) noexcept : core_(core) {
      ++core_.callbackDepth_;
    }
    ~CallbackScope() noexcept { --core_.callbackDepth_; }
    CallbackScope(const CallbackScope&) = delete;
    CallbackScope& operator=(const CallbackScope&) = delete;

   private:
    LinkCore& core_;
  };

  [[nodiscard]] bool ValidateBuffers(const LinkBuffers& b,
                                     const LinkLimits& l) const noexcept;
  [[nodiscard]] LinkResult ApiGuard(bool needEstablished) const noexcept;
  [[nodiscard]] LinkResult StartResult(nc::StatusWithSize r) noexcept;

  // IO.
  bool PumpTx(uint64_t now) noexcept;   // false: session closed
  bool FillTx(uint64_t now) noexcept;   // false: session closed
  bool PumpRx(uint64_t now) noexcept;   // false: session closed
  bool QueueWsFrame(WsOpcode opcode, size_t payloadLen) noexcept;
  bool QueueControlFrame(WsOpcode opcode, nc::ConstByteSpan payload) noexcept;
  bool OnWsEvent(WsReceiver::Event ev, uint64_t now) noexcept;
  bool OnBinary(nc::ConstByteSpan message, uint64_t now) noexcept;
  bool OnHandshakeMessage2(nc::ConstByteSpan message, uint64_t now) noexcept;
  bool DispatchFrame(const nc::DecodedServiceFrame& frame,
                     uint64_t now) noexcept;
  bool OnControlFrame(const nc::DecodedServiceFrame& frame) noexcept;
  void OnControlBytes(nc::ConstByteSpan data) noexcept;
  void OnRequestFrame(Stream& s, const nc::DecodedServiceFrame& frame,
                      uint64_t now) noexcept;
  bool CheckTimeouts(uint64_t now) noexcept;

  // Streams.
  Stream* FindStream(int64_t id) noexcept;
  void FinishStream(Stream& s, RequestEnd end,
                    nc::ResetCode code = nc::ResetCode::Unspecified) noexcept;
  void QueueReset(int64_t id, nc::ServiceType service,
                  nc::ResetCode code) noexcept;
  void SetControlState(ControlState state, int32_t status) noexcept;

  void Fail(CloseReason reason) noexcept;
  void Teardown() noexcept;

  nc::CryptoBackend& backend_;
  Clock& clock_;

  ByteStream* io_{nullptr};
  LinkBuffers buf_{};
  LinkLimits limits_{};
  LinkCallbacks cb_{};
  std::optional<nc::ClientSession> session_;
  std::optional<WsReceiver> rx_;

  LinkState state_{LinkState::Idle};
  CloseReason closeReason_{CloseReason::None};
  int callbackDepth_{0};

  // Outbound WebSocket frame in ws_tx.
  size_t txOffset_{0};
  size_t txLen_{0};
  uint64_t txProgressMs_{0};
  uint64_t lastTxMs_{0};
  bool msg3Pending_{false};

  // Inbound.
  uint8_t rxStash_[512]{};
  size_t rxStashOff_{0};
  size_t rxStashLen_{0};
  uint64_t lastRxMs_{0};
  uint64_t lastPingMs_{0};
  uint64_t beganMs_{0};
  uint32_t work_{0};  // bumped whenever Poll() makes progress

  bool pongPending_{false};
  uint8_t pongPayload_[kWsMaxControlPayload]{};
  size_t pongLen_{0};

  Stream streams_[kMaxRequestStreams]{};
  int64_t nextStreamId_{kFirstRequestStreamId};
  PendingReset resets_[kMaxRequestStreams + 1]{};

  // Control stream.
  ControlState controlState_{ControlState::None};
  int32_t controlStatus_{0};
  nc::ServiceType controlService_{nc::ServiceType::Gadget};
  uint64_t controlDeadlineMs_{0};
  size_t controlTxLen_{0};
  size_t controlTxSent_{0};
  uint8_t ctrlHead_[4]{};
  size_t ctrlHeadLen_{0};
  uint32_t ctrlMsgLen_{0};
  uint32_t ctrlMsgHave_{0};
  uint32_t ctrlSkip_{0};
  bool ctrlInMessage_{false};

  nc::HeaderView headers_[kMaxResponseHeaders]{};
  LinkStats stats_{};
};

}  // namespace giga::link
