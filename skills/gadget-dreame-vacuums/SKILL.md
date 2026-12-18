---
name: gadget-dreame-vacuums
description: >-
  Cloud only: needs internet access and the user's Dreamehome account; does not use Muse Home Link or the local
  network. Read and control a Dreame robot vacuum through the Dreamehome cloud — state, battery, error, cleaning
  stats, start/pause/return-to-dock, suction and mop water levels, cleaning mode, and room-by-room cleaning.
  Dreamehome vacuums (L40 / X50 class) have no local API.
---

# Dreame Robot Vacuums

Use this skill when the user asks to check or control a Dreame robot vacuum connected to their Dreamehome
account — for example reading state, battery, or cleaning progress, starting or pausing a clean, sending it back
to the dock, changing suction or mop settings, or cleaning specific rooms. This is for Dreamehome-account
vacuums only; Dreame vacuums bound to a Xiaomi/Mi Home account use a different cloud and are not covered here.

Control runs through `dreame_vacuum.py`, a standalone Python 3 client (standard library only) that speaks the
Dreamehome cloud protocol and prints one JSON object per command. It is published separately at
https://github.com/Brandawg93/dreame-vacuum-client. If the client is not installed yet, walk the user
through the Setup section below before offering any operation; do not improvise a different install.

## Setup

1. Install the pinned client: clone https://github.com/Brandawg93/dreame-vacuum-client and check out
   commit `5dbb8badfeee517431e79576855b5f17e109e068`, then verify `dreame_vacuum.py` has SHA-256
   `4efe83a4e140e1294a10aabf9e8afcf7dc4d5ed4c5ddcb8c29d61809c8af1ad3`; if the checkout or the hash check
   fails, stop and install nothing. Install it on the machine that runs Muse for the home — a Linux Home Link,
   or another always-on Linux host the user approves for storing the account credentials — at a stable
   absolute path such as `/home/<user>/bin/dreame_vacuum.py`, and make it executable. Commands run with a
   fixed PATH (`/usr/local/bin`, `/usr/bin`, `/bin` and the sbin directories), so always invoke the client by
   its absolute path.

2. Account and credentials: create a second Dreame account, share the vacuum to it from the main account,
   and accept the share (see Prerequisites for why, and for the Google/Apple password caveat). On the host,
   run `umask 077`, create `~/.config/dreame-vacuum/` (mode 0700), and write
   `~/.config/dreame-vacuum/config.json` with mode 0600 *before* putting the password in it. The config
   holds `username`, `password`, `region`, `country`, and `lang`. Session tokens cache next to it as
   `token.json`, also mode 0600.

3. Verify: run `login-check`, `devices`, `status`, and `rooms` by absolute path. Confirm the exact model
   string before offering any control, and the room list before offering room cleaning (a vacuum with no
   saved map yet can still be started, paused, docked and set), and do the per-model mode-encoding check under
   Limits before the first mode write on a new model.

## Identify the Device

Exact model identification is mandatory before offering any operation. Dreame capabilities vary by model and
firmware, so never infer a capability from the Dreame name alone.

1. Run `dreame_vacuum.py devices` to list the devices bound to the account, with each device's model string
   (for example `dreame.vacuum.r2492j` for the L40 Ultra, `dreame.vacuum.r5025b` for the L40 Ultra Gen 2),
   name, and device ID (`did`).

2. Find the vacuum the user means (if more than one could match, ask which) and record its exact model string.
   Add its `"did"` to the config, even when the account holds only one vacuum: without one, the client picks
   the account's only vacuum — or, when no device is listed as a vacuum, its only device — afresh on
   every command, so a change to the account between consent and the command could point it at another device.
   If the account holds several vacuums, give each its own config file (the same account fields plus its
   `"did"`) and pass that file with `--config <path>` on every command for that vacuum, so a request for one
   vacuum can't be pointed at another by a change made for a different request; the client refuses to guess.

3. Only offer the operations in this skill: status, start/pause/dock/stop, suction, water, cleaning mode, and
   room cleaning. If a property read comes back empty for the user's model (for example no cleaning progress),
   report it as unavailable for that model rather than as zero.

## Cloud-Only Verdict

Dreamehome vacuums have no local API. This skill does not use Muse Home Link or the local network. Every read
and every control call goes through the Dreame cloud over the internet, using the user's Dreamehome account. No
internet means no status and no control — say so plainly rather than implying a local fallback exists. Commands
also fail when the vacuum itself is offline or the cloud does not get an acknowledgement from it; report that
as-is instead of retrying blindly.

