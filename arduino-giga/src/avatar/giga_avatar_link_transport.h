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

// giga::avatar::Transport over the GIGA Link core (src/core/giga_link.h):
// every avatar request is a GET on ServiceType::Gadget, with the client's
// body bound as LinkCore's max_response_body and its timeout as the request's
// head and idle timeouts. LinkCore's events go straight to the client's On*()
// (which only record), so nothing re-enters LinkCore from its callback.
//
// Call order in the parent's worker loop:  link.Poll(); avatar.Poll();

#pragma once

#include <cstddef>
#include <cstdint>

#include "../core/giga_link.h"
#include "giga_avatar_client.h"

namespace giga::avatar {

class LinkTransport final : public Transport {
 public:
  LinkTransport(giga::link::LinkCore& link, uint32_t requestTimeoutMs) noexcept
      : link_(link), timeoutMs_(requestTimeoutMs) {}

  // The client that receives this transport's events (set before use).
  void SetClient(Client* client) noexcept { client_ = client; }

  OpenResult Open(const char* path, const HeaderField* headers, size_t count,
                  size_t maxBody) noexcept override;
  void Cancel(uint64_t id) noexcept override;

 private:
  static constexpr size_t kMaxHeaders = 4;
  static void OnEvent(void* ctx, const giga::link::RequestEvent& event);

  giga::link::LinkCore& link_;
  uint32_t timeoutMs_;
  Client* client_{nullptr};
};

}  // namespace giga::avatar
