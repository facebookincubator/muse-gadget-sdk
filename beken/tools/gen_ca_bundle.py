#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Generates components/mg_wifi/mg_wifi_ca.c: the TLS roots the gadget trusts, from Mozilla's root store.

    curl -fsSLo cacert.pem https://curl.se/ca/cacert.pem
    tools/gen_ca_bundle.py cacert.pem > components/mg_wifi/mg_wifi_ca.c

Any PEM bundle extracted from Mozilla's store does (curl's cacert.pem, certifi's, a Linux distribution's): only the
roots below are taken, each by its SHA-256 fingerprint, so the output is the same from any of them, and a bundle
missing one is refused. Nothing else in a bundle is ever taken.

The roots: DigiCert Global Root G2, which the Muse hosts (api.muse.ai, hatch.metaaivm.com) chain to and the only
one the Muse API and the VM session trust; and for downloads from wherever a URL points (the bench build's ota.url,
display.draw_url), the roots behind most of the web's HTTPS: Let's Encrypt (ISRG), DigiCert, Google Trust Services,
GlobalSign, Amazon, GoDaddy and Starfield, Sectigo (USERTrust, COMODO), Microsoft and SSL.com, a small stand-in for
the ESP32 SDK's esp_crt_bundle. Python 3 alone; no OpenSSL needed. The certificates keep Mozilla's license
(MPL-2.0), as the output's header says.
"""
import base64
import hashlib
import re
import sys

# (name, SHA-256 of the DER), in the order they go into the bundle.
ROOTS = [
    ("DigiCert Global Root G2", "cb3ccbb76031e5e0138f8dd39a23f9de47ffc35e43c1144cea27d46a5ab1cb5f"),
    ("DigiCert Global Root G3", "31ad6648f8104138c738f39ea4320133393e3a18cc02296ef97c2ac9ef6731d0"),
    ("DigiCert TLS RSA4096 Root G5", "371a00dc0533b3721a7eeb40e8419e70799d2b0a0f2c1d80693165f7cec4ad75"),
    ("DigiCert TLS ECC P384 Root G5", "018e13f0772532cf809bd1b17281867283fc48c6e13be9c69812854a490c1b05"),
    ("ISRG Root X1", "96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6"),
    ("ISRG Root X2", "69729b8e15a86efc177a57afb7171dfc64add28c2fca8cf1507e34453ccb1470"),
    ("GTS Root R1", "d947432abde7b7fa90fc2e6b59101b1280e0e1c7e4e40fa3c6887fff57a7f4cf"),
    ("GTS Root R3", "34d8a73ee208d9bcdb0d956520934b4e40e69482596e8b6f73c8426b010a6f48"),
    ("GTS Root R4", "349dfa4058c5e263123b398ae795573c4e1313c83fe68f93556cd5e8031b3c7d"),
    ("GlobalSign Root CA - R3", "cbb522d7b7f127ad6a0113865bdf1cd4102e7d0759af635a7cf4720dc963c53b"),
    ("GlobalSign Root CA - R6", "2cabeafe37d06ca22aba7391c0033d25982952c453647349763a3ab5ad6ccf69"),
    ("GlobalSign ECC Root CA - R4", "b085d70b964f191a73e4af0d54ae7a0e07aafdaf9b71dd0862138ab7325a24a2"),
    ("GlobalSign ECC Root CA - R5", "179fbc148a3dd00fd24ea13458cc43bfa7f59c8182d783a513f6ebec100c8924"),
    ("GlobalSign Root R46", "4fa3126d8d3a11d1c4855a4f807cbad6cf919d3a5a88b03bea2c6372d93c40c9"),
    ("GlobalSign Root E46", "cbb9c44d84b8043e1050ea31a69f514955d7bfd2e2c6b49301019ad61d9f5058"),
    ("Amazon Root CA 1", "8ecde6884f3d87b1125ba31ac3fcb13d7016de7f57cc904fe1cb97c6ae98196e"),
    ("Amazon Root CA 2", "1ba5b2aa8c65401a82960118f80bec4f62304d83cec4713a19c39c011ea46db4"),
    ("Amazon Root CA 3", "18ce6cfe7bf14e60b2e347b8dfe868cb31d02ebb3ada271569f50343b46db3a4"),
    ("Amazon Root CA 4", "e35d28419ed02025cfa69038cd623962458da5c695fbdea3c22b0bfb25897092"),
    ("Go Daddy Root Certificate Authority - G2", "45140b3247eb9cc8c5b4f0d7b53091f73292089e6e5a63e2749dd3aca9198eda"),
    ("Starfield Root Certificate Authority - G2", "2ce1cb0bf9d2f9e102993fbe215152c3b2dd0cabde1c68e5319b839154dbb7f5"),
    ("Starfield Services Root Certificate Authority - G2",
     "568d6905a2c88708a4b3025190edcfedb1974a606a13c6e5290fcb2ae63edab5"),
    ("USERTrust RSA Certification Authority", "e793c9b02fd8aa13e21c31228accb08119643b749c898964b1746d46c3d4cbd2"),
    ("USERTrust ECC Certification Authority", "4ff460d54b9c86dabfbcfc5712e0400d2bed3fbc4d4fbdaa86e06adcd2a9ad7a"),
    ("COMODO RSA Certification Authority", "52f0e1c4e58ec629291b60317f074671b85d7ea80d5b07273463534b32b40234"),
    ("COMODO ECC Certification Authority", "1793927a0614549789adce2f8f34f7f0b66d0f3ae3a3b84d21ec15dbba4fadc7"),
    ("Sectigo Public Server Authentication Root R46",
     "7bb647a62aeeac88bf257aa522d01ffea395e0ab45c73f93f65654ec38f25a06"),
    ("Sectigo Public Server Authentication Root E46",
     "c90f26f0fb1b4018b22227519b5ca2b53e2ca5b3be5cf18efe1bef47380c5383"),
    ("Microsoft RSA Root Certificate Authority 2017",
     "c741f70f4b2a8d88bf2e71c14122ef53ef10eba0cfa5e64cfa20f418853073e0"),
    ("Microsoft ECC Root Certificate Authority 2017",
     "358df39d764af9e1b766e9c972df352ee15cfac227af6ad1d70e8e4a6edcba02"),
    ("SSL.com TLS RSA Root CA 2022", "8faf7d2e2cb4709bb8e0b33666bf75a5dd45b5de480f8ea8d4bfe6bebc17f2ed"),
    ("SSL.com Root Certification Authority RSA", "85666a562ee0be5ce925c1d8890a6f76a87ec16d4d7d5f29ea7419cf20123b69"),
]

HEADER = """/*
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
 * The TLS roots the gadget trusts (mg_wifi_ca.h), DER, from Mozilla's root store. Generated by
 * tools/gen_ca_bundle.py, which says which roots and why; don't edit.
 *
 * The certificates come from Mozilla's CA certificate store and are subject to the terms of the Mozilla Public
 * License, v. 2.0 (https://mozilla.org/MPL/2.0/); the code around them is under the Apache License above.
 */"""


def tlv(der, i):
    """(tag, start of the value, end of the value) of the DER element at i."""
    tag, n = der[i], der[i + 1]
    i += 2
    if n & 0x80:
        k, n = n & 0x7F, 0
        for _ in range(k):
            n, i = n << 8 | der[i], i + 1
    return tag, i, i + n


def not_after(der):
    """The certificate's notAfter as YYYY-MM-DD."""
    _, tbs, _ = tlv(der, 0)
    _, i, _ = tlv(der, tbs)          # tbsCertificate
    tag, _, end = tlv(der, i)
    if tag == 0xA0:                  # [0] version
        i = end
    for _ in range(3):               # serialNumber, signature, issuer
        _, _, i = tlv(der, i)
    _, v, _ = tlv(der, i)            # validity
    _, _, v = tlv(der, v)            # notBefore
    tag, s, e = tlv(der, v)          # notAfter
    t = der[s:e].decode()
    if tag == 0x17:                  # UTCTime: YYMMDD...
        t = ("19" if int(t[:2]) >= 50 else "20") + t
    return "%s-%s-%s" % (t[:4], t[4:6], t[6:8])


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    pem = open(sys.argv[1]).read()
    found = {}
    for b64 in re.findall(r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", pem, re.S):
        der = base64.b64decode("".join(b64.split()))
        found[hashlib.sha256(der).hexdigest()] = der
    missing = [name for name, fp in ROOTS if fp not in found]
    if missing:
        sys.exit("gen_ca_bundle: not in %s: %s" % (sys.argv[1], ", ".join(missing)))
    out = [HEADER, "#include <stddef.h>", "#include <stdint.h>", "", '#include "mg_wifi_ca.h"', ""]
    total = 0
    for i, (name, fp) in enumerate(ROOTS):
        der = found[fp]
        total += len(der)
        out.append("/* %s, valid to %s, SHA-256 %s */" % (name, not_after(der), fp))
        out.append("static const uint8_t ca%d[] = {" % i)
        for k in range(0, len(der), 16):
            out.append("\t" + ", ".join("0x%02x" % b for b in der[k:k + 16]) + ",")
        out.append("};")
    out.append("")
    out.append("const mgw_ca_t mgw_ca_roots[] = {")
    for i, (name, _) in enumerate(ROOTS):
        out.append('\t{"%s", ca%d, sizeof(ca%d)},' % (name, i, i))
    out.append("};")
    out.append("const size_t mgw_ca_count = sizeof(mgw_ca_roots) / sizeof(mgw_ca_roots[0]);   /* %d roots, %d bytes */"
               % (len(ROOTS), total))
    print("\n".join(out))


if __name__ == "__main__":
    main()
