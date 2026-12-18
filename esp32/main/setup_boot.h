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
 * What app_run() does at boot with the setup state it finds in NVS. Pure, so
 * the host tests can cover every combination.
 */

#include <stdbool.h>

typedef enum {
    SETUP_BOOT_KEEP = 0,
    /* Wi-Fi and tokens without the setup_complete marker: firmware that
     * predates the marker (or the dev Wi-Fi override running on tokens
     * alone). Mark setup complete. */
    SETUP_BOOT_MARK_COMPLETE,
    /* Tokens without the marker on the first boot of a new OTA image: what a
     * setup-time OTA round of older firmware leaves behind. Not a finished
     * setup: clear its tokens (the setup's Wi-Fi stays), so the phone pairs
     * again on this image (with a device key when it has one) instead of the
     * round running keyless. */
    SETUP_BOOT_CLEAR_OTA_ROUND,
    /* A gadget's token-only setup (Wi-Fi skipped) without the marker: cut
     * short. It goes whole, its Wi-Fi skip included
     * (config_unpair()). */
    SETUP_BOOT_CLEAR_UNFINISHED,
    /* Tokens without Wi-Fi or the marker (or, on a gadget, without the
     * marker, which goes last there with the proof key, or with the staged
     * mark of a Wi-Fi setup that hadn't committed): a half-written pair.
     * Clear the pairing. Saved Wi-Fi alone (a network joined before pairing,
     * or a setup's own) is not a partial pair. */
    SETUP_BOOT_CLEAR_PARTIAL,
    /* The marker with no device credentials: an unpair cut short after
     * erasing them (config_unpair() erases the marker last). Or the marker
     * with a Wi-Fi setup's staged mark (not its commit's): that setup ran over
     * a last owner's setup whose unpair hadn't finished, and was cut before
     * its commit (app.c finishes that unpair before staging, so only older
     * firmware leaves this). Finish the unpair, the staged pair with it. */
    SETUP_BOOT_FINISH_UNPAIR,
    /* Muse forgot its network after pairing, and pairing is refused once
     * setup is done: start over. */
    SETUP_BOOT_CLEAR_NO_WIFI,
} setup_boot_action_t;

/* `credentials_absent`: neither device token key is in NVS (as opposed to
 * present but unreadable). `wifi_override`: the dev build supplies Wi-Fi from
 * menuconfig and may run on tokens alone. `wifi_without_pairing`: Muse joins
 * Wi-Fi before (or without) pairing. `ota_pending_verify`: the running image
 * is a freshly installed OTA image that has not been validated yet.
 * `wifi_skipped`: a gadget's token-only setup recorded that it skips Wi-Fi.
 * `gadget_proof`: a gadget whose setup ends with its token proof key.
 * `setup_staged`: a Wi-Fi setup staged its credentials and hadn't begun its
 * commit (config_store.h SETUP_STAGED_KEY); without the marker, also a mark
 * that can't be read. */
static inline setup_boot_action_t setup_boot_action(bool setup_complete, bool provisioned,
                                                    bool have_wifi, bool credentials_absent,
                                                    bool wifi_override,
                                                    bool wifi_without_pairing,
                                                    bool ota_pending_verify,
                                                    bool wifi_skipped,
                                                    bool gadget_proof,
                                                    bool setup_staged) {
    /* A Wi-Fi setup that hadn't committed (its VM check, its owner wipe and
     * the marker still ahead): what it stored goes, never promoted, whatever
     * else is there. With no marker, what was set by hand before it stays.
     * Beside the marker, the last owner's setup it went over is unpaired as
     * an unpair does it, their data with it. */
    if (setup_staged) return setup_complete ? SETUP_BOOT_FINISH_UNPAIR : SETUP_BOOT_CLEAR_PARTIAL;
    /* A setup that runs on this image commits the image before it stores
     * tokens (app.c), so tokens without the marker here came from the
     * previous image. A token-only setup never runs an OTA round. */
    if (!setup_complete && provisioned && ota_pending_verify && !wifi_skipped) {
        return SETUP_BOOT_CLEAR_OTA_ROUND;
    }
    /* An unpair cut short is finished whatever supplies Wi-Fi: the networks
     * the owner saved go with it, the dev override's own never stored. */
    if (setup_complete && !provisioned && credentials_absent) return SETUP_BOOT_FINISH_UNPAIR;
    if (wifi_override) {
        return !setup_complete && provisioned ? SETUP_BOOT_MARK_COMPLETE : SETUP_BOOT_KEEP;
    }
    if (!setup_complete) {
        if (wifi_skipped) return SETUP_BOOT_CLEAR_UNFINISHED;
        if (!provisioned) return SETUP_BOOT_KEEP;
        /* Not on a gadget: there the marker goes last, with the proof key, so
         * a pair without it is a setup cut short, not a legacy pair. */
        return have_wifi && !gadget_proof ? SETUP_BOOT_MARK_COMPLETE : SETUP_BOOT_CLEAR_PARTIAL;
    }
    if (!have_wifi && wifi_without_pairing && !wifi_skipped) return SETUP_BOOT_CLEAR_NO_WIFI;
    return SETUP_BOOT_KEEP;
}
