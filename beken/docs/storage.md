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

# AI Toy (AIT1) storage, NFC and USB

The board's SD NAND, faces and eye animations from it, the MFRC522 NFC
reader and the chip's own USB port, in `components/aitoy_storage`: the board
files (`ait_*.c`) and portable cores (`core/`: NDEF, the MFRC522 and
ISO/IEC 14443 A, USB mass storage, text helpers), host-checked. The USB
console starts early, in SAFE mode too; the SD card and NFC start with the
eyes.

## Hardware

| Part | Pins |
|---|---|
| SD NAND | CSNP1GCR01 (1 Gbit) on SDIO: SD_CLK **P14**, SD_CMD **P15**, SD_D0 **P16** (D1-D3 on P17-P19; the SDK's driver runs it one bit wide). Powered from LDO_3V3 (P52), the rail the eyes, NFC and motor share |
| NFC reader | NXP MFRC522, strapped for its UART interface (A1/A0 pulled low by R90/R91): **UART1, P0 TX, P1 RX**. NRST has only a pull-up (soft reset only); NFC_IRQ (P53), NFC_MX (P54) and NFC_DTRQ (P55) aren't used: the reader is polled. The antenna goes on the P2 U.FL connector |
| USB | the chip's USB_DP/USB_DM on the Type-C USB1 (5.1K CC pull-downs: a device port). USB2 is the CH340 on UART0, not used here. 5V_DET (**P51**) shows USB power on either port |

## SD NAND

The card is mounted with FatFs through the SDK's VFS at `/sd0`, so any
component can open `/sd0/...` paths. The mount runs on its own task 1.5 s
after the start: a missing card or one without a FAT filesystem is logged
and nothing waits for it. `sd format yes` makes a FAT16 or FAT32 filesystem
(by size) that a computer reads.

The SDK's SDIO code switches LDO_3V3 on and off as its own module, which
would take the eyes down with the card; the storage component holds its own
vote on the rail from the first card access and keeps it.

A component that reads or writes files on the card holds it
(`aitoy_sd_acquire("name")` / `aitoy_sd_release`), so the card is never
unmounted, formatted or lent to a USB host underneath it; the eyes player
does, and so do listings and status reads while they read. Unmount, format
and lend are refused while anyone holds the card, and from the moment one
starts nobody can take the card until it's done. While the USB host has the
card, `sd mount`, `sd umount` and `sd format` are refused (`@sd <word>
refused: the USB host has the card ...`); only giving it back
(`usb disk off`, an eject, USB power going) ends the loan.

The card is the owner's file store: every owner change wipes it, as the
ESP32 wipes the owner's data (Muse's unpair, a revoked refresh, Link
setup's unpair, `mg.clear`, and every committed setup for another owner,
the first one included: faces put on the card before the gadget is set up
are cleared when it is, so load them after setup). The S1 reset and the
app's clear wipe it whether or not the gadget is set up. A record in flash
(usr_config sector 14) names whose set the card's files belong to, and the
settings record carries whose settings it holds, written with them: a hash
of the set's K (which Link setup derives from the setup's access token and
node id), or no one, or a reset. At boot and after every change of the set,
the setup compares both with the set that stands: settings of another owner
go back to their defaults at once, recorded as the set's, and a card of
another owner is the storage's to wipe (`aitoy_storage_forget_owner()`,
which returns at once). A setup whose K is another is another owner's; one
that repeats the stored K (the same access token for the same node) keeps
the card and the settings. The S1 reset and the app's clear record their
unpair's mark as a reset's first, and a reset as both owners before the
mark is cleared, or are refused, so the card and the settings go after
them even with no set; one held while an unpair is under way makes it a
reset's. It decides from what stands, so a restart at any step just runs
it again, and a setup that fails or an old set a commit couldn't replace
leaves the owner's data as it was. A blank record, or one that isn't whole
(an image that never ran on this unit), names no one: the first boot of
this image formats the card and resets the settings once. While the set or
the record can't be read nothing more is decided or written: the storage
holds the card at once (nobody uses it, a loan ends), and the setup tries
again every second until it reads, loading the set again when the boot
couldn't.

