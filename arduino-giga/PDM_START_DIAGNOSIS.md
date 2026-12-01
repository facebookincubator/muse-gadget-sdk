# PDM start diagnosis (0.4.7)

The 0.4.6 single-community-device pairing is verified on hardware and confirmed
by the owner. A later real microphone hold failed with `pdm_start_failed` before
any uploaded voice note. Snapshot clocks were 60 MHz input / 2 MHz output,
buffer size 1,024 bytes, and no HAL error callback or dropped-PCM count. Those
counters do not identify the failing initialization/start step.

This diagnostic revision preserves the working pairing/profile and all
microphone no-gap/fail-closed guards. It records the last begin-stage, return
code and register snapshot before cleanup, which otherwise erases the evidence.
It does not claim the underlying microphone defect has been fixed.

`MG_GIGA PDMSTART` is a separate, bounded numeric line (no audio, text, tokens,
keys or device identifiers). Stage/result and DMA/filter/clock/channel fields
are saved at begin/init/start; RCC fields are the live clock tree at status time.
Cleanup preserves the snapshot. Failed HAL clock configuration is now refused
rather than ignored. No unsupported error is tolerated to manufacture a note.

| Stage | Step |
|---:|---|
| 0 | No begin attempt |
| 1 | PDM singleton |
| 2 | Mono channel requirement |
| 3 | PCM buffer allocation |
| 4 | Rate / DMA-address validation |
| 5 | DMA stream available (result 2: already enabled) |
| 6 | DFSDM kernel-clock mux configuration |
| 7 | SAI1 input clock / output-divider validation |
| 8 | DFSDM channel initialization |
| 9 | MSP DMA initialization |
| 10 | DFSDM filter initialization |
| 11 | Regular-channel configuration |
| 12 | Final DMA initialization |
| 13 | Regular DMA start |
| 14 | Start accepted |

HAL stages report the HAL status; guard stages use their documented local
reason. Native tests inject each major failure and verify that the failed
snapshot survives end() and successful starts report stage 14. The existing
sample, stop/wipe, lifecycle and unexpected-HAL-error tests remain intact.

The PDM library remains isolated. `setup_pdm.py` applies the original pinned
lifecycle/error patch plus the pinned `arduino-pdm-giga-start-trace.patch`;
no global Arduino core is modified. No speculative PLL or DMA ownership change
is made. The stock core's running microsecond timer holds a deep-sleep lock,
so BLE going quiet is not evidence that deep sleep caused this fault.

After installation the owner performs one normal hold/release. The observer
reads counters and the saved start snapshot, not speech or transcript contents.
If that hold fails, its recorded stage identifies the next targeted fix.
