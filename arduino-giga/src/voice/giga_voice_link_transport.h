/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// giga::voice::Transport on the live LinkCore session: requests on
// ServiceType::Daemon (as the SDK's noise_ctrl_req_* that muse_chat_link.c
// rides), events handed to the voice Client from inside LinkCore::Poll().
#pragma once

#include <cstddef>
#include <cstdint>

#include "../core/giga_link.h"
#include "giga_voice.h"

namespace giga::voice {

class LinkTransport final : public Transport {
 public:
  // `random` fills x-request-id (the device's RNG).
  LinkTransport(giga::link::LinkCore& link, uint64_t (*random)()) noexcept : link_(link), random_(random) {}
  void SetClient(Client* client) noexcept { client_ = client; }

  Io Open(const char* verb, const char* path, const Header* headers, size_t count, const uint8_t* body, size_t len,
          bool endBody, size_t maxBody, uint64_t& id) noexcept override;
  Io Send(uint64_t id, const uint8_t* data, size_t len, bool endBody) noexcept override;
  void Cancel(uint64_t id) noexcept override;
  uint64_t Random() noexcept override { return random_ ? random_() : 0; }

 private:
  static constexpr size_t kMaxHeaders = 4;
  static void OnEvent(void* ctx, const giga::link::RequestEvent& event);
  giga::link::LinkCore& link_;
  uint64_t (*random_)();
  Client* client_{nullptr};
};

}  // namespace giga::voice
