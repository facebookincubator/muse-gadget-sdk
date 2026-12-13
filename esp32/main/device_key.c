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

#include "device_key.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

static const char B64_ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

void device_key_wipe(void *p, size_t len) {
    volatile uint8_t *v = (volatile uint8_t *)p;
    while (len--) *v++ = 0;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

// strlen() that stops looking once the string is longer than max.
static size_t bounded_len(const char *s, size_t max) {
    size_t n = 0;
    while (n <= max && s[n]) n++;
    return n;
}

bool device_key_b64_encode(const uint8_t *in, size_t len, char *out,
                           size_t out_cap) {
    if (!out || (!in && len) || out_cap < DEVICE_KEY_B64_LEN(len) + 1) {
        return false;
    }
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < len) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < len) v |= in[i + 2];
        out[o++] = B64_ALPHABET[(v >> 18) & 0x3f];
        out[o++] = B64_ALPHABET[(v >> 12) & 0x3f];
        out[o++] = i + 1 < len ? B64_ALPHABET[(v >> 6) & 0x3f] : '=';
        out[o++] = i + 2 < len ? B64_ALPHABET[v & 0x3f] : '=';
    }
    out[o] = '\0';
    return true;
}

bool device_key_b64_decode(const char *in, uint8_t *out, size_t out_len) {
    if (!out || out_len == 0) return false;
    size_t enc_len = DEVICE_KEY_B64_LEN(out_len);
    size_t pad = (3 - out_len % 3) % 3;
    size_t o = 0;
    uint32_t v = 0;
    if (!in || bounded_len(in, enc_len) != enc_len) goto fail;
    for (size_t k = 1; k <= pad; k++) {
        if (in[enc_len - k] != '=') goto fail;
    }

    for (size_t i = 0; i < enc_len; i += 4) {
        v = 0;
        for (size_t j = 0; j < 4; j++) {
            size_t pos = i + j;
            int d = pos >= enc_len - pad ? 0 : b64_value(in[pos]);
            if (d < 0) goto fail;
            v = (v << 6) | (uint32_t)d;
        }
        for (size_t b = 0; b < 3 && o < out_len; b++) {
            out[o++] = (uint8_t)(v >> (16 - 8 * b));
        }
    }
    // Canonical form only: the bits the padding drops must be zero, so each
    // key has exactly one accepted encoding.
    if (pad && (v & ((1u << (8 * pad)) - 1u)) != 0) goto fail;
    return true;

fail:
    device_key_wipe(out, out_len);
    return false;
}

bool device_key_vm_id_valid(const char *vm_id) {
    if (!vm_id) return false;
    size_t len = bounded_len(vm_id, DEVICE_KEY_VM_ID_MAX);
    if (len == 0 || len > DEVICE_KEY_VM_ID_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)vm_id[i];
        if (c < 0x21 || c > 0x7e) return false;
    }
    return true;
}

bool device_vm_kind_parse(const char *name, device_vm_kind_t *out) {
    if (out) *out = DEVICE_VM_KIND_NONE;
    size_t len = name ? bounded_len(name, DEVICE_VM_KIND_NAME_MAX) : 0;
    if (len == 0 || len > DEVICE_VM_KIND_NAME_MAX) return false;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return false;
        }
    }
    if (out) {
        *out = strcmp(name, "svm") == 0 ? DEVICE_VM_KIND_STANDARD : DEVICE_VM_KIND_ATTESTED;
    }
    return true;
}

void device_key_id_hint(const uint8_t key_id[DEVICE_KEY_ID_BYTES], char *out) {
    if (!out) return;
    out[0] = '\0';
    if (!key_id) return;
    for (int i = 0; i < DEVICE_KEY_ID_HINT_LEN / 2; i++) {
        snprintf(out + i * 2, 3, "%02x", key_id[i]);
    }
}

static const char *json_string_value(const cJSON *item) {
    return cJSON_IsString(item) ? item->valuestring : NULL;
}

device_key_fields_t device_key_parse_provision(const cJSON *root,
                                               device_key_binding_t *out) {
    const cJSON *key = cJSON_GetObjectItem(root, "device_key");
    const cJSON *key_id = cJSON_GetObjectItem(root, "device_key_id");
    const cJSON *vm_id = cJSON_GetObjectItem(root, "vm_id");
    const cJSON *vm_kind = cJSON_GetObjectItem(root, "vm_kind");
    if (out) device_key_wipe(out, sizeof(*out));
    if (!key && !key_id && !vm_id && !vm_kind) return DEVICE_KEY_FIELDS_ABSENT;
    if (!out) return DEVICE_KEY_FIELDS_INVALID;

    const char *vm_id_str = json_string_value(vm_id);
    const char *vm_kind_str = json_string_value(vm_kind);
    if (!device_key_b64_decode(json_string_value(key), out->key, DEVICE_KEY_BYTES)
        || !device_key_b64_decode(json_string_value(key_id), out->key_id,
                                  DEVICE_KEY_ID_BYTES)
        || !device_key_vm_id_valid(vm_id_str)
        || !device_vm_kind_parse(vm_kind_str, &out->vm_kind)) {
        device_key_wipe(out, sizeof(*out));
        return DEVICE_KEY_FIELDS_INVALID;
    }
    memcpy(out->vm_id, vm_id_str, strlen(vm_id_str) + 1);
    memcpy(out->vm_kind_name, vm_kind_str, strlen(vm_kind_str) + 1);
    return DEVICE_KEY_FIELDS_VALID;
}