The timing is the ESP32's: a setup's commit knows its new owner, so the
former owner's settings go back to their defaults, and the storage holds
the card, before the commit returns and Link setup sends `auth_ok`.
Whatever the new owner's phone writes from then on stays (the clock
offset, the volume, the settings): a settings write is stored with its
owner, so no later check or restart resets it, and nobody writes the card
until its check has formatted it. If the defaults' own write didn't take,
the new owner's next write stores the settings as theirs; a restart before
that loads the former owner's copy and resets it again. A first setup
wipes only at its commit, so one that fails keeps what was set by hand.

The settings are two copies (usr_config sectors 2 and 3), the newer valid
one loaded. A change (the volume, the protocol's settings, the clock) is
applied at once and stored from the mg worker a few seconds later, a burst
of changes as one write (a change to the value already there writes
nothing), and at once before a planned restart or a power-off. On a gadget
that isn't set up, where any central may set them, a central's settings
are applied live and never stored. When either copy's read fails at a
boot, the settings are unknown, as an owner record that can't be read is:
the defaults stand in until a retry, every second, reads both copies, the
other copy is never taken for them, and nothing writes, resets or records
an owner over either copy. A change made meanwhile (the volume, the clock
offset, a protocol setting) is applied live, kept through retries that
still can't read, and undone when the copies read again, which loads the
newer stored one (the motion axis map with it). The S1 reset and the app's
clear are refused meanwhile, before anything is written: each records its
reset in the settings (before its unpair's mark is cleared), so that
whatever copy loads later is reset, and it can't be recorded over a copy
that may be the newest. The eyes show "Reset not done" for the S1 reset,
and the app's sealed clear is answered as failed; both work once the
copies read. Once its mark is written, an S1 reset or the app's clear
always finishes, as every unpair does ([wifi.md](wifi.md)): a step that
doesn't take (the networks, the set, an owner record) is done again after
a wait that doubles from a second up to a minute, the set proving nothing
and the card held meanwhile (nobody uses it, and its owner isn't recorded,
until the unpair is done), and a restart finishes it at boot. One refused
before its mark changes nothing, the owner records included; after the
mark, nothing is put back, and the owners are recorded last, after the
networks and the set, so a fault in their records never keeps those.

Every change of the set tells the storage first, before anything that can
fail, whatever an earlier try left pending, and the storage settles a check
only for the generation of the set it read: a change after that holds the
card again for a check of its own, told or not. The SD task checks the
record against the set right before it acts, at its start and whenever
told. Settled as the same owner, a mount the check put off (the first, or
after it ended a loan) is done, and one that fails keeps the card held and
is tried again (12 times at most); a deliberate `sd umount` stays. A loan
is decided in the same hold of the storage's lock as the card's hold, so
none starts once a change is known. Another owner's card: the card's face leaves the
eyes, a loan to the USB host ends (the host sees the disk's medium go), the
card is formatted (`@sd the former owner's files are gone`) and the set is
recorded as its owner. While whose card it is can't be read the eyes and a
loan let go of it too, and nothing more is done. Until the owner is settled
nobody takes the card or lends it; it's tried again every 5 s: while the
owner can't be read, as long as it takes; while something still holds it,
no card answers, or a format or the record failed, 12 times at most, and
then the card stays unused until a restart. A change
that lands while the storage starts is taken before its first mount; a
restart before the format leaves the card another owner's, so the next boot
formats it before it first mounts it (`@sd the card isn't known to be this
owner's: its owner is settled first`). The format makes a new, empty
filesystem; it doesn't scrub the blocks the old files used.

## A storage fault

An unpair or reset finishes once the saved networks, the setup and the Muse
endpoints read back clean, even when it can't rewrite its own mark's second
copy (usr_config sector 12) or, on a reset, the settings (sectors 2 and 3)
or the card's owner record (sector 14): the second copy is erased or zeroed
at the end, and the owner check resets the settings and the card later, as
for any owner change. The flash then has a fault a setup would need, so the
eyes show "Storage fault" when the not-set-up face comes back, `mg` ends
with "storage fault: can't be set up", and no setup commits until a
restart, which tries the flash again. A setup commit whose journal can't
write a copy or its header (sectors 11-13) sets the same fault, so a sector
still bad after a restart shows "Storage fault" again.

When a restart doesn't clear it, erase the setup region over the cable:
with BKFIL on the `USB TO UART` port (press RST when it waits), erase the
two ranges below, or write a file of `0xFF` bytes of each length at its
address (`python3 -c "open('ff.bin','wb').write(b'\xff'*0x8000)"`, the first
`0x2000` bytes of it for the shorter range). `tools/bkflash.py` only reads.

| usr_config sectors | address | length | holds |
|---|---|---|---|
| 0-1 | `0x7B4000` | `0x2000` | the setup (two slots) |
| 7-14 | `0x7BB000` | `0x8000` | the saved networks and endpoints, the device token's expiry, a commit's journal and an unpair's mark, the card's owner record |

That leaves the settings, the SDK token, the boot count and the update
record (sectors 2-6). If the fault was a reset's settings, erase sectors 2
and 3 too (`0x7B6000`, `0x2000`). The addresses are the build's partition
table (`usr_config` at `0x7B4000`, `0xF000` long, in
`projects/aitoy/build/bk7258/aitoy_release/partitions/partitions_gen.h`);
check them there after a partition change. A sector that still doesn't
erase is worn, and the board can't be set up.

## Faces and eye animations from the card

`eyes play <file>` (or the Muse command `eyes.play`) shows a file from the
card on both eyes while the face rests. The UI keeps the panels
(`aitoy_ui_set_face_source`, docs/ui.md): while the face rests (idle, or
connecting with no phone linked) with nothing over it, the UI asks the player
for each eye's picture and draws the status line, the mic dot and the camera
indicator over it. Every other face
(listening, prompts, captions, hold rings, a bounce, a closed face) is the
drawn one, and the card's face comes back when the face rests again.

| Format | |
|---|---|
| `.avi` | MJPEG video through the SDK's AVI player (hardware JPEG decoder, then DMA2D to RGB565). **320x160**: the left half on the left eye; **160x160**: the same picture on both eyes. Frames up to 100 KB. It loops unless `once` (or `"loop": false`) |
| `.rgb`, `.rgb565` | a still: raw RGB565, high byte first; 160x160 (51200 bytes, both eyes) or 320x160 (102400 bytes) |

Before the SDK's AVI library parses a file at all, its RIFF chunks are
walked the way the library walks them, every step checked
(`core/ait_avi.c`): the library's own walk takes chunk lengths as they come,
so one that wraps its 32-bit offset (0xfffffff8 inside `hdrl`) loops for
good and one past the end (0x7ffffff8) reads past its buffer; it also steps
by each chunk's raw length where RIFF pads an odd one to even, so the two
walks would part there. Every chunk length is even, and every chunk lies
within the file and within the `LIST` around it; `hdrl` comes first (64 KB at most) and ends at a chunk's end, with
`avih`, `strh` and `strf` as long as the library reads them; then one
`movi`, and `idx1` only after it, at most 256 KB (16,384 entries: 18
minutes at 15 fps; the library reads the index whole and sizes a table of
40 bytes per frame in 32 bits, which a longer index could wrap). A file
that fails isn't opened. `eyes?`
names the file playing only while its owner is still the gadget's.

Before the player opens an AVI, its header and index are checked: MJPEG,
one of the two sizes, a frame rate, and every frame up to 100 KB (the
player's buffer). The player shows the next frame in place of an empty one,
so an empty frame can't be the last or follow another. Every frame is
checked before the hardware decodes it: a JPEG (SOI) whose header segments
follow one another whole inside the frame, with exactly one baseline frame
header (SOF0) before its scan, three components and the AVI's own size. The
decoder also writes the frame's tables into fixed register windows and
reads quantization tables 0 and 1 whatever the components use, so the frame
defines, before its scan, the four Huffman tables (DC and AC, ids 0 and 1,
at most 12 DC and 162 AC codes, as a baseline JPEG has) and 8-bit
quantization tables 0 and 1, and no others. A frame that defines table 0
alone, with every component on it (ffmpeg's MJPEG writes one table unless
told otherwise), gets table 1 as a copy of table 0, written into the
player's frame buffer before the decode (a 69-byte segment; a frame without
room for it in the 100 KB buffer is refused), and decodes as any decoder
reads it. The decoder reads up to 2048 bytes past a frame (the pinned SDK
programs its read length as the frame's plus 2048): the buffer carries them
too, zeroed after each frame. A file that fails, or whose first frame fails, is refused (`not
an AVI the player opens`) without being decoded; a later frame that fails
is skipped, never decoded (the `@eyes stopped` line counts it among its
errors). The first frame goes through the same check: the player is set up
on the SDK's buffers and decode steps rather than by its open, which would
decode that frame unchecked.

One file plays at a time, whoever asks. A stop puts the drawn eyes back at
once and waits up to 2 s for an animation to end; until it has, `eyes play`
and `eyes.play` answer busy, and an animation that ends late never clears a
face shown since. A Home Link picture ([linkcmds.md](linkcmds.md)) stops the
file and goes up in one step, so no play starts in between, and each clears
only its own face.

The decoder works one frame ahead of the UI and only when the UI took the
last frame, so nothing decodes while the drawn face is up. Making files on a
computer (plain ffmpeg; `-force_duplicated_matrix 1` writes table 1 itself,
so nothing is added at playback):

    ffmpeg -i eyes.mp4 -vf scale=320:160 -r 15 -an -c:v mjpeg -q:v 5 eyes.avi
    ffmpeg -i face.png -vf scale=320:160 -f rawvideo -pix_fmt rgb565be face.rgb

## NFC

**Probe.** At the start the reader is looked for at 9600 baud (its speed
after power-up) and at 115200, then soft-reset, moved to 115200 and checked
with a scratch register. With no answer, UART1 is released and NFC stays off
(`nfc probe` tries again). The reader answers without an antenna, but cards
then don't. The SDK's `bk_nfc` driver isn't used: it switches LDO_3V3 off
between polls (the eyes' rail) and a read that times out returns stale data.

**Reading a card.** Every 300 ms the field comes on for one look (5 ms to
power the card, then WUPA, anticollision and select through the cascade
levels) and goes off again. A card that stays on the reader is reported once
when it arrives and once when it has been gone 700 ms; a different card
replaces it. Nothing is ever written to a card.

- **Type 2** (MIFARE Ultralight, NTAG21x: most stickers, cards and figure
  tags): the capability container, then the NDEF TLV, up to 512 bytes.
- **MIFARE Classic 1K/4K/Mini**: the NFC Forum's public NDEF key
  (D3F7D3F7D3F7) from sector 1 on; no other key is tried.
- **ISO 14443-4** (DESFire, a phone, Type 4): the UID only.

NDEF records decode to text: Text (with its language), URI (prefix
expanded), MIME and external types whose payload reads as text (else hex);
three records are kept. A card's text is cleaned before it goes anywhere:
control characters are dropped, a tab becomes a space, bytes that aren't
UTF-8 become `?`, and the language code is printable ASCII.

**On a tap** the eyes bounce and show the card's first text record (else
`Card` and the UID's last four hex digits) for 2.5 s (`nfc eyes 0` turns
that off). Muse reads the last card with `nfc.last`, only the owner it was
read under: an owner change forgets it, and a read an owner change lands
during is dropped, with no eyes. A tap's log line and eyes, and the log line
when the card leaves, go out before any owner change lands, never after it.

## USB

USB comes up the first time USB power shows on 5V_DET and stays up: a
full-speed composite device on the SDK's CherryUSB stack, VID:PID
**0000:0000** in a release build (the SDK's own default descriptor IDs) and
**1209:0001** in a bench build (pid.codes' test pair), product string
`MuseGadget-AIT1-XXXXXX` and the Bluetooth identity address as its serial
number. Hosts take the console and the disk by their interface classes
(CDC-ACM, mass storage), whatever the IDs.

- **Serial console** (CDC-ACM: `/dev/ttyACM*` on Linux,
  `/dev/cu.usbmodem<serial>` on a Mac). Each line runs as a UART shell word,
  so every console word works, and the AP's log (INFO and up) comes back on
  it. Output waits until the host opens the port; the newest 4 KB is kept
  meanwhile. Typed characters echo (`usb echo 0` for scripts).
- **1200 baud:** a host that sets 1200 baud restarts the chip 0.2 s later;
  the BootROM's UART download window opens at that reset (the chip has no USB
  download mode). It never cuts work: while an update is under way (from the
  moment it takes the update engine, at a Bluetooth upload's first chunk or
  as a bench build's `ota.url` starts, until it ends or its restart), the
  mic records (from the talk key's touch-down, or the app's capture) or the
  camera is live, the touch is refused, not kept (`@usb
  1200 baud: an update is under way: not now`, `... the mic or the camera is
  live: not now`, `... an update, a recording or a capture is under way: not
  now`), and it is checked again right before the restart. Once the restart
  is decided, no update, recording or capture starts before the reset. Set
  1200 baud again afterwards.
- **USB disk** (mass storage, Bulk-Only Transport with the SCSI commands
  hosts use): `usb disk on` unmounts the card here and lends it to the host
  as a removable disk; refused while anything holds the card. It ends when
  the host ejects it, on `usb disk off`, or 2 s after USB power goes, and the
  card mounts here again. One loan or return runs at a time, whole: a new
  loan never overtakes a return. A loan that doesn't answer in 10 s is given
  back; a return that meets another card request tries again for 15 s, and
  `usb disk off` gives back a card that is still lent whatever `usb?` says.
  While it isn't lent, the disk reports no medium. The host's flush
  (SYNCHRONIZE CACHE) ends any write the card's driver holds open, and fails
  as a write fault when that doesn't take.
  The SDK's own USB disk class isn't used: it mounts the card's filesystem
  itself at every USB reset, under a host writing the same blocks.

## The owner's data

The files on the card and the NFC cards' contents are the owner's. In a
release build they go only to a wired console (UART, USB) or a caller that
proved it holds the gadget's key:

- A Nordic UART line (any Bluetooth central) reaches the storage words only
  on a connection that passed the token proof (a gadget that isn't set up
  has no proof to pass): before it, the console takes only `mg`, `ota?` and
  `wifi?` and answers anything else `@? <word>: proof required`.
- The Muse commands `storage.list`, `eyes.play` and `nfc.last` answer only a
  proven central, the gadget's own Wi-Fi session or the console's `cmd`
  word; anyone else gets an error saying they need the token proof.
- Console replies, `cmd` results and the storage log lines (a tapped card's
  UID and records, the playing file's name) are log lines, and on a gadget
  that isn't set up and saves no Wi-Fi network (a Wi-Fi record not loaded
  counts as one) the Nordic UART's log mirror reaches any central. So on a gadget that isn't set up, while a central is
  connected, the log names no card and no file
  (`@nfc card <type> (its UID and records stay off the log ...)`, `a file on
  the card`), and the words and `cmd` calls above answer a wired console
  `@<word>: not while a Bluetooth central is connected to a gadget that isn't
  set up`. On a set-up gadget, or one that saves a Wi-Fi network, the mirror
  waits for the proof, and the wired consoles always see everything.

On a wired console and from Muse, status (`sd?`, `eyes?`, `usb?`,
`storage.info`) and the rest stay open. Bench builds (`tools/build.sh
--bench`) open everything to every caller.

## Console words

On the UART shell (`ap_cmd <word>`), the Nordic UART line console and the USB
console. Replies are log lines starting with `@sd`, `@eyes`, `@nfc`, `@usb`.
In a release build the Nordic UART takes them only from a central that
passed this connection's token proof (above). A Nordic UART line runs on the
storage component's command task, after the Muse commands queued before it,
so the Bluetooth worker never waits on the card (a full queue answers
`@<word>: busy, try again`), and not at all once the gadget's owner changed
since it came (a re-setup, a Forget, an unpair: `@<word>: the gadget's owner
changed since this line came: refused`). What it starts on another task
starts only while that owner holds: an `sd format`, `mount` or `umount` and
a `usb disk on` loan are checked as the SD task is handed them and again as
it starts them, however long they waited (the boot's first mount, an earlier
request), and an `eyes play` as it takes the card.
`sd ls` checks at every name that the log may still carry it, and once the
names stop its summary goes without the path.

| Word | What |
|---|---|
| `sd?`, `sd` | state, filesystem, size, free space, card size |
| `sd ls [dir]` | a directory (40 entries shown) |
| `sd format yes` | a new FAT filesystem: everything on the card is lost |
| `sd mount`, `sd umount` | mount or unmount the card |
| `eyes?` | what the eyes show from the card |
| `eyes play <file> [once]`, `eyes stop` | show a file from the card; back to the drawn eyes |
| `nfc?` | reader state, counters, the last card |
| `nfc scan` | a look now, printing the card even if it's known |
| `nfc poll <ms>\|off`, `nfc probe`, `nfc eyes 0\|1` | the poll period (100 ms minimum); look for the reader again; the eyes' reaction to a tap |
| `usb?` | USB power, the console, the disk |
| `usb disk on\|off`, `usb echo 0\|1` | lend the card to the USB host or take it back (anything but `on` or `off` gets the usage line); the console's echo |

## Muse commands

Registered with the device session's command table (`components/mg_cmd`).
Each call runs on the storage component's own task (four queued at most; a
full queue answers `busy`). A call still queued when the gadget's owner
changes (a new setup, a Forget, an unpair) doesn't run: it answers `the
gadget's owner changed`, and an `eyes.play` whose owner changed while the
last animation stopped answers the same. `cmd <name> [json]` on a console
runs one on the device (over the Nordic UART, a release build runs `cmd`
only for a central that passed the token proof, and the call ends with the
owner it came under). A `path` or `file` longer than the card's paths take is refused
(`invalid_params`), never cut to a shorter one; names that aren't UTF-8 (a
computer's code page) come out with U+FFFD in their place.

| Command | Params | Payload |
|---|---|---|
| `storage.info` | | `{"state":"mounted","mounted":true,"fs":"FAT16","total_bytes":N,"free_bytes":N,"card_bytes":N,"usb_disk":false}` |
| `storage.list` | `path` (string, optional) | `{"path":"/sd0/faces","entries":[{"name":"fox.avi","dir":false,"size":N}],"count":N,"truncated":false}`: `count` is every entry, `entries` those that fit (40 at most, within the result's 3 KB), `truncated` when some were left out |
| `eyes.play` | `file` (string), `loop` (boolean, optional, default true) | `{"status":"started","file":"/sd0/faces/fox.avi","loop":true}` |
| `eyes.stop` | | `{"status":"stopped"}`, or the error `the animation is still stopping` |
| `nfc.last` | | `{"reader":"ready","present":true,"seq":3,"card":{"uid":"04A1B2C3D4E5F6","type":"type2","atqa":"4400","sak":"00","age_ms":N,"ndef":"ok","records":[{"kind":"text","type":"T","lang":"en","value":"Fox","truncated":false}]}}`; `card` is null before the first tap |

## Check it

- **Host:** `components/aitoy_storage/host/run.sh` (plain `cc`, `CC=` to
  change; outputs in a temporary directory it removes; ASan/UBSan where they
  run, else it says they were skipped): NDEF decoding (UTF-8 and UTF-16 text,
  URIs, MIME, external and binary records, malformed ones, a stranger's
  control characters and bad UTF-8), the reader path against a model of the
  MFRC522 and cards in its field (Type 2, Classic, 4-, 7- and 10-byte UIDs,
  collisions), USB mass storage against a RAM disk read in whole 64-byte
  packets (a 64-byte packet where the CBW goes, data out that isn't whole
  packets), the console line and JSON helpers, the frame check before a
  hardware decode (a second, larger SOF0, one hidden behind a second SOI or a
  fill byte, a cut frame, Huffman tables past 12 DC or 162 AC codes,
  quantization tables other than 8-bit 0 and 1, a missing table; table 1
  supplied as table 0's copy only within the buffer, the frame then passing,
  nothing written otherwise), the SD
  task's request slot (`ait_sd.c` on a host thread: a Nordic UART line's
  request admitted before an owner change never runs after it, a wired
  console's does) and the card's owner (nobody takes or lends the card once a
  change is queued; formatted once a holder or a loan lets go, or once a
  silent card answers; a call with no change formats nothing; a boot with
  another owner's card, or one where a change lands while the storage starts,
  formats the card before it first mounts it, a record that won't take keeps
  it nobody's, tried again without another format a bounded number of times,
  and an owner that can't be read keeps it unused and unformatted, its loan
  ended, tried again until it reads), the last NFC card across an owner
  change (never handed to the next owner, told of the change yet or not,
  nor a read the change landed during, nor its log line or eyes after it),
  and the UI's face hook on aitoy_ui's own scene code (the face rests with
  no phone linked, and the mic dot and the camera indicator still draw over
  a card's picture).
- **Board:** the boot log shows `@sd mounted FAT<n> at /sd0: ...` (or `no
  card` / `no FAT filesystem`), `@nfc MFRC522 v2.0 (0x92) on UART1 at 115200
  baud, ...` (or `@nfc absent: ...`) and, with USB power, `@usb up: serial
  console + disk (0000:0000), ...` (`1209:0001` on a bench build). `eyes play faces/eyes.avi` plays on the
  eyes; holding S2 brings the drawn listening eyes and the mic dot. A tag
  tapped on the reader logs `@nfc card <uid> ...` and the eyes show its text.
