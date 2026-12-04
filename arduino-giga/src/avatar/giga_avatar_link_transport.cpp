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

#include "giga_avatar_link_transport.h"

namespace giga::avatar {

namespace gl = giga::link;
namespace nc = musegadgets::noise::core;

OpenResult LinkTransport::Open(const char* path, const HeaderField* headers, size_t count,
                               size_t maxBody) noexcept {
  if (client_ == nullptr || path == nullptr || count > kMaxHeaders ||
      (count != 0 && headers == nullptr)) {
    return {OpenStatus::Failed, 0};
  }
  nc::HeaderView views[kMaxHeaders];
  for (size_t i = 0; i < count; ++i) {
    views[i] = nc::HeaderView{nc::StringView(headers[i].name, headers[i].name_len),
                              nc::StringView(headers[i].value, headers[i].value_len)};
  }
  gl::RequestOptions o;
  o.service = nc::ServiceType::Gadget;
  o.verb = nc::StringView("GET");
  o.path = nc::StringView(path);
  o.headers = nc::Span<const nc::HeaderView>(views, count);
  o.end_body = true;
  o.timeout_ms = timeoutMs_;
  o.idle_timeout_ms = timeoutMs_;
  o.max_response_body = maxBody;
  o.callback = &LinkTransport::OnEvent;
  o.ctx = this;
  const gl::OpenRequestResult r = link_.OpenRequest(o);
  switch (r.result) {
    case gl::LinkResult::Ok:
      return {OpenStatus::Opened, static_cast<uint64_t>(r.stream_id)};
    case gl::LinkResult::Busy:
      return {OpenStatus::Busy, 0};
    default:
      return {OpenStatus::Failed, 0};
  }
}

void LinkTransport::Cancel(uint64_t id) noexcept {
  (void)link_.Cancel(static_cast<int64_t>(id));
}

void LinkTransport::OnEvent(void* ctx, const gl::RequestEvent& ev) {
  auto* self = static_cast<LinkTransport*>(ctx);
  if (self == nullptr || self->client_ == nullptr) return;
  const uint64_t id = static_cast<uint64_t>(ev.stream_id);
  switch (ev.kind) {
    case gl::RequestEventKind::Head: {
      constexpr size_t kMax = gl::kMaxResponseHeaders;
      HeaderField fields[kMax];
      const size_t n = ev.headers.size() < kMax ? ev.headers.size() : kMax;
      for (size_t i = 0; i < n; ++i) {
        fields[i] = HeaderField{ev.headers[i].key.data(), ev.headers[i].key.size(),
                                ev.headers[i].value.data(), ev.headers[i].value.size()};
      }
      self->client_->OnHead(id, ev.status, fields, n, ev.data.data(), ev.data.size());
      return;
    }
    case gl::RequestEventKind::Body:
      self->client_->OnBody(id, ev.data.data(), ev.data.size());
      return;
    case gl::RequestEventKind::Done: {
      EndReason reason = EndReason::Failed;
      switch (ev.end) {
        case gl::RequestEnd::Complete: reason = EndReason::Complete; break;
        case gl::RequestEnd::TooLarge: reason = EndReason::TooLarge; break;
        case gl::RequestEnd::Timeout: reason = EndReason::Timeout; break;
        case gl::RequestEnd::ResetByPeer: reason = EndReason::Reset; break;
        default: reason = EndReason::Failed; break;
      }
      self->client_->OnEnd(id, reason);
      return;
    }
  }
}

}  // namespace giga::avatar
