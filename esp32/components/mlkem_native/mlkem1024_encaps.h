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
 * ML-KEM-1024 encapsulation (FIPS 203), the only ML-KEM operation a device
 * needs in pairing v6. Implemented by mlkem-native (upstream/).
 */
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MLKEM1024_PUBLIC_KEY_BYTES 1568
#define MLKEM1024_CIPHERTEXT_BYTES 1568
#define MLKEM1024_SHARED_SECRET_BYTES 32
#define MLKEM1024_COINS_BYTES 32

#define MLKEM1024_OK 0
#define MLKEM1024_ERR_INVALID_PUBLIC_KEY (-1)
#define MLKEM1024_ERR_NO_MEMORY (-2)
#define MLKEM1024_ERR_FAILED (-3)

/*
 * Encapsulates to `public_key` with the 32 fresh random bytes in `coins`,
 * which must come from the secure random generator and never be reused.
 * Refuses a public key that fails the FIPS 203 section 7.2 modulus check.
 * Working memory (about 19 KB) comes from the heap, not the stack. On any
 * error the outputs hold no secret.
 */
int mlkem1024_encaps(uint8_t ciphertext[MLKEM1024_CIPHERTEXT_BYTES],
                     uint8_t shared_secret[MLKEM1024_SHARED_SECRET_BYTES],
                     const uint8_t public_key[MLKEM1024_PUBLIC_KEY_BYTES],
                     const uint8_t coins[MLKEM1024_COINS_BYTES]);

#ifdef __cplusplus
}
#endif
