/* Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0. */
#pragma once
// After a fatal error, Mbed OS (crash capture off in this core) halts in
// mbed_die(), blinking the red LED until someone presses RESET. This target
// overrides that weak mbed_die(): it stores the error (Mbed's last error
// context and, for a CPU fault, the faulting PC/LR/SP; numbers only) in the
// backup SRAM, which a reset keeps, and once the board has run for 30 s it
// restarts itself; earlier (a crash at boot) it blinks as Mbed does, so a
// crash loop can't hide. The next boot reports the record (LASTCRASH line).
void giga_crash_boot();         // at startup: read the record a crash left
void giga_crash_arm_reboot();   // from 30 s after boot: a crash restarts the board
void giga_crash_print();        // "MG_GIGA LASTCRASH ..." (numbers only)
