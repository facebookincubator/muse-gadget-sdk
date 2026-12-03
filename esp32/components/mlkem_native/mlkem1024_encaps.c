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

/*
 * One translation unit: mlkem-native's single-file build, configured for
 * ML-KEM-1024 encapsulation only, with every upstream symbol static.
 */
#include "mlkem1024_encaps.h"

#include <string.h>

/* Found on the include path: build this file with this directory in it. */
#define MLK_CONFIG_FILE "mlkem1024_encaps_config.h"

#include "upstream/mlkem/mlkem_native.c"
#include "upstream/mlkem/mlkem_native.h"

_Static_assert(MLKEM1024_PUBLIC_KEY_BYTES == MLKEM1024_PUBLICKEYBYTES, "public key size");
_Static_assert(MLKEM1024_CIPHERTEXT_BYTES == MLKEM1024_CIPHERTEXTBYTES, "ciphertext size");
_Static_assert(MLKEM1024_SHARED_SECRET_BYTES == MLKEM_BYTES, "shared secret size");
_Static_assert(MLKEM1024_COINS_BYTES == MLKEM_SYMBYTES, "coins size");

int mlkem1024_encaps(uint8_t ciphertext[MLKEM1024_CIPHERTEXT_BYTES],
                     uint8_t shared_secret[MLKEM1024_SHARED_SECRET_BYTES],
                     const uint8_t public_key[MLKEM1024_PUBLIC_KEY_BYTES],
                     const uint8_t coins[MLKEM1024_COINS_BYTES]) {
    int rc = mlk1024_enc_derand(ciphertext, shared_secret, public_key, coins);
    if (rc == 0) return MLKEM1024_OK;
    memset(ciphertext, 0, MLKEM1024_CIPHERTEXT_BYTES);
    memset(shared_secret, 0, MLKEM1024_SHARED_SECRET_BYTES);
    if (rc == MLK_ERR_INVALID_PK) return MLKEM1024_ERR_INVALID_PUBLIC_KEY;
    if (rc == MLK_ERR_OUT_OF_MEMORY) return MLKEM1024_ERR_NO_MEMORY;
    return MLKEM1024_ERR_FAILED;
}
