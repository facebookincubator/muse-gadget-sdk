<!--
Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Server certificates

Every connection that carries Muse's credentials is pinned: the server's
certificate chain must end at one of a short list of root CAs, not at any of
the roots in ESP-IDF's CA bundle. A certificate some other CA issued for a
Muse name, by mistake or under compulsion, gets nowhere.

## What is pinned

Muse's own servers: `muse.ai`, `metaaivm.com`, `meta.ai` and every name under
them (`api.muse.ai`, `hatch.metaaivm.com`, `hatch-api.meta.ai`). The
connections to them are the device's control session, Muse chat, the VM API
(token mint and refresh, VM lookup, the Gadget API) and the VM list, with or
without a network proxy.

Their chains must end at one of the 17 roots in
`components/muse_server_trust/pinned_roots.pem`, the roots Meta's own apps pin
for its domains: DigiCert's, Sectigo's (COMODO and USERTrust), GlobalSign's and
Let's Encrypt's (ISRG). These are public CAs, valid into 2028 to 2046, and
Muse's certificates come from one of them, so the pin keeps holding when a
server certificate is renewed or Muse moves between those CAs.

Downloads from a URL anyone may give (`display.draw_url`, Wi-Fi OTA) send no
Muse credentials and keep ESP-IDF's CA bundle (Configuration gotchas in
`AGENTS.md`), as does any server outside those domains, such as a development
host `CONFIG_HOMEHUB_CUSTOM_SERVER_HOSTS` lets setup name.

## How it works

`components/muse_server_trust` chooses each connection's check by the server's
name (`muse_server_trust_for_host()`, `muse_server_trust_for_url()`), as the
connection's `crt_bundle_attach`. For Muse's servers it hands Mbed TLS a
trusted-CA callback that offers only the pinned roots named as a
certificate's issuer, so Mbed TLS's own chain verification can end nowhere
else. The roots are stored whole in flash (about 18 KB) and parsed in place,
one at a time during a handshake; nothing stays in RAM between handshakes.
Dates aren't checked, as everywhere on the device (`CONFIG_MBEDTLS_HAVE_TIME_DATE`
is off).

A new connection that carries Muse's credentials picks its check the same way;
`tests/test_muse_server_trust.py` fails on one that reaches for the CA bundle
itself.

## When the pin fails

The handshake fails like any certificate error: ESP-IDF logs `Failed to
verify peer certificate!` (the reasons at debug level), and the control
session logs `TLS connect failed` and retries. A network that intercepts TLS
(a corporate inspection proxy) can't reach Muse at all, as with Meta's apps.
A plain HTTP CONNECT proxy is fine.

## Changing the list

A gadget keeps the list it was built with for as long as it runs that
firmware, and many are flashed once. Only change it to follow the list Meta's
apps pin, and add a root well before any Muse server's chain ends at it:

1. Edit `pinned_roots.pem`: each root as PEM, under a comment with its name,
   subject, expiry and the SHA-256 of the whole certificate. The Linux SDK
   pins the same roots (`linux/src/musegadget/data/pinned_roots.pem`, its
   `tls.py`): make the same change there.
2. Update `PINNED_ROOTS` in `tests/test_muse_server_trust.py` and in
   `linux/tests/test_tls.py` to the same fingerprints, in the same order.
3. Run `python3 -m unittest tests.test_muse_server_trust`. Its harness checks
   the chains Muse's servers serve (`tests/vectors/server_trust/`) against the
   list with ESP-IDF's own Mbed TLS; capture fresh ones with `openssl s_client
   -showcerts` if a server's chain changed.

The build turns the PEM into a C table (`gen_pinned_roots.py`); nothing else
needs regenerating.
