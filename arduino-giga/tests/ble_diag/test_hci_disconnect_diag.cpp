// Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
// Host test of the ArduinoBLE disconnect-diagnostics parser
// (patches/arduinoble-2.1.1-disconnect-diagnostics.patch: src/utility/HCIDisconnectDiag.h,
// taken from the patch itself by run_tests.sh). Synthetic HCI events only.
#include <cstdio>
#include <cstring>

#include "HCIDisconnectDiag.h"

static int failures = 0, checks = 0;
#define CHECK(c)                                                       \
  do {                                                                 \
    ++checks;                                                          \
    if (!(c)) {                                                        \
      ++failures;                                                      \
      std::printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);       \
    }                                                                  \
  } while (0)

// The HCI reader's event buffer: [code, plen, params...], as handleEventPkt gets it.
static void event(uint8_t* buf, uint8_t code, uint8_t plen, uint8_t status, uint16_t handle, uint8_t reason) {
  std::memset(buf, 0xA5, 260);
  buf[0] = code;
  buf[1] = plen;
  buf[2] = status;
  buf[3] = (uint8_t)handle;
  buf[4] = (uint8_t)(handle >> 8);
  buf[5] = reason;
}

int main() {
  uint8_t buf[260];
  HCIDisconnectRecord r = {0x11, 0x22, 0x333};

  // The reasons the GIGA needs to tell apart.
  const struct { uint8_t reason; const char* what; } reasons[] = {
      {0x08, "supervision timeout"}, {0x13, "remote user ended"}, {0x16, "local host ended"},
      {0x3E, "failed to establish"}, {0x22, "LL response timeout"}, {0x00, "zero"}, {0xFF, "max"}};
  for (const auto& c : reasons) {
    event(buf, 0x05, 4, 0x00, 0x0040, c.reason);
    CHECK(hciParseDisconnComplete(buf, r));
    CHECK(r.status == 0x00 && r.handle == 0x0040 && r.reason == c.reason);
    std::printf("reason 0x%02X (%s) parsed\n", c.reason, c.what);
  }

  // Little-endian handle; the 4 reserved bits are not part of it.
  event(buf, 0x05, 4, 0x00, 0xF123, 0x13);
  CHECK(hciParseDisconnComplete(buf, r) && r.handle == 0x0123);
  event(buf, 0x05, 4, 0x00, 0x0EFF, 0x13);
  CHECK(hciParseDisconnComplete(buf, r) && r.handle == 0x0EFF);

  // A failed disconnection (status nonzero) is still the event: recorded as it came.
  event(buf, 0x05, 4, 0x0C, 0x0001, 0x00);
  CHECK(hciParseDisconnComplete(buf, r) && r.status == 0x0C && r.reason == 0x00);

  // Extra parameters (a future spec) are ignored.
  event(buf, 0x05, 9, 0x00, 0x0002, 0x16);
  CHECK(hciParseDisconnComplete(buf, r) && r.reason == 0x16 && r.handle == 0x0002);

  // Too short, another event, no buffer: refused, the last record left as it was.
  HCIDisconnectRecord before = {0x00, 0x16, 0x0002};
  for (uint8_t plen = 0; plen < 4; ++plen) {
    event(buf, 0x05, plen, 0x00, 0x0999, 0x08);
    CHECK(!hciParseDisconnComplete(buf, r));
    CHECK(r.status == before.status && r.reason == before.reason && r.handle == before.handle);
  }
  const uint8_t others[] = {0x08 /*encryption change*/, 0x0E /*cmd complete*/, 0x0F, 0x13, 0x3E /*LE meta*/};
  for (uint8_t code : others) {
    event(buf, code, 4, 0x00, 0x0999, 0x08);
    CHECK(!hciParseDisconnComplete(buf, r));
  }
  CHECK(!hciParseDisconnComplete(nullptr, r));
  CHECK(r.reason == 0x16 && r.handle == 0x0002);
  std::printf("short / foreign / null events refused, record kept\n");

  std::printf("%d checks, %d failed\n", checks, failures);
  return failures ? 1 : 0;
}
