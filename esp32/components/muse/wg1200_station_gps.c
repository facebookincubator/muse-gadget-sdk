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

/* The WG1200 station's last GPS fix in the Muse's NVS (wg1200_gps.h). */

#include "wg1200_gps.h"

#include "muse_owner_keys.h"
#include "nvs.h"

#define STATION_GPS_NVS_MAGIC 0x57584750U /* 'WXGP' */

typedef struct {
    uint32_t magic;
    uint32_t station_id;
    double lat;
    double lon;
} station_gps_nvs_blob_t;

bool wg1200_gps_save(uint32_t station_id, double lat, double lon)
{
    if (!wg1200_gps_valid(lat, lon)) {
        return false;
    }
    station_gps_nvs_blob_t blob = {
        .magic = STATION_GPS_NVS_MAGIC,
        .station_id = station_id,
        .lat = lat,
        .lon = lon,
    };
    nvs_handle_t h = 0;
    if (nvs_open(WG1200_NS, NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    esp_err_t err = nvs_set_blob(h, WG1200_KEY_GPS, &blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err == ESP_OK;
}

bool wg1200_gps_load(double *lat, double *lon)
{
    station_gps_nvs_blob_t blob = {0};
    size_t size = sizeof(blob);
    nvs_handle_t h = 0;
    if (nvs_open(WG1200_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    bool ok = nvs_get_blob(h, WG1200_KEY_GPS, &blob, &size) == ESP_OK && size == sizeof(blob) &&
              blob.magic == STATION_GPS_NVS_MAGIC && wg1200_gps_valid(blob.lat, blob.lon);
    nvs_close(h);
    if (ok) {
        *lat = blob.lat;
        *lon = blob.lon;
    }
    return ok;
}
