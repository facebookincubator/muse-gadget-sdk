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

// The ML-KEM-1024 encapsulation the firmware links (components/mlkem_native),
// compiled as it is on the device. Only its allocator is replaced, to count
// its working memory and to fail each allocation in turn.
// usage: harness PUBLIC_KEY_HEX COINS_HEX INVALID_PUBLIC_KEY_HEX
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// mlkem-native asks for 32-byte alignment. Each block is preceded by its size,
// in a header as wide as the alignment.
#define TEST_ALIGN 32
static size_t test_live_bytes, test_peak_bytes;
static int test_allocations, test_fail_allocation;

static void *test_aligned_alloc(size_t alignment, size_t size) {
    assert(alignment == TEST_ALIGN && size > 0 && size % alignment == 0);
    if (++test_allocations == test_fail_allocation) return NULL;
    uint8_t *block = aligned_alloc(TEST_ALIGN, TEST_ALIGN + size);
    assert(block);
    memcpy(block, &size, sizeof(size));
    test_live_bytes += size;
    if (test_live_bytes > test_peak_bytes) test_peak_bytes = test_live_bytes;
    return block + TEST_ALIGN;
}

static void test_free(void *pointer) {
    if (!pointer) return;
    uint8_t *block = (uint8_t *)pointer - TEST_ALIGN;
    size_t size;
    memcpy(&size, block, sizeof(size));
    test_live_bytes -= size;
    free(block);
}

#define aligned_alloc test_aligned_alloc
#define free test_free
#include "mlkem1024_encaps.c"
#undef aligned_alloc
#undef free

static void unhex(const char *hex, uint8_t *out, size_t len) {
    assert(strlen(hex) == len * 2);
    for (size_t i = 0; i < len; i++) {
        unsigned byte;
        assert(sscanf(hex + i * 2, "%2x", &byte) == 1);
        out[i] = (uint8_t)byte;
    }
}

static void print_hex(const char *name, const uint8_t *data, size_t len) {
    printf("%s=", name);
    for (size_t i = 0; i < len; i++) printf("%02x", data[i]);
    printf("\n");
}

static int all_zero(const uint8_t *data, size_t len) {
    uint8_t any = 0;
    for (size_t i = 0; i < len; i++) any |= data[i];
    return any == 0;
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    static uint8_t public_key[MLKEM1024_PUBLIC_KEY_BYTES], invalid_key[MLKEM1024_PUBLIC_KEY_BYTES];
    static uint8_t ciphertext[MLKEM1024_CIPHERTEXT_BYTES];
    uint8_t coins[MLKEM1024_COINS_BYTES], secret[MLKEM1024_SHARED_SECRET_BYTES];
    unhex(argv[1], public_key, sizeof(public_key));
    unhex(argv[2], coins, sizeof(coins));
    unhex(argv[3], invalid_key, sizeof(invalid_key));

    assert(mlkem1024_encaps(ciphertext, secret, public_key, coins) == MLKEM1024_OK);
    assert(test_live_bytes == 0);
    print_hex("ciphertext", ciphertext, sizeof(ciphertext));
    print_hex("secret", secret, sizeof(secret));
    printf("allocations=%d\n", test_allocations);
    printf("peak_heap_bytes=%zu\n", test_peak_bytes);

    // Without memory it reports so, leaks nothing and leaves no partial output.
    int allocations = test_allocations;
    for (int fail = 1; fail <= allocations; fail++) {
        memset(ciphertext, 0xa5, sizeof(ciphertext));
        memset(secret, 0xa5, sizeof(secret));
        test_allocations = 0;
        test_fail_allocation = fail;
        assert(mlkem1024_encaps(ciphertext, secret, public_key, coins) == MLKEM1024_ERR_NO_MEMORY);
        assert(test_live_bytes == 0);
        assert(all_zero(ciphertext, sizeof(ciphertext)) && all_zero(secret, sizeof(secret)));
    }
    test_fail_allocation = 0;

    // FIPS 203 section 7.2: a coefficient outside 0..3328 refuses the key.
    memset(ciphertext, 0xa5, sizeof(ciphertext));
    memset(secret, 0xa5, sizeof(secret));
    assert(mlkem1024_encaps(ciphertext, secret, invalid_key, coins) == MLKEM1024_ERR_INVALID_PUBLIC_KEY);
    assert(test_live_bytes == 0);
    assert(all_zero(ciphertext, sizeof(ciphertext)) && all_zero(secret, sizeof(secret)));
    printf("ok\n");
    return 0;
}
