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

// Runs the provision_v2 device key parser and its base64 codec.
//
// With no arguments it runs the unit tests below. With --b64 it reads
// "<byte length> <base64>" lines from stdin and prints the decoded hex, or
// "invalid", one line each, so test_device_key.py can check the decoder
// against Python's base64 module.

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "device_key.h"

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);               \
        fprintf(stderr, __VA_ARGS__);                                        \
        fputc('\n', stderr);                                                 \
        exit(1);                                                             \
    }                                                                        \
} while (0)

// The "fill" and "counting" cases of device_key_v1_known_answer.json.
#define FILL_KEY_B64      "ERERERERERERERERERERERERERERERERERERERERERE="
#define FILL_KEY_ID_B64   "VVVVVVVVVVVVVVVVVVVVVQ=="
#define COUNT_KEY_B64     "AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="
#define COUNT_KEY_ID_B64  "oKGio6SlpqeoqaqrrK2urw=="
#define VM_ID             "4e024627-69ec-4c83-a7fa-9ff8b8d73c61"

static bool all_zero(const void *p, size_t len) {
    const unsigned char *b = p;
    for (size_t i = 0; i < len; i++) {
        if (b[i]) return false;
    }
    return true;
}

static device_key_fields_t parse_json(const char *json, device_key_binding_t *out) {
    cJSON *root = cJSON_ParseWithLength(json, strlen(json));
    CHECK(root != NULL, "test JSON did not parse: %s", json);
    device_key_fields_t result = device_key_parse_provision(root, out);
    cJSON_Delete(root);
    return result;
}

static void test_codec_matches_the_known_answer_keys(void) {
    uint8_t key[DEVICE_KEY_BYTES];
    uint8_t key_id[DEVICE_KEY_ID_BYTES];
    CHECK(device_key_b64_decode(COUNT_KEY_B64, key, sizeof(key)), "count key");
    for (int i = 0; i < DEVICE_KEY_BYTES; i++) {
        CHECK(key[i] == i, "count key byte %d", i);
    }
    CHECK(device_key_b64_decode(COUNT_KEY_ID_B64, key_id, sizeof(key_id)), "count id");
    for (int i = 0; i < DEVICE_KEY_ID_BYTES; i++) {
        CHECK(key_id[i] == 0xa0 + i, "count key id byte %d", i);
    }

    char b64[DEVICE_KEY_B64_LEN(DEVICE_KEY_BYTES) + 1];
    CHECK(device_key_b64_encode(key, sizeof(key), b64, sizeof(b64)), "encode");
    CHECK(strcmp(b64, COUNT_KEY_B64) == 0, "encode gave %s", b64);
    CHECK(!device_key_b64_encode(key, sizeof(key), b64, sizeof(b64) - 1),
          "encode must refuse a buffer without room for the NUL");
}

static void test_decode_is_strict(void) {
    uint8_t key[DEVICE_KEY_BYTES];
    uint8_t key_id[DEVICE_KEY_ID_BYTES];
    static const char *const bad_keys[] = {
        "",
        // Unpadded and URL-safe forms of a valid key.
        "ERERERERERERERERERERERERERERERERERERERERERE",
        "ERERERERERERERERERERERERERERERERERERERERER-=",
        // One character short, one long, and padding in the middle.
        "ERERERERERERERERERERERERERERERERERERERERER=",
        "ERERERERERERERERERERERERERERERERERERERERERE==",
        "ERERERERERERERERERERERERERER=RERERERERERERE=",
        // Whitespace and a NUL-terminated prefix are not tolerated either.
        " ERERERERERERERERERERERERERERERERERERERERERE=",
        "ERERERERERERERERERERERERERERERERERERERERERE=\n",
        // Non-canonical: the bits the padding drops are not zero.
        "ERERERERERERERERERERERERERERERERERERERERERF=",
        // 16 bytes is the key id's length, not the key's.
        FILL_KEY_ID_B64,
    };
    for (size_t i = 0; i < sizeof(bad_keys) / sizeof(bad_keys[0]); i++) {
        memset(key, 0xaa, sizeof(key));
        CHECK(!device_key_b64_decode(bad_keys[i], key, sizeof(key)),
              "accepted bad key %zu: '%s'", i, bad_keys[i]);
        CHECK(all_zero(key, sizeof(key)), "bad key %zu left bytes behind", i);
    }
    CHECK(!device_key_b64_decode("VVVVVVVVVVVVVVVVVVVVVR==", key_id, sizeof(key_id)),
          "non-canonical key id accepted");
    CHECK(!device_key_b64_decode(FILL_KEY_B64, key_id, sizeof(key_id)),
          "32-byte value accepted as a key id");
    CHECK(!device_key_b64_decode(NULL, key_id, sizeof(key_id)), "NULL accepted");
}