## Prerequisites

- The user's Dreamehome account username and password, stored only in the config file on the host that
  runs the client (`~/.config/dreame-vacuum/config.json`, mode 600). Session tokens are cached next to it, also mode 600.
  Credentials and tokens are never pasted into chat, never logged, and sent only to the Dreame cloud API
  through the client.

- Use a second Dreame account with the vacuum shared to it, not the account signed in on the user's phone.
  Automation logins can invalidate the phone app's session; a shared second account avoids kicking the user
  out of their own app. See the client repo's README for the setup steps.

- If the account was created with Google or Apple sign-in, it has no Dreame password until the user sets one
  in the Dreamehome app (Settings > Account & Security > Password). Password login is required; email-code
  login reaches a separate identity and the shared vacuum will not appear. If sign-in fails for that reason,
  give the user that step instead of improvising around it.

- Region: the config carries `region` (`us`, `eu`, or `cn`), `country`, and `lang`. Accounts whose home
  region is one Tasshack lists beyond those three (`ru`, `sg`, `kr`, `by`) are not supported yet. Device
  APIs must use the account's home region; the login response reports it and the client adopts it, so a
  wrong starting region self-corrects after the first successful login, within the supported
  `us`/`eu`/`cn` set.

- Room cleaning needs a saved map with named rooms, created in the Dreamehome app (run a full clean or
  mapping run first). On models whose saved map is encrypted, reading room names additionally needs the
  per-model `map_iv` config value; without it, rooms can still be cleaned by numeric segment ID if the user
  knows them. The client says which case applies.

## Workflow

1. Identify the device: run `devices`, confirm the exact model, and use the config (`--config`) for the
   vacuum the user means.

2. Read state first, before any write: `status` returns state, task status, battery, charging, error,
   cleaning time/area, suction, water, cleaning mode, and progress where the model reports them. On
   self-wash-base models (status detects them by property 4/25 alone) it returns `self_wash_base: true`,
   `water: null`, and `water_unverified: true`, because the 4/5 water read there is not the setting that
   governs the mop — report the water level as unverified on those models, not as a level, and on a model
   known to have a self-wash base (the L40/X40/X50 class) do so even when a status read without 4/25 shows
   one. Report unknown state or error codes numerically, exactly as returned — never guess a meaning.

3. Confirm the requested operation is allowed: writes are start, pause, dock, stop, suction level
   (quiet/standard/strong/turbo), mop water level (low/medium/high; the client refuses this write on
   self-wash-base models, detected via property 4/25, where it is unverified — see Limits; `clean-rooms
   --water` is refused there too, and without `--water` a room clean reuses the current water value rather
   than defaulting to medium — on self-wash-base models that value is the current wetness bucket
   (property 2/8), and a room clean likewise reuses the current suction rather than defaulting to
   standard, refusing when either current level cannot be read), cleaning mode
   (sweep/mop/sweep-mop/mop-after-sweep/customized), and room cleaning. For room cleaning, run `rooms`
   first, confirm the room *and its numeric segment ID* with the user, and pass the numeric ID to
   `clean-rooms`; do not pass cloud-returned room names on the command line, since names can collide
   (two bathrooms) or change.

4. Get clear consent for the change itself. A state question ("is it running?", "what's the battery at?") is
   never permission to start, move, or reconfigure the vacuum. A rejected or cancelled prompt is not
   authorization — stop there.

5. Send the single requested change. If the vacuum is already in the requested state or at the requested
   setting, treat that as success and send nothing. After a mode change that came back `partial`, a status
   showing the requested mode is not that check (it reads 4/23 alone): report the mixed state and ask.

6. Never resend a movement command automatically. The client sends each command exactly once. If a call fails
   or the result is unclear, report what happened and let the user decide the next step. Repeated password
   logins are rate-limited by Dreame and can lock the account, so do not loop on login failures either.

## Verify the Result

After any write, the client re-reads status and includes it as `status_after`. Report that verified state, not
just that a command was sent. Cloud state lags: a vacuum told to start may still report charging for a few
seconds, and one told to dock reports returning before it reports charging. For start and dock especially,
wait a few seconds and run `status` once more before reporting the outcome; the immediate `status_after`
can predate the cloud catching up. If the read-back fails, the client
reports the change as unconfirmed (`status_after: null` with a `verify_error`) — pass that on plainly rather
than trusting the command result alone. A mode change is a sequence of writes; if a later write fails, the
client exits non-zero with `ok: false`, `partial: true`, the `completed_writes` and `failed_write`, and a
re-read `status_after` — report that mixed state plainly and do not retry the mode write without the user's
go-ahead. If the current mode property (4/23) cannot be read at all, the client refuses the mode write
before sending anything, rather than risk zeroing its packed mop-wash and humidity bytes. For a read-only
request, report exactly what the cloud returned, including numeric codes for anything unrecognized.

