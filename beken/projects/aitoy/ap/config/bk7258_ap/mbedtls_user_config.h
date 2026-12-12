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
 * What the AI Toy adds to the SDK's own reduced mbedTLS configuration (psa_mbedtls's mbedtls_psa_crypto_config.h,
 * its !CONFIG_FULL_MBEDTLS block), through that file's MBEDTLS_USER_CONFIG_FILE hook (ap/CMakeLists.txt): for every
 * component that reads mbedTLS's headers.
 *
 * SHA-384 (and SHA-512, which it is built on): without it mbedTLS can't parse a certificate signed with
 * ecdsa-with-SHA384 and leaves it out of the server's chain, so a server whose chain has one (Let's Encrypt's ECDSA
 * intermediates, and the P-384 roots in components/mg_wifi/mg_wifi_ca.c) fails the handshake.
 */
#define MBEDTLS_SHA512_C
#define MBEDTLS_SHA384_C