static void test_all_four_fields_parse(void) {
    device_key_binding_t b;
    device_key_fields_t r = parse_json(
        "{\"device_key\":\"" COUNT_KEY_B64 "\",\"device_key_id\":\"" COUNT_KEY_ID_B64
        "\",\"vm_id\":\"" VM_ID "\",\"vm_kind\":\"attested\"}", &b);
    CHECK(r == DEVICE_KEY_FIELDS_VALID, "valid fields gave %d", (int)r);
    CHECK(b.key[0] == 0x00 && b.key[31] == 0x1f, "key bytes");
    CHECK(b.key_id[0] == 0xa0 && b.key_id[15] == 0xaf, "key id bytes");
    CHECK(strcmp(b.vm_id, VM_ID) == 0, "vm_id %s", b.vm_id);
    CHECK(b.vm_kind == DEVICE_VM_KIND_ATTESTED, "vm_kind");
    CHECK(strcmp(b.vm_kind_name, "attested") == 0, "vm_kind_name %s", b.vm_kind_name);

    r = parse_json(
        "{\"device_key\":\"" FILL_KEY_B64 "\",\"device_key_id\":\"" FILL_KEY_ID_B64
        "\",\"vm_id\":\"" VM_ID "\",\"vm_kind\":\"svm\"}", &b);
    CHECK(r == DEVICE_KEY_FIELDS_VALID && b.vm_kind == DEVICE_VM_KIND_STANDARD, "svm");
    CHECK(strcmp(b.vm_kind_name, "svm") == 0, "standard name");
}

static void test_no_fields_is_keyless_setup(void) {
    device_key_binding_t b;
    memset(&b, 0xaa, sizeof(b));
    CHECK(parse_json("{\"action\":\"provision_v2\",\"ssid\":\"x\"}", &b)
          == DEVICE_KEY_FIELDS_ABSENT, "no fields must be ABSENT");
    CHECK(all_zero(&b, sizeof(b)), "ABSENT must leave the binding wiped");
}

static void test_fields_are_all_or_none(void) {
    static const char *const partial[] = {
        "{\"device_key\":\"" FILL_KEY_B64 "\"}",
        "{\"device_key_id\":\"" FILL_KEY_ID_B64 "\"}",
        "{\"vm_id\":\"" VM_ID "\"}",
        "{\"vm_kind\":\"attested\"}",
        "{\"device_key_id\":\"" FILL_KEY_ID_B64 "\",\"vm_id\":\"" VM_ID
            "\",\"vm_kind\":\"attested\"}",
        "{\"device_key\":\"" FILL_KEY_B64 "\",\"vm_id\":\"" VM_ID
            "\",\"vm_kind\":\"attested\"}",
        "{\"device_key\":\"" FILL_KEY_B64 "\",\"device_key_id\":\"" FILL_KEY_ID_B64
            "\",\"vm_kind\":\"attested\"}",
        "{\"device_key\":\"" FILL_KEY_B64 "\",\"device_key_id\":\"" FILL_KEY_ID_B64
            "\",\"vm_id\":\"" VM_ID "\"}",
    };
    for (size_t i = 0; i < sizeof(partial) / sizeof(partial[0]); i++) {
        device_key_binding_t b;
        CHECK(parse_json(partial[i], &b) == DEVICE_KEY_FIELDS_INVALID,
              "partial set %zu accepted: %s", i, partial[i]);
        CHECK(all_zero(&b, sizeof(b)), "partial set %zu left key bytes", i);
    }
}

