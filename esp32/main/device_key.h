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
#include <stdint.h>

// Device key v1: a 32-byte key and 16-byte key id minted by the device auth
// service on the
// owner's VM, delivered in encrypted provision_v2, and bound to exactly one VM.
// Pure (no ESP-IDF), so the host tests run the real parser and codec.
//
// Never log the key. The key id may be logged only as device_key_id_hint().

#define DEVICE_KEY_AUTH_VERSION 1
#define DEVICE_KEY_BYTES        32
#define DEVICE_KEY_ID_BYTES     16
#define DEVICE_KEY_VM_ID_MAX    64
#define DEVICE_KEY_ID_HINT_LEN  8

// Standard padded base64 length of n bytes, without the NUL.
#define DEVICE_KEY_B64_LEN(n) ((((n) + 2) / 3) * 4)

typedef struct cJSON cJSON;

// The VM kind as the app names it: 1..DEVICE_VM_KIND_NAME_MAX of [a-z0-9_-].
// "svm" is the standard kind. Any other kind is one whose VM must attest in
// the handshake (noise_device_key_attestation.h), so a build without an
// attestation verifier refuses it. The name is stored as received.
#define DEVICE_VM_KIND_NAME_MAX 15

typedef enum {
    DEVICE_VM_KIND_NONE = 0,
    DEVICE_VM_KIND_STANDARD,
    DEVICE_VM_KIND_ATTESTED,
} device_vm_kind_t;

typedef struct {
    uint8_t key[DEVICE_KEY_BYTES];
    uint8_t key_id[DEVICE_KEY_ID_BYTES];
    char vm_id[DEVICE_KEY_VM_ID_MAX + 1];
    device_vm_kind_t vm_kind;
    char vm_kind_name[DEVICE_VM_KIND_NAME_MAX + 1];
} device_key_binding_t;

typedef enum {
    DEVICE_KEY_FIELDS_ABSENT,
    DEVICE_KEY_FIELDS_VALID,
    DEVICE_KEY_FIELDS_INVALID,
} device_key_fields_t;

// Reads device_key, device_key_id, vm_id and vm_kind from a provision_v2
// object. They are all-or-none: none present is ABSENT, all present and valid
// is VALID, anything else (a subset, a non-string, a wrong decoded length,
// non-canonical base64, a malformed vm_kind) is INVALID. *out is filled only
// on VALID and wiped otherwise.
device_key_fields_t device_key_parse_provision(const cJSON *root,
                                               device_key_binding_t *out);

// Strict standard base64 (RFC 4648 section 4, '=' padded, canonical). Decode
// accepts exactly DEVICE_KEY_B64_LEN(out_len) characters and nothing else;
// out is wiped on failure.
bool device_key_b64_encode(const uint8_t *in, size_t len, char *out,
                           size_t out_cap);
bool device_key_b64_decode(const char *in, uint8_t *out, size_t out_len);

// 1..DEVICE_KEY_VM_ID_MAX printable ASCII bytes, no spaces.
bool device_key_vm_id_valid(const char *vm_id);

// Classifies a well-formed kind name (see DEVICE_VM_KIND_NAME_MAX); false and
// NONE for anything else.
bool device_vm_kind_parse(const char *name, device_vm_kind_t *out);

// Lowercase hex of the key id's first four bytes; out holds
// DEVICE_KEY_ID_HINT_LEN + 1 bytes.
void device_key_id_hint(const uint8_t key_id[DEVICE_KEY_ID_BYTES], char *out);

void device_key_wipe(void *p, size_t len);
