/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#include "giga_voice_link_transport.h"

#include <cstring>

namespace giga::voice {

namespace gl = giga::link;
namespace nc = musegadgets::noise::core;

Io LinkTransport::Open(const char* verb, const char* path, const Header* headers, size_t count, const uint8_t* body,
                       size_t len, bool endBody, size_t maxBody, uint64_t& id) noexcept {
  id = 0;
  if (client_ == nullptr || verb == nullptr || path == nullptr || count > kMaxHeaders ||
      (count && headers == nullptr) || (len && body == nullptr)) {
    return Io::Failed;
  }
  nc::HeaderView views[kMaxHeaders];
  for (size_t i = 0; i < count; ++i) {
    views[i] = nc::HeaderView{nc::StringView(headers[i].key), nc::StringView(headers[i].value)};
  }
  gl::RequestOptions o;
  o.service = nc::ServiceType::Daemon;
  o.verb = nc::StringView(verb);
  o.path = nc::StringView(path);
  o.headers = nc::Span<const nc::HeaderView>(views, count);
  o.body = nc::ConstByteSpan(body, len);
  o.end_body = endBody;
  // The note's head comes only after the whole note (up to 20 s of talking)
  // and the subscription stays quiet between replies: the voice client keeps
  // its own deadlines (reply timeout, turn cap), so LinkCore's are off.
  o.timeout_ms = 0;
  o.idle_timeout_ms = 0;
  o.max_response_body = maxBody;
  o.callback = &LinkTransport::OnEvent;
  o.ctx = this;
  const gl::OpenRequestResult r = link_.OpenRequest(o);
  switch (r.result) {
    case gl::LinkResult::Ok:
      id = static_cast<uint64_t>(r.stream_id);
      return Io::Ok;
    case gl::LinkResult::Busy:
    case gl::LinkResult::NoStream:  // the 3-stream table is full (avatar, Gadget bridge): wait
      return Io::Busy;
    default:
      return Io::Failed;
  }
}

Io LinkTransport::Send(uint64_t id, const uint8_t* data, size_t len, bool endBody) noexcept {
  switch (link_.SendBody(static_cast<int64_t>(id), nc::ConstByteSpan(data, len), endBody)) {
    case gl::LinkResult::Ok: return Io::Ok;
    case gl::LinkResult::Busy: return Io::Busy;
    default: return Io::Failed;
  }
}

void LinkTransport::Cancel(uint64_t id) noexcept { (void)link_.Cancel(static_cast<int64_t>(id)); }

void LinkTransport::OnEvent(void* ctx, const gl::RequestEvent& ev) {
  auto* self = static_cast<LinkTransport*>(ctx);
  if (self == nullptr || self->client_ == nullptr) return;
  const uint64_t id = static_cast<uint64_t>(ev.stream_id);
  switch (ev.kind) {
    case gl::RequestEventKind::Head:
      self->client_->OnHead(id, ev.status);
      if (!ev.data.empty()) self->client_->OnBody(id, ev.data.data(), ev.data.size());
      return;
    case gl::RequestEventKind::Body:
      self->client_->OnBody(id, ev.data.data(), ev.data.size());
      return;
    case gl::RequestEventKind::Done:
      self->client_->OnEnd(id, ev.end == gl::RequestEnd::Complete, ev.end == gl::RequestEnd::TooLarge);
      return;
  }
}

}  // namespace giga::voice
