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

#pragma once

/*
 * Wall-clock time for attestation checks (certificate validity and the
 * freshness of the evidence the VM presents).
 *
 * The clock comes from SNTP (esp_netif_sntp), which is unauthenticated and by
 * default Meta's own server, so it is trusted only after an SNTP sync in this
 * boot and only when it is not earlier than a floor: a lower bound on the real
 * time that the device keeps itself.
 *
 * The floor starts at the larger of the firmware's build time and the floor
 * saved in NVS, rises to the authenticated time each verified attestation
 * reports, and advances with the monotonic clock in between: real time
 * cannot stand still while the device runs. So an SNTP server that freezes or winds
 * back the clock falls below the floor within the hour (the SNTP poll), and
 * attested sessions stop (time_untrusted) instead of accepting replayed
 * evidence for longer than its own freshness window. SNTP never raises
 * the floor: a spoofed future time cannot lock the device out once real time
 * is back. The floor is saved to NVS whenever it has advanced an hour, so a
 * power cycle loses at most that much, plus however long the device was off.
 * A software reset (an OTA the VM asks for, a panic, a watchdog) loses
 * nothing: the floor is also kept in RTC memory, which such a reset leaves
 * alone. Otherwise a peer that restarts the device more often than the hourly
 * save would hold the floor still.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    NOISE_DEVICE_KEY_TIME_TRUSTED = 0,
    /* No SNTP sync since boot. */
    NOISE_DEVICE_KEY_TIME_NOT_SYNCED,
    /* The synced clock reads earlier than the floor. */
    NOISE_DEVICE_KEY_TIME_BELOW_FLOOR,
} noise_device_key_time_status_t;

/* Discount on monotonic time when it advances the floor, so oscillator error
 * can never carry the floor past real time. The ESP32 systimer runs off the
 * main crystal (tens of ppm; these builds use no light sleep). */
#define NOISE_DEVICE_KEY_TIME_DRIFT_PPM 1000u

/* How far the floor must advance before it is saved again (bounds flash
 * writes to one an hour, and what a reboot can lose). */
#define NOISE_DEVICE_KEY_TIME_PERSIST_STEP_S 3600u

/* The floor and its bookkeeping. The pure functions below are the whole
 * policy; noise_device_key_time.c adds the lock, SNTP and NVS. */
typedef struct {
    /* `anchor_unix_s` was a lower bound on real time at monotonic
     * `anchor_mono_us` (esp_timer, microseconds since boot). */
    uint64_t anchor_unix_s;
    int64_t anchor_mono_us;
    /* The floor last written to NVS (0: none, or the write failed). */
    uint64_t saved_unix_s;
} noise_device_key_time_state_t;

/* The pure decision, exposed for host tests. */
static inline noise_device_key_time_status_t noise_device_key_time_evaluate(bool synced, uint64_t now_unix_s,
                                                    uint64_t floor_unix_s) {
    if (!synced) return NOISE_DEVICE_KEY_TIME_NOT_SYNCED;
    return now_unix_s < floor_unix_s ? NOISE_DEVICE_KEY_TIME_BELOW_FLOOR : NOISE_DEVICE_KEY_TIME_TRUSTED;
}

/* The NVS floor after authenticated evidence `evidence_unix_s`: unchanged
 * unless the evidence is later by at least `min_step_s` (bounds flash writes). */
static inline uint64_t noise_device_key_time_next_floor(uint64_t current_floor_unix_s,
                                            uint64_t evidence_unix_s,
                                            uint64_t min_step_s) {
    return evidence_unix_s >= current_floor_unix_s + min_step_s ? evidence_unix_s
                                                                 : current_floor_unix_s;
}

/* The floor at monotonic `mono_us`. */
static inline uint64_t noise_device_key_time_state_floor(const noise_device_key_time_state_t *state, int64_t mono_us) {
    if (mono_us <= state->anchor_mono_us) return state->anchor_unix_s;
    uint64_t elapsed_s = (uint64_t)(mono_us - state->anchor_mono_us) / 1000000u;
    return state->anchor_unix_s + elapsed_s - elapsed_s * NOISE_DEVICE_KEY_TIME_DRIFT_PPM / 1000000u;
}

