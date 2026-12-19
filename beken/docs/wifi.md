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

# AI Toy (AIT1) Wi-Fi

The toy joins the owner's Wi-Fi and runs Muse's Home Link on it, as the ESP32
SDK's Home Link boards do: its own session with the owner's Muse VM, Noise
encrypted, carries the gadget's commands, chat and voice notes, and a tunnel
into the home network. Bluetooth keeps working beside it, and takes over when
Wi-Fi is gone.

| Code | What |
|---|---|
| `components/mg_wifi` | the networks, Muse's API, the VM session, the tunnel, TLS |
| `components/mg_chat` | chat and voice notes over the VM session |
| `components/mg_ota_wifi` | bench builds: an update by URL from the console (`ota.url`) |
| `components/mg_linkcmds` | the Home Link commands (docs/linkcmds.md) |
| `components/muse_gadget/mg_bk_wifi.c` | the record's flash, the console words, the eyes' link icon |

## Networks

- **Where a network comes from.** Link setup's Wi-Fi step in the Muse app
  (`mg_wifi_setup_join`, `mg_wifi_scan` with the setup's token, then
  `mg_wifi_save` in the setup's commit, taken back with `mg_wifi_save_undo`
  if the rest of the commit fails), or the console's `wifi join` in an
  automation build (`CONFIG_MG_AUTOMATION`). A network on trial during setup
  isn't stored until the commit; ending the setup without it goes back to the
  stored networks. Link setup's join and end wait in state the Wi-Fi task
  takes every round, so a full event queue loses neither, and a later one
  replaces one the task hasn't taken yet.
- **Saved networks.** Up to 8, most recently joined first, as the ESP32's
  `wifi_known.c`. A new network goes first and the others stay; beyond 8 the
  oldest is dropped. At boot the first is joined. When it can't be, the gadget
  scans and joins the strongest saved network the scan shows, then any saved
  hidden network by name; the one that joins becomes first.
- **Each network's kind** (`open`, `owe`, `psk`, `sae`: provision_v2's
  `auth`) is saved with it. A network is saved only with a password that fits
  its kind, so a missing password never makes a secured network open. A `sae`
  password is 1-64 characters, a `psk` password (and one sent with no kind)
  is 8-63 characters or 64 hex digits, and the console's `wifi join` uses the
  `psk` rule. A network with a kind joins only an access point that meets it,
  as the ESP32's join threshold: WPA2-Personal or better for `psk`, WPA3 (its
  transition mode too) for `sae`, OWE for `owe`, never open, WEP or WPA. A
  password with no kind (the console's joins, an older record) means `psk`:
  a password always means a secured network.
- **A setup that names no kind** takes one, as the protocol's README says
  (`mgw_kind_for`, after a scan): the kind the network is saved with, else,
  with a password, `sae` when every access point the scans heard asking for
  a password under its name speaks WPA3 alone and `psk` otherwise (an open
  access point of the same name changes nothing). Without a password it joins
  only a network the scans heard open and nothing else under its name, and
  that isn't saved as secured; otherwise it fails as `wifi_failed`
  (`unsupported_security`, or `not_found` when nothing under the name was
  heard). The commit saves the kind the join took, so a network saved as
  `sae` stays `sae`.
- **Every join is held to its kind before it starts**, in the station
  config's security, and `tools/sdk_wifi_sae_only.patch` makes the CP honor
  it: `sae` asks for SAE alone with protected management frames required
  (`WIFI_SECURITY_WPA3_SAE`), so the gadget never offers a WPA2 handshake for
  it, and `psk` asks for WPA2-Personal or better (`WIFI_SECURITY_WPA3_WPA2_MIXED`:
  PSK, PSK-SHA256 or SAE on RSN), so it never joins an open, WEP or WPA
  access point that takes its name. The SDK did neither: it dropped the
  config's security, offered WPA2-PSK beside SAE for every password, and
  fitted the network to whatever access point took its name, open included.
  An access point in WPA2/WPA3 transition mode is joined with SAE for `sae`.
  If the CP can't put those settings in place, nothing connects: the station
  stops again, and the attempt fails (at its 30 s) and is tried again as any
  failed attempt is. An open network's security stays unset.
- **The link is checked too.** For every kind the gadget checks the link as
  it comes up: a weaker access point under the same name is left as a failed
  attempt (`unsupported_security` for Link setup).
- **`psk` rises to `sae` only on WPA3-only evidence.** Where the scans since
  the gadget started heard every access point asking for a password under a
  `psk` network's name speak WPA3 alone, its join is held to WPA3 (SAE alone,
  protected management frames required), and once that join is up it is saved
  as `sae`, so its later joins are held to WPA3 too. No such evidence, or a
  WPA2 access point heard under the name, leaves it `psk`; a held join that
  doesn't take joins as `psk` from then on (until a restart). A setup's own
  join doesn't rise: the setup's kind is the one it saves.
