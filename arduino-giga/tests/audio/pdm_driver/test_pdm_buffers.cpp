/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Host model of the GIGA DFSDM PDM driver's buffer path (Mbed GIGA core 4.6.0),
// stock vs patched, on the REAL utility/PDMDoubleBuffer.cpp. The DMA/DFSDM
// hardware is replaced by a synthetic half-transfer source: every sample
// carries its own index, so lost, repeated, stale or reordered audio shows.
// Synthetic data only; no microphone.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

#include "utility/PDMDoubleBuffer.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ---- The pieces of audio.c / PDM.cpp the buffer path depends on --------------------------------
static volatile uint16_t* g_pcmbuf = nullptr;
static int g_pcmbuf_size = 0;
static uint32_t next_sample = 1;  // sample index the "DMA" produces next (never 0)
// audio_pendsv_callback(): one half transfer converts 256 int32 DMA words to 256 int16.
static void pendsv_convert() {
  for (int i = 0; i < 256; ++i) {
    if (static_cast<uint16_t>(next_sample) == 0) ++next_sample;  // keep 0 meaning "never written"
    g_pcmbuf[i] = static_cast<uint16_t>(next_sample++);
  }
}

struct Driver {
  PDMDoubleBuffer db;
  bool patched;
  uint32_t overruns = 0;
  void (*onReceive)(Driver&) = nullptr;
  explicit Driver(bool p) : patched(p) {}

  // PDMClass::begin + the PDMsetBufferSize() inside py_audio_init.
  void begin() {
    if (patched) {
      size_t size = db.getSize();
      if (size < 1024 || size % 512) db.setSize(1024); else db.reset();
      g_pcmbuf_size = 0;
      overruns = 0;
      g_pcmbuf = static_cast<uint16_t*>(db.data());
      db.swap(0);
    } else {
      g_pcmbuf = static_cast<uint16_t*>(db.data());
      db.swap(0);
      if (db.getSize() < 1024) db.setSize(1024);  // py_audio_init(): realloc + reset under g_pcmbuf
    }
  }
  void end() {
    if (patched) { db.reset(); g_pcmbuf_size = 0; }
    g_pcmbuf = nullptr;
  }
  // PDMClass::IrqHandler, called for every half/full transfer.
  void irq() {
    if (g_pcmbuf == nullptr || g_pcmbuf_size >= static_cast<int>(db.getSize())) return;
    pendsv_convert();
    g_pcmbuf += 256;
    g_pcmbuf_size += 512;
    if (g_pcmbuf_size == static_cast<int>(db.getSize())) {
      if (patched) {
        void* next = db.data();
        if (db.available()) ++overruns;
        db.swap(g_pcmbuf_size);
        g_pcmbuf = static_cast<uint16_t*>(next);
      } else {
        db.swap(g_pcmbuf_size);
        g_pcmbuf = static_cast<uint16_t*>(db.data());
      }
      g_pcmbuf_size = 0;
      if (onReceive) onReceive(*this);
    }
  }
};

// The parent's consumer: inside onReceive (the ISR), read the whole published block.
static std::vector<uint16_t> got;
static bool skipNext = false;
static void consumer(Driver& d) {
  if (skipNext) { skipNext = false; return; }  // a missed callback (consumer late)
  uint16_t block[512];
  int n = static_cast<int>(d.db.read(block, sizeof block));
  got.insert(got.end(), block, block + n / 2);
}

// Checks that `got` is a gap-free, in-order run of sample indexes.
// The core's PDM object is a global (zero-initialized storage), and
// PDMDoubleBuffer's constructor realloc()s its never-set pointers: model that.
static Driver* Make(bool patched) {
  alignas(Driver) static unsigned char storage[4][sizeof(Driver)];
  static int next = 0;
  void* mem = storage[next++ % 4];
  std::memset(mem, 0, sizeof(Driver));
  return new (mem) Driver(patched);
}

static size_t Defects(const std::vector<uint16_t>& v, size_t* zeros) {
  size_t bad = 0;
  *zeros = 0;
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i] == 0) ++*zeros;
    if (i && v[i] != static_cast<uint16_t>(v[i - 1] + 1) && !(v[i - 1] == 0xffff && v[i] == 1)) ++bad;
  }
  return bad;
}

static void run(bool patched, bool presize, const char* name) {
  got.clear();
  next_sample = 1;
  Driver& d = *Make(patched);
  if (presize) d.db.setSize(1024);  // a caller that sizes the buffer before begin()
  d.onReceive = consumer;
  d.begin();
  for (int i = 0; i < 40; ++i) d.irq();  // 20 blocks = 640 ms
  size_t zeros = 0, bad = Defects(got, &zeros);
  std::printf("%-44s blocks %zu, zero samples %zu, discontinuities %zu, first sample %u\n", name, got.size() / 512, zeros,
              bad, got.empty() ? 0u : got[0]);
  if (patched) {
    CHECK(got.size() == 20 * 512 && zeros == 0 && bad == 0 && got[0] == 1);
  }
  d.end();
}

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  // The stock path with the default 512 B buffer: begin() keeps a pointer that
  // py_audio_init()'s realloc may free. Run under ASan to see it; it is
  // skipped by default so the rest of the report prints.
  if (std::getenv("PDM_SHOW_STOCK_UAF")) run(false, false, "stock, default buffer (realloc under DMA)");
  run(false, true, "stock, buffer pre-sized to 1024");
  run(true, false, "patched, default buffer");
  run(true, true, "patched, pre-sized");

  {  // overrun accounting: the consumer misses one callback
    got.clear();
    next_sample = 1;
    Driver& d = *Make(true);
    d.onReceive = consumer;
    d.begin();
    for (int i = 0; i < 10; ++i) {
      if (i == 4) skipNext = true;
      d.irq();
    }
    std::printf("patched, one missed callback: overruns %u, blocks %zu\n", d.overruns, got.size() / 512);
    CHECK(d.overruns == 1);
    d.end();
  }
  {  // restart mid-block: no stale half block, no leftover readable audio, buffers wiped
    got.clear();
    next_sample = 1;
    Driver& d = *Make(true);
    d.onReceive = consumer;
    d.begin();
    for (int i = 0; i < 5; ++i) d.irq();  // ends half-way through a block
    d.end();
    CHECK(d.db.available() == 0);
    uint8_t probe[1024];
    CHECK(d.db.read(probe, sizeof probe) == 0);
    got.clear();
    d.begin();
    next_sample = 5000;
    for (int i = 0; i < 4; ++i) d.irq();
    size_t zeros = 0;
    CHECK(got.size() == 2 * 512 && Defects(got, &zeros) == 0 && got[0] == 5000);
    std::printf("patched, restart mid-block: first block after restart starts at %u (expect 5000)\n",
                got.empty() ? 0u : got[0]);
    d.end();
  }
  std::printf("%d failure(s)\n", failures);
  return failures ? 1 : 0;
}
