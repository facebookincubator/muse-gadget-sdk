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

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Connectivity history (Wi-Fi, Noise session, tunnel), kept apart from the
// text log ring so a burst of outage logging can't push out what caused it.
// Recorded only on transitions, so one outage costs a few entries.
// device.health and bug.report expose it so the agent can explain past
// outages ("123s ago tunnel_down: keepalive timeout ...").
// About two days of history at 50-60 events a day (each
// VM replacement costs three). bug.report carries all of it; device.health
// only the newest LINK_EVENTS_HEALTH_MAX (10-17 hours) to stay small.
//
// A Link that has been offline for LINK_EVENTS_OFFLINE_SAVE_US also saves
// its newest LINK_EVENTS_PERSIST_MAX events to NVS, then new ones at most once
// per LINK_EVENTS_PERSIST_INTERVAL_US and on a restart, for as long as it
// stays offline. So a Link that is rebooted or power cycled while offline can
// still say what happened once it is back. A Link that stays online, or is
// offline only briefly (a VM replacement), writes nothing. The saved copy is
// erased after LINK_EVENTS_CLEAR_ONLINE_US online without a break (a session
// that ends and comes back between two ticks breaks it); its events stay in
// RAM, and so in device.health, until the next reboot. Every owner change
// erases it (link_events_forget_owner()). A BLE-only gadget
// (CONFIG_MUSE_GADGET_BLE_STANDALONE) keeps it in RAM only.
#define LINK_EVENTS_CAPACITY 128
#define LINK_EVENTS_HEALTH_MAX 40
#define LINK_EVENTS_DETAIL_MAX 112
#define LINK_EVENTS_PERSIST_MAX 16
#define LINK_EVENTS_OFFLINE_SAVE_US (5LL * 60 * 1000000)
#define LINK_EVENTS_PERSIST_INTERVAL_US (60LL * 1000000)
#define LINK_EVENTS_CLEAR_ONLINE_US (24LL * 60 * 60 * 1000000)

// What follows this mark in a detail stays in RAM: device.health and
// bug.report show it (without the mark), NVS never holds it. For text the
// server sent, such as a tunnel reset's reason.
#define LINK_EVENTS_RAM_ONLY "\x1f"

// Stored in NVS by value: add new kinds at the end.
typedef enum {
    LINK_EVENT_WIFI_DOWN,
    LINK_EVENT_WIFI_UP,
    LINK_EVENT_SESSION_UP,
    LINK_EVENT_SESSION_DOWN,
    LINK_EVENT_TUNNEL_UP,
    LINK_EVENT_TUNNEL_DOWN,
    LINK_EVENT_TUNNEL_TX_BLOCKED,
    LINK_EVENT_STALL_PROBE,  // which hop failed when the session went silent
    // A device-key session failed differently from the previous attempt.
    LINK_EVENT_DEVICE_AUTH,
    LINK_EVENT_BOOT,  // this boot's reset reason
    LINK_EVENT_KIND_COUNT,
} link_event_kind_t;

// Allocates the PSRAM ring. Without PSRAM, recording is a no-op.
bool link_events_init(void);

// Once NVS is up: puts the events earlier boots saved ahead of this boot's.
// Reads only; until it runs nothing is saved.
void link_events_restore(void);

// Tells the history whether the control session is up, and saves or erases
// the NVS copy as described above. Writes flash, so it belongs on a task with
// stack to spare (the heartbeat loop), not in link_events_record().
void link_events_persist_tick(bool online);

// An owner change (every unpair and reset, and a setup's): erases the saved
// events and drops those an earlier boot saved from RAM, so neither reaches
// whoever pairs the device next. This boot's events so far stay in RAM but are
// never saved, and saving starts over only after LINK_EVENTS_OFFLINE_SAVE_US
// more offline. False: the erase failed (logged); nothing is saved until a
// later tick's erase goes through.
bool link_events_forget_owner(void);

// For a setting NVS has no room for (config_store_set_make_room()): erases the
// saved history and saves nothing more this boot. True: it erased something.
bool link_events_make_room(void);

// Records an event with the current DMA headroom. Callable from any task (not
// ISRs); never logs.
void link_events_record(link_event_kind_t kind, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

// Adds an array `name` of the newest `max` events to `parent`, oldest first:
// "<N>s ago <kind>: <detail> (dma_free=<B> dma_largest=<B>)". Events saved
// by an earlier boot read "<N>s ago (earlier boot) <kind>: ..." when the wall
// clock was known both then and now, and "earlier boot +<S>s <kind>: ..."
// (S seconds into that boot) otherwise. Known means trusted SNTP time, which
// only device-key builds (CONFIG_HOMEHUB_DEVICE_KEY_AUTH) start.
struct cJSON;
bool link_events_add_json(struct cJSON *parent, const char *name, size_t max);

#ifdef __cplusplus
}
#endif
