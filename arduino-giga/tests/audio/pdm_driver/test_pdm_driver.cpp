/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
// Harness: the REAL patched GIGA PDM driver (PDM.cpp + audio.c +
// PDMDoubleBuffer.cpp) on a recording STM32H7 HAL stub. Synthetic data only.
// Proves: partial-init teardown never stops/deinits NULL handles, IRQs off and
// cleared before handles, counters do not underflow across cycles, the mic
// clock/pins/peripheral clock are released, buffers wiped, clock divider
// derived from the measured audio clock, contiguous audio via onReceive,
// overrun counting, OOM fail-closed.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "PDM.h"
extern "C" {
#include "stm32h7xx_hal.h"
extern DFSDM_Filter_HandleTypeDef hdfsdm1_filter;
extern DFSDM_Channel_HandleTypeDef hdfsdm1_channel;
extern DMA_HandleTypeDef hdma_dfsdm1_flt;
extern int32_t RecBuff[512];
extern volatile uint32_t g_pdm_aclk_hz, g_pdm_ckout_hz;
extern volatile uint32_t g_pdm_start_stage,g_pdm_start_status,g_pdm_start_dma_cr;
extern volatile uint32_t g_pdm_start_dma_ndtr,g_pdm_start_dma_par,g_pdm_start_filter_state;
extern volatile uint32_t g_pdm_start_clock_hz,g_pdm_start_channel_cfg;
void HAL_DFSDM_FilterRegConvHalfCpltCallback(DFSDM_Filter_HandleTypeDef*);
void HAL_DFSDM_FilterRegConvCpltCallback(DFSDM_Filter_HandleTypeDef*);
}

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("  FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// ---- HAL stub state ------------------------------------------------------------------------------
DMA_Stream_TypeDef stub_dma1_stream0;
DFSDM_Channel_TypeDef stub_dfsdm1_channel0;
DFSDM_Filter_TypeDef stub_dfsdm1_filter0;
GPIO_TypeDef stub_gpioc, stub_gpiod;
struct Stub {
  int rcc_dfsdm = 0;          // DFSDM1 peripheral clock
  int reg_write_clock_off = 0;
  int nvic_enabled[3] = {0, 0, 0}, nvic_pending[3] = {1, 1, 1};
  int gpio_af = 0;            // pins currently in AF mode
  int gpio_init_calls = 0;
  int null_stop = 0, null_deinit = 0, stops = 0, starts = 0;
  int callbacks_while_deinit = 0;
  uint32_t aclk = 60000000;
  bool fail_channel = false, fail_filter = false, fail_dma = false, fail_start = false;
  bool fail_clock = false, fail_reg = false, fail_dma_second = false;
  unsigned dma_init_calls = 0;
  int clean_calls = 0;
  uintptr_t clean_lo = 0, clean_hi = 0;
} st;
static int irq_index(IRQn_Type i) { return i == DMA1_Stream0_IRQn ? 0 : i == DFSDM1_FLT0_IRQn ? 1 : i == DFSDM1_FLT1_IRQn ? 2 : -1; }
extern "C" {
void stub_rcc_dfsdm(int on) { st.rcc_dfsdm = on; }
void stub_rcc_other(void) {}
void SCB_InvalidateDCache_by_Addr(void*, int32_t) {}
void SCB_CleanDCache_by_Addr(void* a, int32_t n) {
  ++st.clean_calls;
  st.clean_lo = reinterpret_cast<uintptr_t>(a);
  st.clean_hi = st.clean_lo + static_cast<uintptr_t>(n);
}
void HAL_GPIO_Init(GPIO_TypeDef*, GPIO_InitTypeDef* g) { ++st.gpio_init_calls; st.gpio_af |= static_cast<int>(g->Pin); }
void HAL_GPIO_DeInit(GPIO_TypeDef*, uint32_t pin) { st.gpio_af &= ~static_cast<int>(pin); }
void HAL_NVIC_SetPriority(IRQn_Type, uint32_t, uint32_t) {}
void HAL_NVIC_EnableIRQ(IRQn_Type i) { if (irq_index(i) >= 0) st.nvic_enabled[irq_index(i)] = 1; }
void HAL_NVIC_DisableIRQ(IRQn_Type i) { if (irq_index(i) >= 0) st.nvic_enabled[irq_index(i)] = 0; }
void HAL_NVIC_ClearPendingIRQ(IRQn_Type i) { if (irq_index(i) >= 0) st.nvic_pending[irq_index(i)] = 0; }
HAL_StatusTypeDef HAL_DMA_Init(DMA_HandleTypeDef* h) { if (!h || !h->Instance) { ++st.null_deinit; return HAL_ERROR; } ++st.dma_init_calls; return st.fail_dma || (st.fail_dma_second && st.dma_init_calls==2) ? HAL_ERROR : HAL_OK; }
HAL_StatusTypeDef HAL_DMA_DeInit(DMA_HandleTypeDef* h) { if (!h || !h->Instance) { ++st.null_deinit; return HAL_ERROR; } h->Instance->CR = 0; return HAL_OK; }
void HAL_DMA_IRQHandler(DMA_HandleTypeDef*) {}
void HAL_DFSDM_IRQHandler(DFSDM_Filter_HandleTypeDef*) {}
HAL_StatusTypeDef HAL_DFSDM_ChannelInit(DFSDM_Channel_HandleTypeDef* h) {
  if (!st.rcc_dfsdm) ++st.reg_write_clock_off;
  HAL_DFSDM_ChannelMspInit(h);
  if (st.fail_channel) return HAL_ERROR;
  h->Instance->CHCFGR1 = DFSDM_CHCFGR1_DFSDMEN | ((h->Init.OutputClock.Divider - 1u) << 16);
  h->State = 1;
  return HAL_OK;
}
HAL_StatusTypeDef HAL_DFSDM_ChannelDeInit(DFSDM_Channel_HandleTypeDef* h) {
  if (!h || !h->Instance) { ++st.null_deinit; return HAL_ERROR; }
  if (!st.rcc_dfsdm) ++st.reg_write_clock_off;
  HAL_DFSDM_ChannelMspDeInit(h);
  h->State = 0;
  return HAL_OK;
}
HAL_StatusTypeDef HAL_DFSDM_FilterInit(DFSDM_Filter_HandleTypeDef* h) {
  if (!st.rcc_dfsdm) ++st.reg_write_clock_off;
  HAL_DFSDM_FilterMspInit(h);
  if (st.fail_filter) return HAL_ERROR;
  h->State = 1;
  return HAL_OK;
}
HAL_StatusTypeDef HAL_DFSDM_FilterDeInit(DFSDM_Filter_HandleTypeDef* h) {
  if (!h || !h->Instance) { ++st.null_deinit; return HAL_ERROR; }
  if (!st.rcc_dfsdm) ++st.reg_write_clock_off;
  for (int e : st.nvic_enabled) st.callbacks_while_deinit += e;
  HAL_DFSDM_FilterMspDeInit(h);
  h->State = 0;
  return HAL_OK;
}
HAL_StatusTypeDef HAL_DFSDM_FilterConfigRegChannel(DFSDM_Filter_HandleTypeDef*, uint32_t, uint32_t) { return st.fail_reg ? HAL_ERROR : HAL_OK; }
HAL_StatusTypeDef HAL_DFSDM_FilterRegularStart_DMA(DFSDM_Filter_HandleTypeDef* h, int32_t*, uint32_t) {
  if (st.fail_start) return HAL_ERROR;
  ++st.starts;
  h->State = 2;
  stub_dma1_stream0.CR |= DMA_SxCR_EN;
  return HAL_OK;
}
HAL_StatusTypeDef HAL_DFSDM_FilterRegularStop_DMA(DFSDM_Filter_HandleTypeDef* h) {
  // Stricter than the real HAL (which checks State first): any call without
  // a set-up filter and its DMA handle counts as the fault under review.
  if (!h || !h->Instance || !h->hdmaReg) { ++st.null_stop; return HAL_ERROR; }
  ++st.stops;
  stub_dma1_stream0.CR &= ~DMA_SxCR_EN;
  h->State = 1;
  return HAL_OK;
}
uint32_t HAL_DFSDM_FilterGetState(DFSDM_Filter_HandleTypeDef* h) { return h->State; }
void HAL_RCCEx_GetPeriphCLKConfig(RCC_PeriphCLKInitTypeDef* c) { std::memset(c, 0, sizeof *c); }
HAL_StatusTypeDef HAL_RCCEx_PeriphCLKConfig(RCC_PeriphCLKInitTypeDef*) { return st.fail_clock ? HAL_ERROR : HAL_OK; }
uint32_t HAL_RCCEx_GetPeriphCLKFreq(uint64_t clk) { return clk == RCC_PERIPHCLK_SAI1 ? st.aclk : 0; }
void HAL_Delay(uint32_t) {}
// mbed critical section
static int crit_depth = 0, crit_max = 0;
void core_util_critical_section_enter(void) { if (++crit_depth > crit_max) crit_max = crit_depth; }
void core_util_critical_section_exit(void) { --crit_depth; }
// realloc hook for PDMDoubleBuffer.cpp
static int realloc_fail_after = -1;
void* test_realloc(void* p, size_t n) {
  if (realloc_fail_after == 0) return nullptr;
  if (realloc_fail_after > 0) --realloc_fail_after;
  return std::realloc(p, n);
}
}

// ---- Synthetic DMA ----------------------------------------------------------------------------------
static uint32_t next_sample = 1;
static void dma_half(bool full, uint8_t junkLowByte = 0) {
  int32_t* half = RecBuff + (full ? 256 : 0);
  for (int i = 0; i < 256; ++i) {
    if ((next_sample & 0x7fff) == 0) next_sample++;
    half[i] = static_cast<int32_t>((next_sample++ & 0x7fff) << 8) | junkLowByte;
  }
  if (full) HAL_DFSDM_FilterRegConvCpltCallback(&hdfsdm1_filter);
  else HAL_DFSDM_FilterRegConvHalfCpltCallback(&hdfsdm1_filter);
}
// The HAL's DMA IRQ handler on an error: ORs the cause into hdma.ErrorCode,
// disables the stream only for TE, then DFSDM_DMAError sets the filter's
// ErrorCode to DMA and calls HAL_DFSDM_FilterErrorCallback.
static void dma_error(uint32_t bits) {
  hdma_dfsdm1_flt.ErrorCode |= bits;
  if (bits & HAL_DMA_ERROR_TE) stub_dma1_stream0.CR &= ~DMA_SxCR_EN;
  hdfsdm1_filter.ErrorCode = DFSDM_FILTER_ERROR_DMA;
  HAL_DFSDM_FilterErrorCallback(&hdfsdm1_filter);
}
static std::vector<int16_t> got;
static bool skip_next = false;
static void on_receive() {  // the parent's design: whole block inside the ISR
  if (skip_next) { skip_next = false; return; }
  int16_t block[512];
  int n = PDM.available();
  int r = PDM.read(block, sizeof block);
  CHECK(n == 1024 && r == 1024);
  got.insert(got.end(), block, block + r / 2);
}
static bool contiguous(const std::vector<int16_t>& v, int16_t first, int shift) {
  if (v.empty() || v[0] != static_cast<int16_t>(first << shift)) return false;
  for (size_t i = 1; i < v.size(); ++i) {
    int a = v[i - 1] >> shift, b = v[i] >> shift;
    if (b != a + 1 && !(a == 0x7fff && b == 1)) return false;
  }
  return true;
}
static void reset_stub() {
  bool keepRcc = false;
  (void)keepRcc;
  int af = st.gpio_af;
  st = Stub{};
  st.gpio_af = af;
  stub_dma1_stream0.CR = 0;
}
static bool torn_down() {
  return !st.nvic_enabled[0] && !st.nvic_enabled[1] && !st.nvic_enabled[2] && !st.nvic_pending[0] && !st.nvic_pending[1] &&
         !st.nvic_pending[2] && st.rcc_dfsdm == 0 && st.gpio_af == 0 && (stub_dfsdm1_channel0.CHCFGR1 & 0x80FF0000u) == 0 &&
         (stub_dma1_stream0.CR & DMA_SxCR_EN) == 0 && hdfsdm1_filter.Instance == nullptr && hdfsdm1_channel.Instance == nullptr &&
         hdma_dfsdm1_flt.Instance == nullptr && hdfsdm1_filter.hdmaReg == nullptr;
}
static bool rec_zero() { for (int32_t v : RecBuff) if (v) return false; return true; }

int main() {
  std::setvbuf(stdout, nullptr, _IONBF, 0);
  PDM.onReceive(on_receive);

  // A. end() before any begin(): nothing set up, nothing touched.
  reset_stub();
  PDM.end();
  CHECK(st.null_stop == 0 && st.null_deinit == 0 && torn_down());
  std::printf("A end() before begin(): null stop %d, null deinit %d\n", st.null_stop, st.null_deinit);

  // B..G: every early failure of begin() tears down without a NULL stop/deinit.
  struct Fail { const char* what; void (*arm)(); uint32_t stage,result; } fails[] = {
      {"audio clock 0", [] { st.aclk = 0; },7,1},
      {"DMA stream owned", [] { stub_dma1_stream0.CR = DMA_SxCR_EN; },5,2},
      {"kernel clock config", [] { st.fail_clock = true; },6,1},
      {"channel init", [] { st.fail_channel = true; },8,1},
      {"filter init", [] { st.fail_filter = true; },10,1},
      {"DMA init in MSP", [] { st.fail_dma = true; },9,1},
      {"regular channel config", [] { st.fail_reg = true; },11,1},
      {"DMA init final", [] { st.fail_dma_second = true; },12,1},
      {"start DMA", [] { st.fail_start = true; },13,1},
  };
  for (auto& f : fails) {
    reset_stub();
    f.arm();
    int ok = PDM.begin(1, 16000);
    bool owned = std::strcmp(f.what, "DMA stream owned") == 0;
    if (owned) stub_dma1_stream0.CR = 0;  // the other owner's stream is not ours to report on
    std::printf("B begin() fails at %-18s -> %d; null stop %d, null deinit %d, regs w/o clock %d, torn down %d\n", f.what, ok,
                st.null_stop, st.null_deinit, st.reg_write_clock_off, torn_down());
    CHECK(ok == 0 && st.null_stop == 0 && st.null_deinit == 0 && st.reg_write_clock_off == 0 && torn_down());
    CHECK(st.callbacks_while_deinit == 0);
    CHECK(g_pdm_start_stage==f.stage && g_pdm_start_status==f.result);
    uint32_t before[]={g_pdm_start_stage,g_pdm_start_status,g_pdm_start_dma_cr,g_pdm_start_dma_ndtr,
                       g_pdm_start_dma_par,g_pdm_start_filter_state,g_pdm_start_clock_hz,g_pdm_start_channel_cfg};
    PDM.end(); // fail cleanup must not erase the failed begin's evidence
    uint32_t after[]={g_pdm_start_stage,g_pdm_start_status,g_pdm_start_dma_cr,g_pdm_start_dma_ndtr,
                      g_pdm_start_dma_par,g_pdm_start_filter_state,g_pdm_start_clock_hz,g_pdm_start_channel_cfg};
    CHECK(!std::memcmp(before,after,sizeof before));
    CHECK(g_pdm_start_clock_hz==st.aclk);
  }

  // H. A good session, then 3 more: contiguous audio, overruns, full teardown each time.
  int gpio_per_session = -1;
  for (int cycle = 0; cycle < 4; ++cycle) {
    reset_stub();
    got.clear();
    next_sample = 1 + cycle * 1000;
    PDM.setGain(0);  // attenuation 8: sample values come through unscaled
    CHECK(PDM.begin(1, 16000) == 1);
    CHECK(g_pdm_aclk_hz == 60000000u && g_pdm_ckout_hz == 2000000u);
    CHECK(g_pdm_start_stage==14 && g_pdm_start_status==0);
    CHECK((g_pdm_start_dma_cr & DMA_SxCR_EN)!=0);
    CHECK(((stub_dfsdm1_channel0.CHCFGR1 >> 16) & 0xFF) == 29);  // divider 30
    if (gpio_per_session < 0) gpio_per_session = st.gpio_init_calls;
    CHECK(st.gpio_init_calls == gpio_per_session);  // setup runs fully every session (no wrapped counter)
    for (int i = 0; i < 40; ++i) dma_half(i & 1, 0xA5);
    CHECK(got.size() == 20 * 512 && contiguous(got, static_cast<int16_t>(1 + cycle * 1000), 0));
    CHECK(PDM.overruns() == 0 && crit_depth == 0);
    PDM.end();
    CHECK(st.null_stop == 0 && st.null_deinit == 0 && st.stops == 1 && torn_down() && rec_zero());
    CHECK(st.clean_calls >= 1 && st.clean_lo == reinterpret_cast<uintptr_t>(RecBuff) &&
          st.clean_hi == reinterpret_cast<uintptr_t>(RecBuff) + sizeof(int32_t) * 512);
    CHECK(PDM.available() == 0 && st.reg_write_clock_off == 0);
    dma_half(false);  // a late callback after end(): ignored (g_pcmbuf NULL)
    CHECK(PDM.available() == 0);
  }
  std::printf("H 4 sessions: contiguous audio, divider 30 from 60 MHz, full teardown + wipe each time\n");

  // I. Gain and the RDATAR low byte: no channel/pending bits in the samples.
  reset_stub();
  got.clear();
  next_sample = 100;
  PDM.setGain(12);  // attenuation 4
  CHECK(PDM.begin(1, 16000) == 1);
  for (int i = 0; i < 4; ++i) dma_half(i & 1, 0xFF);
  CHECK(got.size() == 1024 && contiguous(got, 100, 4));
  PDM.end();
  std::printf("I gain 12: samples << 4 exactly, low byte masked\n");

  // J. Missed callback -> overrun counted.
  reset_stub();
  got.clear();
  next_sample = 1;
  PDM.setGain(0);
  CHECK(PDM.begin(1, 16000) == 1);
  for (int i = 0; i < 10; ++i) {
    if (i == 4) skip_next = true;
    dma_half(i & 1);
  }
  std::printf("J one missed callback: overruns %u\n", PDM.overruns());
  CHECK(PDM.overruns() == 1);
  // K. setBufferSize() while running is ignored (no realloc under the ISR).
  size_t before = PDM.getBufferSize();
  PDM.setBufferSize(4096);
  CHECK(PDM.getBufferSize() == before);
  PDM.end();

  // L. Clock derivation table.
  struct Clk { uint32_t aclk; int ok; uint32_t ckout; } clks[] = {
      {60000000, 1, 2000000}, {64000000, 1, 2000000}, {100000000, 1, 2000000}, {480000000, 1, 2000000},
      {60500000, 1, 2016666}, {61000000, 0, 0}, {3000000, 0, 0}, {1000000, 0, 0}, {600000000, 0, 0},
  };
  for (auto& c : clks) {
    reset_stub();
    st.aclk = c.aclk;
    int ok = PDM.begin(1, 16000);
    std::printf("L aclk %9u Hz -> begin %d, ckout %u Hz\n", c.aclk, ok, ok ? g_pdm_ckout_hz : 0u);
    CHECK(ok == c.ok && (!ok || g_pdm_ckout_hz == c.ckout));
    PDM.end();
    CHECK(st.null_stop == 0 && torn_down());
  }

  // M. Out of memory while sizing the double buffer: begin() fails, nothing starts.
  reset_stub();
  PDM.end();
  PDM.setBufferSize(512);  // forces a resize to 1024 in begin()
  realloc_fail_after = 1;  // the second buffer's realloc fails
  int ok = PDM.begin(1, 16000);
  realloc_fail_after = -1;
  std::printf("M OOM in begin(): %d, DMA starts %d, null stop %d\n", ok, st.starts, st.null_stop);
  CHECK(ok == 0 && st.starts == 0 && st.null_stop == 0 && PDM.available() == 0);
  CHECK(g_pdm_start_stage==3 && g_pdm_start_status==1);
  dma_half(false);  // a stray callback: nothing to write into
  reset_stub();
  CHECK(PDM.begin(1, 16000) == 1);  // memory back: works again
  PDM.end();

  // N. Odd sizes are corrected to a valid one before any pointer is taken.
  reset_stub();
  PDM.setBufferSize(1500);
  CHECK(PDM.begin(1, 16000) == 1 && PDM.getBufferSize() == 1024);
  PDM.end();
  CHECK(crit_depth == 0);

  // O. Error classification: DME/FE keep running (not fatal), TE stops (fatal);
  //    per-session reset; first-error snapshot.
  {
    reset_stub();
    got.clear();
    next_sample = 1;
    PDM.setGain(0);
    CHECK(PDM.begin(1, 16000) == 1);
    stub_dma1_stream0.NDTR = 512;
    stub_dma1_stream0.PAR = 0x4001707Cu;
    stub_dma1_stream0.M0AR = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(RecBuff));
    dma_error(HAL_DMA_ERROR_DME);  // before any data, as on the board
    PDMDiagnostics d{};
    PDM.diagnostics(d);
    CHECK(d.errors == 1 && d.dma_direct_mode == 1 && d.dma_transfer == 0 && !d.fatal && d.first_stream_enabled);
    CHECK(d.first_dfsdm_error == DFSDM_FILTER_ERROR_DMA && d.first_dma_error == HAL_DMA_ERROR_DME && d.first_halves == 0);
    CHECK(d.first_ndtr == 512 && d.first_par == 0x4001707Cu);
    for (int i = 0; i < 8; ++i) dma_half(i & 1);  // audio keeps flowing after a non-fatal error
    CHECK(got.size() == 4 * 512 && contiguous(got, 1, 0));
    dma_error(HAL_DMA_ERROR_FE);
    PDM.diagnostics(d);
    CHECK(d.errors == 2 && d.dma_fifo == 1 && d.dma_direct_mode == 1 && !d.fatal && d.halves == 8);
    dma_error(HAL_DMA_ERROR_TE);
    PDM.diagnostics(d);
    CHECK(d.errors == 3 && d.dma_transfer == 1 && d.fatal && d.first_dma_error == HAL_DMA_ERROR_DME);
    std::printf("O DME then FE: not fatal, audio continues (%zu blocks); TE: fatal. errors %u\n", got.size() / 512, d.errors);
    PDM.end();
    reset_stub();
    CHECK(PDM.begin(1, 16000) == 1);
    PDM.diagnostics(d);
    CHECK(d.errors == 0 && !d.fatal && d.halves == 0 && d.buffer_address == static_cast<uint32_t>(reinterpret_cast<uintptr_t>(RecBuff)));
    std::printf("O next session: diagnostics reset (errors %u, fatal %d)\n", d.errors, d.fatal);
    PDM.end();
  }

  // P. The board's numbers with the parent's design (ISR copies each block
  //    into an 8-slot FIFO; a consumer that never drains): every callback
  //    still sees exactly 1024 bytes, the driver counts no overrun, and the
  //    thread side sees available() == 0 between callbacks.
  {
    reset_stub();
    PDM.setGain(0);
    static int callbacks = 0, sized = 0, slotsUsed = 0, noSlot = 0, threadAvail = 0;
    PDM.onReceive([] {
      ++callbacks;
      int bytes = PDM.available();
      int16_t frame[512];
      int got = PDM.read(frame, sizeof frame);
      if (bytes == 1024 && got == 1024) ++sized;
      if (slotsUsed < 8) ++slotsUsed; else ++noSlot;  // consumer never pops
    });
    CHECK(PDM.begin(1, 16000) == 1);
    for (int i = 0; i < 248; ++i) {  // 124 blocks = 3.97 s at 16 kHz
      dma_half(i & 1);
      threadAvail += PDM.available();  // what a thread-side available() gate would see
    }
    std::printf("P 124 blocks: callbacks %d, sized 1024 %d, FIFO accepted %d, no-slot drops %d, driver overruns %u, thread available() total %d\n",
                callbacks, sized, slotsUsed, noSlot, PDM.overruns(), threadAvail);
    CHECK(callbacks == 124 && sized == 124 && slotsUsed == 8 && noSlot == 116 && PDM.overruns() == 0 && threadAvail == 0);
    PDM.end();
    PDM.onReceive(on_receive);
  }

  std::printf("%d failure(s)\n", failures);
  return failures ? 1 : 0;
}