## Limits

- Cloud only: no internet means no status and no control. There is no local or Home Link path for these
  vacuums.

- The Dreamehome cloud API is unofficial and reverse-engineered. It can change or break without notice; if
  calls start failing, say so rather than guessing at a fix.

- No live maps and no map rendering in this skill. The saved map is fetched only to enumerate rooms (segment
  IDs and names) for room cleaning. No map editing, no-go zones, schedules, firmware updates, device removal,
  or account changes.

- Room names come from the saved map. If the map is encrypted and no `map_iv` is configured for the model,
  room listing by name is unavailable; cleaning by numeric segment ID still works.

- Status is polled on demand. There is no push channel in this skill, so state can be seconds stale; say
  "as of the last check" when it matters.

- Dreamehome accounts only. A vacuum bound to a Xiaomi/Mi Home account will not appear in the device list and
  cannot be controlled through this skill.

- Cleaning-mode encoding is verified on one model only: dreame.vacuum.r5025b (L40 Ultra Gen 2), where mode
  property 4/23 reads 0=sweep-mop, 1=mop, 2=sweep, 3=mop-after-sweep, companion property 2/6 reads
  1=sweep, 2=mop, 3=sweep-mop, 4=mop-after-sweep, and 4/26=1 selects per-room customized settings. This
  matches Tasshack's enum (0=sweep, 1=mop, 2=sweep-mop, 3=mop-after-sweep) once its mop-pad-lifting swap
  of raw 0 and 2 is accounted for. On self-wash-base models, 4/23 also packs the mop-wash area/time
  (byte 1) and mop humidity (byte 2); the client reads 4/23 first and preserves those bytes on mode
  writes, and refuses the write entirely (zero writes sent) when 4/23 cannot be read. The encoding may
  still vary by model or firmware. On any other model, verify before
  trusting mode writes: set a mode in the Dreamehome app, read `status`, and confirm the reported mode
  matches the app; repeat for vacuum-only at minimum. If it does not match, do not use mode writes on that
  model — report the mismatch with the model string instead of guessing a corrected table.

- Mop water writes are refused on self-wash-base models (the L40/X40/X50 class, including
  dreame.vacuum.r5025b): Tasshack never writes property 4/5 on those models — mop water there goes through the
  wetness level (Tasshack: property 28/1, or 4/105 on some models) or the humidity byte of 4/23 — so a 4/5
  write is unverified and the client refuses it rather than report a false success. Detection is by property
  4/25 (SELF_WASH_BASE_STATUS), which only self-wash-base models report, so unlisted self-wash models are
  covered too; a known-model list is kept as belt-and-braces. The same refusal applies to `clean-rooms
  --water`; without `--water`, a room clean on a self-wash base takes its per-room water value from the
  wetness bucket (property 2/8, a 1-3 level tracking the app's Mop Wetness slider; the client's own finding,
  verified only on r5025b, where raw 4/5 did not track the slider at all — on a self-wash model that doesn't
  report 2/8, every room clean is refused, with no `--water` override, so tell the user room cleaning isn't
  available on that model yet rather than retrying), on other models it reuses the vacuum's current raw 4/5
  value, and in both cases it refuses rather than defaulting to medium when the current value cannot be read.
  Suction follows the same rule: without `--suction`, a room clean reuses the current suction and refuses
  rather than defaulting to standard when it cannot be read. On self-wash-base models the water read is
  reported as unverified (`water: null`, `water_unverified: true`) instead of as a trusted level.

## Sources

- [Tasshack/dreame-vacuum](https://github.com/Tasshack/dreame-vacuum) (MIT) — the Home Assistant integration whose
  protocol layer documents the Dreamehome cloud login, device discovery, MIoT property/action model, and
  segment-cleaning mechanics this client is built on. Original implementation; no code copied.

- [genericJE/dreame-mocker research notes](https://github.com/genericJE/dreame-mocker) — plain-text documentation of
  the Dreamehome endpoints, headers, request signing, and account caveats (Google/Apple-linked accounts,
  email-code identity split, region handling).

- [Dreame](https://www.dreametech.com) — model identification and manufacturer-stated capabilities for the L40/X50 vacuum
  families.