/* The floor as kept in RTC memory across a software reset. Power-on leaves
 * that memory random, and another image may keep something else there, so
 * it counts only when the magic and the check word match. */
#define NOISE_DEVICE_KEY_TIME_RETAINED_MAGIC 0x4c6e6b54466c6f72ull /* "LnkTFlor" */

typedef struct {
    uint64_t magic;
    uint64_t floor_unix_s;
    uint64_t check;
} noise_device_key_time_retained_t;

static inline uint64_t noise_device_key_time_retained_check(uint64_t floor_unix_s) {
    return ~floor_unix_s ^ NOISE_DEVICE_KEY_TIME_RETAINED_MAGIC;
}

static inline void noise_device_key_time_retained_store(noise_device_key_time_retained_t *retained,
                                            uint64_t floor_unix_s) {
    retained->magic = NOISE_DEVICE_KEY_TIME_RETAINED_MAGIC;
    retained->floor_unix_s = floor_unix_s;
    retained->check = noise_device_key_time_retained_check(floor_unix_s);
}

/* The retained floor, or 0 when the memory holds none. */
static inline uint64_t noise_device_key_time_retained_load(const noise_device_key_time_retained_t *retained) {
    if (retained->magic != NOISE_DEVICE_KEY_TIME_RETAINED_MAGIC
        || retained->check != noise_device_key_time_retained_check(retained->floor_unix_s)) {
        return 0;
    }
    return retained->floor_unix_s;
}

/* A fresh state at boot: the largest of the build floor, the saved one and
 * the one retained across a software reset, holding from `mono_us`. */
static inline noise_device_key_time_state_t noise_device_key_time_state_boot(uint64_t build_floor_unix_s,
                                                     uint64_t saved_unix_s,
                                                     uint64_t retained_unix_s, int64_t mono_us) {
    noise_device_key_time_state_t state;
    uint64_t anchor = saved_unix_s > build_floor_unix_s ? saved_unix_s : build_floor_unix_s;
    state.anchor_unix_s = retained_unix_s > anchor ? retained_unix_s : anchor;
    state.anchor_mono_us = mono_us;
    state.saved_unix_s = saved_unix_s;
    return state;
}

/* Authenticated evidence that real time was at least `evidence_unix_s` at
 * monotonic `mono_us`: raises the floor when it is later. */
static inline void noise_device_key_time_state_note(noise_device_key_time_state_t *state, uint64_t evidence_unix_s,
                                        int64_t mono_us) {
    if (evidence_unix_s > noise_device_key_time_state_floor(state, mono_us)) {
        state->anchor_unix_s = evidence_unix_s;
        state->anchor_mono_us = mono_us;
    }
}

/* True, with *floor_unix_s to write, when the floor has advanced a persist
 * step past the saved one; records it as saved. */
static inline bool noise_device_key_time_state_persist_due(noise_device_key_time_state_t *state, int64_t mono_us,
                                               uint64_t *floor_unix_s) {
    uint64_t floor = noise_device_key_time_state_floor(state, mono_us);
    uint64_t next = noise_device_key_time_next_floor(state->saved_unix_s, floor, NOISE_DEVICE_KEY_TIME_PERSIST_STEP_S);
    if (next == state->saved_unix_s) return false;
    state->saved_unix_s = next;
    *floor_unix_s = next;
    return true;
}

const char *noise_device_key_time_status_name(noise_device_key_time_status_t status);

/* Firmware only. Loads the NVS (and retained) floor, starts SNTP and the
 * floor's upkeep; call once after NVS and esp_netif are initialised. Safe to
 * call again. */
void noise_device_key_time_init(void);

/* Firmware only. NOISE_DEVICE_KEY_TIME_TRUSTED with *now_unix_s set, or why not. */
noise_device_key_time_status_t noise_device_key_time_trusted_now(uint64_t *now_unix_s);

/* Firmware only. Raises the floor to an authenticated timestamp. */
void noise_device_key_time_note_authenticated(uint64_t evidence_unix_s);

/* Firmware only. The current floor. */
uint64_t noise_device_key_time_floor(void);

#ifdef __cplusplus
}
#endif