- **No OWE.** The gadget doesn't offer `owe` (Link setup's `wifi_auth` lists
  `open`, `psk` and `sae`; the CP's supplicant isn't built with OWE), so an
  app's `owe` answers `unsupported_security` and nothing is ever saved as
  `owe`. A setup without a kind or password for a name the scans heard as
  OWE fails the same way rather than joining it as open.
- **A re-setup's network is on trial**, as the protocol's README says for a
  gadget set up again: the gadget doesn't check Muse before the commit, so
  the network a re-setup saves is kept once Muse answers over it (an HTTP
  status from the Muse API, counted as it arrives, over the link to that
  network its connection was made over), and otherwise, after 2 minutes on it
  without an answer (added up over its links since the gadget started) or
  more than 5 joins of it without one (counted in the record, across
  restarts), the networks saved before the re-setup come back, less any
  forgotten during the trial (the endpoints, node id and preferred VM stay
  the new setup's). Until the
  gadget has been on it, nothing is decided. A revert is recorded as owed in
  the record first, then the networks come back with it cleared in the same
  save: a power cut between the two reverts at the next boot, before
  anything joins, and no answer keeps a trial whose revert is owed (nor does
  forgetting its network end it). A decision whose save fails holds: the same
  one is tried again a minute later, and nothing else is decided meanwhile.
  Each trial's links and decisions are its own (every link, a setup join's
  too, has its own number): an answer or a retry of an earlier trial never
  decides a newer one, and a re-setup taken back gives the earlier trial back
  with its own time and joins. An answer over one of a trial's links while a
  later setup's join runs latches its keep, applied as soon as that join stops
  (cancelled, failed, timed out or replaced) unless another trial committed;
  an answer over any other link changes nothing. A commit's trial is adopted
  even when the next session's end (or join) replaces the commit's own end in
  Link setup's request. A second re-setup before the first was kept goes back
  to what came before the first (an owed revert runs before a new setup reads
  the saved networks). Forgetting the network ends a trial whose revert isn't
  owed (nothing comes back). A first setup has nothing to go back to: it keeps
  its network and ends any earlier trial still in the record; a re-setup a
  power cut stops during its commit puts the old record back at the next boot
  (the commit's journal, below).
- **Kept joined.** A drop or a failed round waits 1, 2, 4 ... 32 s, then 60 s
  between tries; an address resets the count. A setup join gets three tries in
  60 s and stops at once on a wrong password; at 60 s without an address it
  ends with a timeout and the gadget goes back to the stored networks. A
  background retry waits while a voice turn streams: the mic is open, or a
  reply is coming (an assistant state of `responding` from a phone whose
  token proof still stands, or any on a bench build; on a release build an
  unproven central's `thinking` and `responding` are ignored, and its idle,
  done or error end a turn as anyone's).
- **The strongest access point.** In a mesh (several access points with one
  name) the supplicant takes the first it hears. A few seconds after joining,
  the gadget scans; an access point of the same network at least 10 dB
  stronger, and meeting its kind, becomes the one it joins, as the ESP32's
  `WIFI_CONNECT_AP_BY_SIGNAL`.
- **The Muse endpoints** (`api_url_v2`, `noise_host`) come with Link setup;
  without them the defaults are used: `https://api.muse.ai` and
  `hatch.metaaivm.com`. Only the hosts the Muse app sends are taken, the ones
  Link setup itself takes, as the ESP32's `muse_server_hosts.h` checks
  (`https://api.muse.ai` or `https://hatch-api.meta.ai` for the API,
  `hatch.metaaivm.com` for Noise): a setup naming another is refused.
- **The node id** the gadget goes by is the one its stored set names (the
  set's flags, Link setup's `mgls_stored_node_id`, as on the other SDKs:
  `gadget-xxxxxx` for every set this core commits), never one guessed from
  the address: link.register, the device session's credentials and the
  device token refresh name the gadget by it. A commit saves it with the
  record, and the refresh sends that one, as the ESP32 sends the id it was set
  up with. A set that names none (stored before the core named ids) runs no
  VM session, hands the phone no credentials, and its pair is neither asked
  with (`fetch_vms`, `wifi vm`) nor refreshed, even when its Wi-Fi record
  kept an id from an earlier image; a refusal never unpairs it: set it up
  again.
- **The VM the phone was on during setup** (`preferred_vm_id`, 1 to 64
  printable characters; a setup without one erases the one saved before) is
  saved with the record too, and the gadget connects to it while the account
  lists it.
- **Every unpair and reset** (Muse's unpair, a revoked refresh, Link setup's
  unpair, `mg.clear`, the S1 reset and the app's clear, the token proof's)
  forgets every saved network's name and password and a re-setup trial's
  records before the set goes, as the ESP32 does since unpairing forgets the
  saved networks (protocols/README.md): none of the owner's networks stays for
  whoever has the gadget next, and a new setup brings its own. A record that
  didn't load is cleared in place; a loaded one's last step clears both copies
  whatever the load found (a torn copy too), read back and zeroed where
  anything is left, and a networks forget whose save doesn't take (a copy that
  won't erase, where the save lands every time) falls back to that clear. Then
  the set goes (both of its slots read back erased or zeroed, a torn one too:
  every erase is read back, never taken from its result, and what it left is
  programmed to zeros), and the Muse endpoints, the preferred VM and the node
  id with it. Each first ends a setup commit's journal left open, then records
  itself with a mark in usr_config sectors 11 and 12 (the journal's copy
  sectors: the mark takes the place of the copies of the saved networks there,
  and nothing else writes them while it stands; a reset's says so, and its
  owners, the card's and the settings', are recorded after the networks and
  the set, before the mark is cleared), or stops with everything as it was.
  Once the first copy reads back the mark is durable, and the networks, the
  set and the endpoints go whatever the second copy does; once they read back
  clean the unpair finishes even when its mark's second copy (sector 12) or a
  reset's owners can't be written: the second copy is erased or zeroed at the
  end, and a storage fault is shown, no setup committing until a restart
  ([storage.md](storage.md), A storage fault). A copy that can't be read
  beside a plain one leaves the kind unknown: the networks and the set go, but
  the owners and the clear wait until it reads, and neither copy is written
  meanwhile. From the mark on, the gadget leaves the network it is on, a setup
  join ends, and nothing is joined until the unpair is done, whatever its
  later steps do. A repeated unpair meanwhile writes nothing; a reset makes
  the unpair under way a reset (as main's ESP32 runs a queued factory reset
  over a pending unpair). From the mark on it always finishes, once each step:
  a step that doesn't take is done again after a wait that doubles from a
  second up to a minute, the set proving nothing, no setup committing and the
  card held meanwhile, and a boot that finds the mark finishes it first (one
  that can't keeps Wi-Fi off for the rest of that boot). The mark is cleared
  by erasing both sectors, read back clean (zeroed when an erase doesn't
  take), so a power cut never leaves a network without its pairing, and no
  copy of a saved network stays behind. A boot that can't read the mark treats
  an unpair as possibly under way: the set proves nothing, Wi-Fi stays off for
  that boot, no setup commits, and an unpair or reset is refused (nothing
  changed), until it reads. Setting the gadget up again isn't an unpair: the
  network a setup brings, and its trial, follow the rules above. Every owner
  change, a committed setup for another owner included (the first one too),
  wipes the card's files and the owner's settings, following the set that
  stands ([storage.md](storage.md)), as the ESP32 wipes the owner's data. The
  SDK's own copy of the network last joined (its fast-connect data) is kept in
  the CP's RAM only (`is_not_support_auto_fci`), never on flash. `wifi forget`
  drops the networks and keeps the endpoints and the setup's VM, as the ESP32
  keeps the setup's VM with the setup. The account's username and the v1 API
  URL that Link setup also sends aren't kept.
- **The record** is two copies in usr_config sectors 7 and 8 (the newer valid
  one wins; a save writes the other copy and reads it back), so a power cut
  during a save leaves the old record or the new one, never a torn one. A
  setup commit whose token step fails takes back only its own save: its copy
  cleared and read back (zeroed where the erase didn't take), and taken back
  only once a fresh read of both copies picks a record identical to the one it
  replaced (after another save, a join reordering the networks meanwhile, that
  record is written again first), which is current again; a save in between
  that failed but stayed on flash isn't taken for it. A record erase that
  doesn't read back clean keeps the copies' order (a later save numbers above
  what's left). If that take-back fails too, or the store can't be read, the
  commit's journal stays open: no setup commits until a restart settles it,
  the set proves nothing meanwhile, and the restart puts back the record from
  before the commit (undoing record changes made in between). A restart that
  can't settle it (the journal or the set can't be read, or the record doesn't
  go back) keeps Wi-Fi off and the set proving nothing until one does; one
  whose journal doesn't close keeps Wi-Fi off too. While a journal is open no
  refreshed token pair is stored: the journal names the set the commit stored,
  and a restart that found the set changed would put the record from before
  the commit back under it.
- **SAFE mode** never starts Wi-Fi, but it loads the record: a setup's
  commit and a Forget there keep the record with the set (its endpoints and
  node id), and `wifi known` and `wifi forget` work on it.
- **A record that didn't load** (no memory, or a copy couldn't be read: it
  may be the newer one) is never taken as empty or as the other copy: Wi-Fi stays off, Link setup offers no Wi-Fi step,
  and a setup's commit loads the record again and is refused without it, so
  no set is stored without its record.

## Muse over Wi-Fi

1. **Muse's API.** With the device access token from Link setup, the gadget
   asks `GET {api_url_v2}/fetch_vms` for the owner's VMs and picks one, as
   the ESP32's `vm_select_unbound()`: the VM the phone was on during setup
   (`preferred_vm_id`, saved with the record) while the list has it, else
   the one marked `default`, else the first, among the entries with a URL
   and a token. A VM's id is its `vm_id`, else its URL's first host label
   (`wss://<id>.<domain>/`, letters, digits and dashes only); a VM's name is
   never an id. That's the shared rule
   (`protocols/test-vectors/vm-select-v1.json`, which the wifi host suite
   replays, as the ESP32 and Linux suites do): the preferred VM is matched
   by that id, and the session names it: up to 127 bytes, as the ESP32
   connects (the preferred id is 1 to 64, as Link setup's core takes it).
   A VM picked with no id to take, or one longer than 127 bytes (never
   cut), gets no session, and the next try backs off as after any
   failure. It takes that VM's session
   token (TLS 1.2, verified against DigiCert Global Root G2 only:
   the root `api.muse.ai` and `hatch.metaaivm.com` chain to). Every TLS
   connection looks its host up and connects within its timeout (15 s here,
   lwIP's DNS retries included), shakes hands within it in all, and each
   write and each read takes it at most, however the peer
   trickles its bytes: every receive and send inside one waits only what's
   left of it. A peer that stops reading ends the call, never the task.
2. **The VM session.** A WebSocket to the Noise host, `GET
   /v1/noise?vm_id=...` with the VM token (the ESP32's `noise_upgrade.h`
   request), then the Noise XX handshake and the session, on the ESP32 SDK's
   own Noise core (`esp32/components/noise_core`). X25519 is HACL*'s, from the
   copy of Mbed TLS's Everest driver in the Beken SDK; AES-GCM, SHA-256 and
   HKDF are the SDK's Mbed TLS. Self-tests at boot (RFC 7748 for X25519, a
   known AES-GCM answer) keep the session off if they fail. Retries: 1, 2, 4
   ... 15 s; 60 s after a refused token. A WebSocket ping after 60 s with
   nothing sent, or with nothing received since the last ping; 150 s with
   nothing received ends the session, as the ESP32's `RX_IDLE_TIMEOUT_MS`
   (two pings unanswered: a half-open connection keeps taking writes for
   minutes), and the gadget connects again. The session is bound to the setup it started under: a re-setup
   (one that keeps the network or changes only the tokens too) or a Forget
   ends it, a fetch or handshake that finishes after one is dropped, and no
   session runs on a Link setup's trial network.
3. **Commands over Wi-Fi.** The command path (`components/mg_cmd`) runs on
   the VM session while it is up, with the same command table as over
   Bluetooth: registration, `link.invoke`, results, the gadget's own requests
   (such as file uploads). Its control stream is the VM's Gadget API's (`POST
   /api/gadget/control`), as the ESP32's Home Link opens it; the phone's relay
   over Bluetooth carries the daemon's `/link-control`. Each of the gadget's
   streams names its service in every frame, its body and Reset included
   (`/api/gadget/...` the Gadget API, the rest the daemon). Bluetooth's device session then carries
   credentials only; when Wi-Fi goes, the phone carries the commands again.
   The VM's `node.unpaired` (or `link.unpaired`) event, on either session, is
   Muse's unpair: the gadget clears its setup as the ESP32 does, through Link
   setup's Forget, as `mg.clear` does (every saved network and the card's
   files go, the eyes show it isn't set up). It acts only for the owner the
   session served; one that comes while a confirmed Link setup session is open
   waits for the session's end, and a commit drops it. A session is the
   owner's it was opened for: one a try opened just before a re-setup
   committed never reaches the command path, and ends.
4. **Token refresh.** When `fetch_vms` refuses the access token, the gadget
   refreshes its pair, as the ESP32's `vm_api.c`: `POST
   {api_url_v2}/device_token/refresh` with `Authorization: Bearer
   hatch_refresh:<token>` (the part of the refresh token after its last `:`),
   `X-API-Version: 1.0.0`, and the body `{"device_id":"<node id>",
   "sdk_token":"<the SDK token>"}`, the node id the one saved with the setup.
   The new pair replaces the old one in one commit, unless the Muse app stored
   a newer pair meanwhile. At most one refresh a minute; 10 minutes after a
   refusal. While a Link setup session is open (from the press on the gadget
   that confirms it until it commits, ends or times out; a phone's hello
   alone holds nothing up) nothing asks Muse with the stored pair: the VM
   session starts no try (one already up stays), `fetch_vms` and the refresh
   wait (`wifi?` says `waiting`), a final 401 already on its way unpairs
   nothing, and the phone's device session stores no refreshed pair
   (`credentials_saved` 0: it sends it again). A re-setup's app revokes the
   old pair once it has minted the new one, so its refusal then is expected:
   the commit replaces the pair, and after a session that ends without one
   the next refused refresh unpairs as below. Outside a setup
   session, a 401 from the refresh endpoint is final, as on the ESP32
   (`vm_api.c` `revoked_if_401`): the gadget unpairs (only the refused pair: a
   newer one the Muse app stored meanwhile stays; every saved network and the
   card's files go), its
   eyes show it isn't set up, and `wifi?` says `@wifi muse: not set up:
   unpaired: the refresh token was refused for good (HTTP 401)`. A 403, a 5xx,
   a timeout or no answer keeps the pair, and `wifi refresh` never unpairs. A
   setup saved by an image that didn't keep the node id goes by the id its set
   names, and its refresh is kept on a 401 too: an image that offered another
   id at setup has tokens for that id, which this request doesn't name. Nor
   is such a setup unpaired at boot, as the ESP32 unpairs one without a saved
   id: it simply never unpairs on a 401. A refreshed pair
   the device session couldn't hand back to the phone (its credentials
   document over 2048 bytes, or a token byte outside printable ASCII) isn't
   stored.
5. **The home-network tunnel**, a port of the ESP32's `noise_tunnel.cpp` and
   `tunnel_netif.c`: once the VM answers the command path's registration with
   `registered`, a streaming `POST /api/gadget/tunnel` on the session carries
   IP packet batches both ways. The gadget's side is an lwIP interface
   (10.42.0.1/24, the VM 10.42.0.2, MTU 1280) with NAPT into the home network.
   A one-byte keepalive after 20 s idle; nothing in for 65 s marks the tunnel
   down, and it is reopened every 5 s (with a Reset of the old stream first)
   while the session lasts. What the VM sends on the stream before the
   registration and the open, or while it is down, is dropped, and only IPv4
   packets from 10.42.0.2 whose headers fit go into lwIP, with whole TCP, UDP
   or ICMP headers for those three and at least 8 bytes after the IP header
   for every packet (an ICMP error lwIP sends back, for a protocol the gadget
   doesn't take, a TTL or a reassembly run out, quotes the header and 8
   bytes), and no fragment (nothing on the gadget takes fragmented input,
   NAPT can't translate one past the first, and one held for reassembly
   would outlive an owner change). On the home network's side an lwIP input
   hook holds to the same floor, in every build, the tunnel's or not, every
   packet lwIP may read or quote: one to the gadget's own address (TCP, UDP
   and ICMP headers whole, as the ESP32's `tunnel_napt_guard.h` for NAPT's
   rewrite, which this lwIP does before it checks; 8 bytes after the IP header
   for any), and every whole packet or first fragment whatever its address,
   broadcast and multicast included (reassembly quotes a first fragment that
   times out, with no broadcast check); with the tunnel it also drops
   anything addressed to its subnet. The hook also drops, whatever its
   address, a packet whose IPv4 header isn't whole in its first buffer or
   claims a length the packet doesn't have: this lwIP walks a header's
   options before it checks either. And a UDP packet with fewer than 4 bytes
   after its IP header, a later fragment included: this lwIP reads the
   destination port of a UDP packet that isn't for it (DHCP is taken whatever
   its address) without checking the packet holds one. The SDK's lwIP is
   patched too
   (`tools/sdk_lwip_icmp_quote.patch`): its ICMP errors quote no more than the
   packet holds, so a short packet that got past the floor would have only its
   own bytes sent back. The tunnel is bound to the owner its
   session is for: once the owner changes (a re-setup, a Forget, an unpair or
   a revoked refresh token), nothing the former owner's VM sends goes into
   lwIP or out through NAPT (NAPT's forward is wrapped at link time; an
   inbound batch's owner check, made before each packet, and the packet's
   handoff into lwIP are one hold the change waits for: at most the packet in
   flight), nothing
   queued for the tunnel before the change goes on, and a reply NAPT hands
   the VM goes only on a flow the VM opened for the current owner (a TCP SYN,
   a UDP datagram from port 1024 up or an ICMP echo request from that port or
   id). A reply over the tunnel's MTU that may be fragmented goes to the VM
   in fragments, each later one only after its datagram's first went (only
   the first holds the port or id). `CONFIG_MG_HOME_TUNNEL` (on by default,
   as the ESP32's `HOMEHUB_TUNNEL`) builds the tunnel and turns on lwIP's IP
   forwarding and NAPT (`CONFIG_IP_FORWARD`, `CONFIG_IP_NAPT`); off, the image
   has neither, the VM session carries commands and chat only, and `wifi?`
   says the tunnel isn't in the build.
6. **Chat and voice notes** (`components/mg_chat`), as the ESP32's
   `muse_chat_session.cpp`: when no Muse app takes push-to-talk over Bluetooth
   and the VM session is up, a talk-key turn goes to the agent's chat as a
   voice note (`POST /chat/stream`, a WAV item, streamed while it's recorded);
   `chat <text>` sends a typed turn. A voice note holds 20 s: at 20 s the turn
   ends as if the key were let go, and the note goes. The reply comes on the
   long-lived `POST /chat/subscribe` stream and shows on the eyes at reading
   pace, a page at a time, each what the right eye shows whole (which text,
   as the other clients: the shared
   `protocols/test-vectors/reply-text-v1.json`, which the chat host test
   replays); a reply that comes before the turn's ack is held and shows once the
   ack names the turn, an ack that never comes ends the turn ("NO ANSWER"),
   and a subscription that drops mid-turn ends it too ("CAN'T REACH MUSE").
   An owner change drops what is left of a reply: the page on the eye (a
   prompt covering it or not, its reply already emptied or not), the pages
   not yet shown and an error the former owner's turn still owed, before
   the next owner's turn takes its place. A turn typed on the wired console
   is the owner's of the moment, as a voice note is.
7. **No update command.** A Muse Gadget updates over Bluetooth, from a phone
   that passed the token proof on a release build (docs/ota.md), as the
   ESP32's Muse Gadget builds do: no Muse command (`link.invoke`) installs
   firmware, and Link setup's `ota_url` never reaches this board (`wifi_ota`
   stays 0). Bench
   builds have one console word for it, `ota.url <url> [force]`
   (`components/mg_ota_wifi`): it downloads the update file (`.smp.bin`) from
   an `https://` or `http://` URL (a file on the LAN) and installs it through
   the same update engine and checks as Bluetooth: another board's file is
   refused before anything is written, a file not signed with the image's key
   is refused (docs/ota.md, Signing), an older or the running version is
   skipped unless `force`. The download has 5 minutes in all, its name
   lookups, connects, handshakes, redirects, response heads and body
   included: every read on its connections ends by then, however the server
   trickles its bytes. A release build answers the word as a bench build word
   and has none of the download.

### TLS roots

`components/mg_wifi/mg_wifi_ca.c` holds 32 roots, made by
`tools/gen_ca_bundle.py` from Mozilla's root store (any PEM extract of it,
such as curl's `cacert.pem`), picked by SHA-256 fingerprint so the output is
the same from any of them:

```sh
curl -o cacert.pem https://curl.se/ca/cacert.pem
tools/gen_ca_bundle.py cacert.pem > components/mg_wifi/mg_wifi_ca.c
```

Muse's API and the VM session trust DigiCert Global Root G2 only. Downloads
(`display.draw_url`, the bench build's `ota.url`) trust all 32: ISRG, DigiCert, Google Trust
Services, GlobalSign, Amazon, GoDaddy and Starfield, Sectigo (USERTrust,
COMODO), Microsoft and SSL.com. The image's Mbed TLS is the SDK's reduced
configuration plus SHA-384 and SHA-512
(`projects/aitoy/ap/config/bk7258_ap/mbedtls_user_config.h`), which
certificates signed with ecdsa-with-SHA384 need.

### Memory

Everything big is in PSRAM (`MG_PSRAM_BSS`): the session's buffers, the
command queues, the tunnel's packet slots, the chat's text. The AP's SRAM heap
is what the Wi-Fi MAC sends from. Two options, on by default in
`projects/aitoy/ap/Kconfig.projbuild`, keep it that way:

- `CONFIG_AIT1_LWIP_RX_PSRAM`: received frames (and what TCP holds of them)
  are copied into PSRAM; what lwIP sends stays in SRAM, and a received buffer
  sent out again is copied to SRAM first (`mg_wifi_lwip.c`).
- `CONFIG_AIT1_LWIP_CORE_INPUT`: lwIP input runs on the Wi-Fi driver task
  under the core lock instead of a message to the tcpip thread per frame; the
  driver task's own sends are queued, so it never waits on itself.
  `CONFIG_MG_HOME_TUNNEL` selects it: the tunnel's owner check then runs as
  each of its packets goes through lwIP, never on one a mailbox held across
  an owner change.

## Console words

| Word | Answer |
|---|---|
| `wifi?` | the state: `@wifi up "<ssid>" ip <ip> gw <gw> dns <dns> rssi <dBm> ch <n> up <s> s, drops <n>`, or `joining`, `waiting: ... next try in <s> s, last reason <code>`, `no network`, `off`; then the record (`@wifi record: network stored\|none (<n> saved), Muse endpoints stored\|default, Noise host <host>`), the VM session (`@wifi link: up on <host> (VM "<name>") ...`), the tunnel (`not in this build` without `CONFIG_MG_HOME_TUNNEL`), Muse's API (`@wifi muse: ...`) and the last token refresh (`@wifi token: ...`) |
| `wifi join <ssid> [password]` | automation builds: saves the network first among the saved ones and joins it (`"my net"` for a name with spaces); the password is never echoed or logged |
| `wifi known` | the saved networks, most recently joined first (names only) |
| `wifi forget [ssid]` | forgets one saved network, or all of them; the endpoints and the setup's VM stay |
| `wifi scan` | the networks around: one `@wifi scan <dBm> secure\|open "<ssid>"` line each |
| `wifi vm` | asks Muse for the account's VMs now (`@wifi muse: ...` on `wifi?`) |
| `wifi refresh` | refreshes the device token pair now (at most once a minute) |
| `wifi link [on\|off]` | the VM session's line; `off` stops it for this boot |
| `chat <text>` / `chat?` / `chat cancel` | a typed turn to the agent, the chat's state, cancel the turn |
| `ota.url <url> [force]` | bench builds: installs this board's update file from the URL over Wi-Fi (`@ota.url started`, then `@ota.url applied <version>: restarting`, `skipped`, `refused: <why>` or `failed: <why>`); a release build answers `a bench build word`. The word and its URL fit one console line, which is never shortened: about 128 characters on the UART shell (`ap_cmd` included), 200 on the USB console, 159 on the Nordic UART (a longer one is refused) |

Disconnect reasons are the SDK's `wifi_err_reason_t`: 257 no access point
found, 258 wrong password (WPA3), 15 four-way handshake timeout (a wrong WPA2
password), 260 DHCP timeout, 39 the gadget's own 30 s attempt timeout, 20 an
access point below the network's kind; 1-66 are 802.11 reason codes.

On a release build, the Nordic UART console takes only `mg`, `ota?` and
`wifi?` from a central that hasn't passed this connection's token proof, set
up or not, and answers `wifi?` there with the state alone (`@wifi up`); the
other `wifi` words wait for the proof. `chat` is a word of the wired console
only.

## Check it

Host tests (a C and C++ compiler, cJSON and Mbed TLS: `tools/host_deps.sh`
finds them, or uses the Beken SDK's copies when `BEKEN_SDK_ROOT` is set):

```sh
components/mg_wifi/host/run.sh        # the record, saved networks, kinds, HTTPS pieces,
                                      # the Noise XX vector, X25519 and AES-GCM, the session, the tunnel, token refresh
components/mg_chat/host/run.sh
components/mg_ota_wifi/host/run.sh    # ota.url's file into the update engine on a simulated flash
```

On the board:

1. Set the toy up in the Muse app with a network (or `wifi join` on an
   automation build). `wifi?`: `@wifi up`, an address, the RSSI; the eyes'
   status line shows the Wi-Fi fan.
2. Within a minute `wifi?` shows `@wifi link: up on hatch.metaaivm.com` and
   the tunnel `up`. Ask Muse to use one of the toy's commands with the phone's
   Bluetooth off: it answers over Wi-Fi.
3. Press the talk key with no Muse app connected: the note shows as sent, and
   the reply appears on the eyes.
4. Turn the access point off and on: `wifi?` shows `waiting`, then `up`
   again, and the VM session comes back by itself.

## Known limits

- One network joined at a time; no access-point mode, no WPA-Enterprise.
- The VM session's TLS has no session resumption: every reconnect is a full
  handshake.
- `display.draw_file` is built but not registered (`display.show_image`
  covers it), as on the ESP32 when both exist.
- A revoked refresh token unpairs the gadget: it needs a new setup in the
  Muse app. One set up before the node id was saved with its record isn't
  unpaired by a refused refresh, nor at boot (the ESP32 unpairs such a setup
  at boot): when Muse keeps refusing it, set it up again.
- NAPT keeps an idle UDP mapping 2 s after the last datagram (the SDK's lwIP
  fixes `IP_NAPT_TIMEOUT_MS_UDP`; the ESP32 raises it to 120 s): a UDP reply
  through the tunnel that comes later is lost.
- NAPT's mappings outlive a change of owner: the SDK's lwIP has no call
  that clears them (turning NAPT off and on again on the tunnel leaves its
  lists stale). The tunnel drops what they would carry instead (above), so
  what remains is lwIP holding a former owner's mapping until it ages out (a
  TCP mapping 30 minutes after its last packet, 20 s once both sides' FINs
  were acknowledged or when the connection never got its SYN-ACK, UDP and
  ICMP 2 s), each packet a home-network device sends on it keeping it alive
  and being dropped at the tunnel. NAPT keeps one mapping per VM-side port
  (per echo id for ICMP): when the new owner's VM opens a flow from the same
  port to the same device and port, that device's packets reach it, as any
  reply on that flow does.