static void test_malformed_fields_are_invalid(void) {
#define WITH(key, id, vm, kind)                                              \
    "{\"device_key\":" key ",\"device_key_id\":" id ",\"vm_id\":" vm         \
    ",\"vm_kind\":" kind "}"
#define K "\"" FILL_KEY_B64 "\""
#define I "\"" FILL_KEY_ID_B64 "\""
#define V "\"" VM_ID "\""
    static const char *const malformed[] = {
        // Present but not strings.
        WITH("null", I, V, "\"attested\""),
        WITH(K, "null", V, "\"attested\""),
        WITH(K, I, "null", "\"attested\""),
        WITH(K, I, V, "null"),
        WITH(K, I, V, "true"),
        WITH(K, I, "[]", "\"attested\""),
        // Key and id swapped, so both lengths are wrong.
        WITH(I, K, V, "\"attested\""),
        // A 31-byte key and a 17-byte id.
        WITH("\"ERERERERERERERERERERERERERERERERERERERERERE\"", I, V, "\"attested\""),
        WITH("\"" FILL_KEY_B64 "\"", "\"VVVVVVVVVVVVVVVVVVVVVVU=\"", V, "\"attested\""),
        // Empty, oversized, and non-printable VM ids.
        WITH(K, I, "\"\"", "\"attested\""),
        WITH(K, I,
             "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"",
             "\"attested\""),
        WITH(K, I, "\"vm id\"", "\"attested\""),
        WITH(K, I, "\"vm\\nid\"", "\"attested\""),
        // vm_kind is 1..15 of [a-z0-9_-].
        WITH(K, I, V, "\"\""),
        WITH(K, I, V, "\"Attested\""),
        WITH(K, I, V, "\"attested \""),
        WITH(K, I, V, "\"a/b\""),
        WITH(K, I, V, "\"abcdefghijklmnop\""),
    };
#undef WITH
#undef K
#undef I
#undef V
    for (size_t i = 0; i < sizeof(malformed) / sizeof(malformed[0]); i++) {
        device_key_binding_t b;
        CHECK(parse_json(malformed[i], &b) == DEVICE_KEY_FIELDS_INVALID,
              "malformed set %zu accepted: %s", i, malformed[i]);
        CHECK(all_zero(&b, sizeof(b)), "malformed set %zu left key bytes", i);
    }
}

static void test_vm_id_bounds(void) {
    char id[DEVICE_KEY_VM_ID_MAX + 2];
    memset(id, 'a', sizeof(id));
    id[DEVICE_KEY_VM_ID_MAX] = '\0';
    CHECK(device_key_vm_id_valid(id), "64-byte vm_id must be accepted");
    id[DEVICE_KEY_VM_ID_MAX] = 'a';
    id[DEVICE_KEY_VM_ID_MAX + 1] = '\0';
    CHECK(!device_key_vm_id_valid(id), "65-byte vm_id must be refused");
    CHECK(device_key_vm_id_valid("x"), "1-byte vm_id");
    CHECK(!device_key_vm_id_valid(NULL), "NULL vm_id");
}

static void test_key_id_hint_is_first_four_bytes(void) {
    uint8_t key_id[DEVICE_KEY_ID_BYTES];
    CHECK(device_key_b64_decode(COUNT_KEY_ID_B64, key_id, sizeof(key_id)), "id");
    char hint[DEVICE_KEY_ID_HINT_LEN + 1];
    device_key_id_hint(key_id, hint);
    CHECK(strcmp(hint, "a0a1a2a3") == 0, "hint %s", hint);
}

static void test_vm_kinds(void) {
    device_vm_kind_t kind = DEVICE_VM_KIND_NONE;
    CHECK(device_vm_kind_parse("svm", &kind) && kind == DEVICE_VM_KIND_STANDARD, "svm");
    // Any other well-formed kind must attest, so a build without a verifier
    // refuses it rather than treating it as standard.
    CHECK(device_vm_kind_parse("attested", &kind) && kind == DEVICE_VM_KIND_ATTESTED, "attested");
    CHECK(device_vm_kind_parse("x", &kind) && kind == DEVICE_VM_KIND_ATTESTED, "one char");
    CHECK(device_vm_kind_parse("abcdefghijklmno", &kind) && kind == DEVICE_VM_KIND_ATTESTED, "15 chars");
    CHECK(!device_vm_kind_parse("abcdefghijklmnop", &kind) && kind == DEVICE_VM_KIND_NONE, "16 chars");
    CHECK(!device_vm_kind_parse("SVM", &kind) && kind == DEVICE_VM_KIND_NONE, "upper case");
    CHECK(!device_vm_kind_parse("", &kind) && kind == DEVICE_VM_KIND_NONE, "empty");
    CHECK(!device_vm_kind_parse(NULL, &kind) && kind == DEVICE_VM_KIND_NONE, "NULL");
}

static int run_b64_batch(void) {
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = '\0';
        char *space = strchr(line, ' ');
        if (!space) return 2;
        *space = '\0';
        size_t len = (size_t)strtoul(line, NULL, 10);
        uint8_t out[64];
        if (len == 0 || len > sizeof(out)) return 2;
        if (!device_key_b64_decode(space + 1, out, len)) {
            puts("invalid");
            continue;
        }
        for (size_t i = 0; i < len; i++) printf("%02x", out[i]);
        putchar('\n');
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--b64") == 0) return run_b64_batch();

    test_codec_matches_the_known_answer_keys();
    test_decode_is_strict();
    test_all_four_fields_parse();
    test_no_fields_is_keyless_setup();
    test_fields_are_all_or_none();
    test_malformed_fields_are_invalid();
    test_vm_id_bounds();
    test_key_id_hint_is_first_four_bytes();
    test_vm_kinds();
    puts("device_key harness: PASS");
    return 0;
}
