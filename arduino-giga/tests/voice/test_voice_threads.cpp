/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// The voice API's threading: one capture thread (press / audio / release),
// another thread cancelling at random, and the worker (Client::Step with a
// scripted server). Run under ThreadSanitizer and AddressSanitizer. Every
// note that reaches the server must hold only its own press's audio.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "voice/giga_voice.h"

namespace gv = giga::voice;

namespace {

struct Req {
  uint64_t id;
  std::string path, body;
  bool ended{false}, cancelled{false}, answered{false};
};

// Worker-thread only, like LinkCore.
class Server final : public gv::Transport {
 public:
  gv::Io Open(const char*, const char* path, const gv::Header*, size_t, const uint8_t* body, size_t len, bool end,
              size_t, uint64_t& id) noexcept override {
    Req r;
    r.id = id = next++;
    r.path = path;
    r.body.assign(reinterpret_cast<const char*>(body), len);
    r.ended = end;
    reqs.push_back(r);
    return gv::Io::Ok;
  }
  gv::Io Send(uint64_t id, const uint8_t* data, size_t len, bool end) noexcept override {
    for (auto& r : reqs) {
      if (r.id == id && !r.ended && !r.cancelled) {
        r.body.append(reinterpret_cast<const char*>(data), len);
        r.ended = end;
        return gv::Io::Ok;
      }
    }
    return gv::Io::Failed;
  }
  void Cancel(uint64_t id) noexcept override {
    for (auto& r : reqs) if (r.id == id) r.cancelled = true;
  }
  uint64_t Random() noexcept override { return 42; }
  // "Poll": answer every finished note, and reply on the newest subscription.
  void Deliver(gv::Client& c) {
    for (auto& r : reqs) {
      if (r.answered || r.cancelled || !r.ended) continue;
      if (r.path == "/chat/stream") {
        r.answered = true;
        std::string ack = "{\"message_id\":\"m" + std::to_string(r.id) + "\"}";
        lastNote = r.id;
        notes.push_back(r.body);
        c.OnHead(r.id, 200);
        c.OnBody(r.id, reinterpret_cast<const uint8_t*>(ack.data()), ack.size());
        c.OnEnd(r.id, true, false);
      }
    }
    for (auto& r : reqs) {
      if (r.answered || r.cancelled || r.path != "/chat/subscribe" || !lastNote) continue;
      r.answered = true;
      std::string row = "{\"type\":\"event\",\"seq\":1,\"event\":\"message.assistant\",\"payload\":{\"message_id\":\"a" +
                        std::to_string(r.id) + "\",\"reply_to_message_id\":\"m" + std::to_string(lastNote) +
                        "\",\"text\":\"ok\"}}\n";
      c.OnHead(r.id, 200);
      c.OnBody(r.id, reinterpret_cast<const uint8_t*>(row.data()), row.size());
    }
  }
  std::vector<Req> reqs;
  std::vector<std::string> notes;
  uint64_t next{1}, lastNote{0};
};

std::vector<uint8_t> Unb64(const std::string& s) {
  std::vector<uint8_t> out;
  uint32_t acc = 0;
  int bits = 0;
  for (char ch : s) {
    int v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26 : ch >= '0' && ch <= '9' ? ch - '0' + 52
          : ch == '+' ? 62 : ch == '/' ? 63 : -1;
    if (ch == '=' || v < 0) break;
    acc = acc << 6 | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>(acc >> bits));
    }
  }
  return out;
}

}  // namespace

int main() {
  std::vector<uint8_t> ringMem(gv::kRingBytes), mem(gv::Client::kMemory);
  gv::PcmRing ring;
  ring.Init(ringMem.data(), ringMem.size());
  gv::Controls ctl;
  gv::Front front;
  gv::Client client;
  Server server;
  gv::Memory m;
  m.stage = mem.data();
  m.chunk = reinterpret_cast<char*>(m.stage + gv::kWavHeader + gv::kStageBytes);
  m.ack = m.chunk + gv::kChunkBytes + 8;
  m.row = m.ack + gv::kAckMax + 1;
  client.Init(server, ring, ctl, m);
  front.Init(ring, ctl);
  front.Publish(0, false, true, 0);

  std::atomic<bool> stop{false};
  std::atomic<uint32_t> pressesOk{0}, pressesRefused{0}, cancels{0};
  // The capture thread: holds of 0.4..1 s of audio whose samples are the press number.
  std::thread capture([&] {
    uint32_t presses = 0;
    while (!stop.load() && presses < 40) {
      if (!front.Press()) {
        pressesRefused.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        continue;
      }
      const uint32_t tag = ctl.press.load();  // this thread's press, just made
      ++presses;
      pressesOk.fetch_add(1);
      const int chunks = 20 + static_cast<int>(presses % 30);
      for (int k = 0; k < chunks; ++k) {
        int16_t f[320];
        for (int16_t& x : f) x = static_cast<int16_t>(tag);
        (void)front.Audio(f, 320);  // refused after a cancel: fine
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      }
      front.Release();
    }
  });
  std::thread canceller([&] {
    for (int i = 0; i < 25 && !stop.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(3 + i % 7));
      front.Cancel();
      cancels.fetch_add(1);
    }
  });
  // The worker: 50 ms of turn time per iteration, so replies settle quickly.
  uint64_t now = 1000;
  auto start = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() - start < std::chrono::seconds(8)) {
    server.Deliver(client);
    if (front.TakeClear()) client.ClearText();
    client.Step(now += 50, 1, true, "homelink-thr");
    front.Publish(client.last_press(), client.Active(), true, client.talking_press());
    if (pressesOk.load() >= 40 && !client.Active()) break;
    std::this_thread::sleep_for(std::chrono::microseconds(50));
  }
  stop.store(true);
  capture.join();
  canceller.join();

  int failures = 0;
  const std::string tail = "\"}]}";
  for (const std::string& body : server.notes) {
    size_t at = body.find("\"data_base64\":\"");
    if (at == std::string::npos) { ++failures; continue; }
    at += 15;
    std::vector<uint8_t> wav = Unb64(body.substr(at, body.size() - at - tail.size()));
    if (wav.size() < 44 || (wav.size() - 44) % 2) { ++failures; continue; }
    int16_t first;
    std::memcpy(&first, wav.data() + 44, 2);
    for (size_t i = 44; i + 1 < wav.size(); i += 2) {
      int16_t x;
      std::memcpy(&x, wav.data() + i, 2);
      if (x != first) { ++failures; break; }  // audio of two presses mixed
    }
  }
  std::printf("presses %u (refused while busy %u), cancels %u, notes sent %zu, turns done %u, failed %u\n",
              pressesOk.load(), pressesRefused.load(), cancels.load(), server.notes.size(), client.view().completed,
              client.view().failures);
  if (server.notes.empty() || client.view().completed == 0) ++failures;
  std::printf("%s threads: %d mixed or malformed notes\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
