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
https://github.com/Brandawg93/dreame-vacuum-client — install it on the home server where the credentials
live (clone the repo, follow its README for account setup and first-run verification), not from chat. If the
client is not installed yet, walk the user through that setup before offering any operation.

## Identify the Device

Exact model identification is mandatory before offering any operation. Dreame capabilities vary by model and
firmware, so never infer a capability from the Dreame name alone.

1. Run `dreame_vacuum.py devices` to list the devices bound to the account, with each device's model string
   (for example `dreame.vacuum.r2492j` for the L40 Ultra, `dreame.vacuum.r5025b` for the L40 Ultra Gen 2),
   name, and device ID (`did`).

2. Find the vacuum the user means (if more than one could match, ask which) and record its exact model string.
   If the account holds several vacuums, set `"did"` in the config to the chosen one; the client refuses to
   guess.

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

- The user's Dreamehome account username and password, stored only in the config file on the home server
  (`~/.config/dreame-vacuum/config.json`, mode 600). Session tokens are cached next to it, also mode 600.
  Credentials and tokens are never pasted into chat, never logged, and sent only to the Dreame cloud API
  through the client.

- Use a second Dreame account with the vacuum shared to it, not the account signed in on the user's phone.
  Automation logins can invalidate the phone app's session; a shared second account avoids kicking the user
  out of their own app. See the client repo's README for the setup steps.

- If the account was created with Google or Apple sign-in, it has no Dreame password until the user sets one
  in the Dreamehome app (Settings > Account & Security > Password). Password login is required; email-code
  login reaches a separate identity and the shared vacuum will not appear. If sign-in fails for that reason,
  give the user that step instead of improvising around it.

- Region: the config carries `region` (`us`, `eu`, or `cn`), `country`, and `lang`. Device APIs must use the
  account's home region; the login response reports it and the client adopts it, so a wrong starting region
  self-corrects after the first successful login.

- Room cleaning needs a saved map with named rooms, created in the Dreamehome app (run a full clean or
  mapping run first). On models whose saved map is encrypted, reading room names additionally needs the
  per-model `map_iv` config value; without it, rooms can still be cleaned by numeric segment ID if the user
  knows them. The client says which case applies.

## Workflow

1. Identify the device: run `devices`, confirm the exact model, and make sure the config targets the right
   vacuum.

2. Read state first, before any write: `status` returns state, task status, battery, charging, error, cleaning
   time/area, suction, water, cleaning mode, and progress where the model reports them. Report unknown state
   or error codes numerically, exactly as returned — never guess a meaning.

3. Confirm the requested operation is allowed: writes are start, pause, dock, stop, suction level
   (quiet/standard/strong/turbo), mop water level (low/medium/high), cleaning mode
   (sweep/mop/sweep-mop/mop-after-sweep/customized), and room cleaning by room name or segment ID. For room cleaning, run
   `rooms` first and use the exact room names it returns.

4. Get clear consent for the change itself. A state question ("is it running?", "what's the battery at?") is
   never permission to start, move, or reconfigure the vacuum. A rejected or cancelled prompt is not
   authorization — stop there.

5. Send the single requested change. If the vacuum is already in the requested state or at the requested
   setting, treat that as success and send nothing.

6. Never resend a movement command automatically. The client sends each command exactly once. If a call fails
   or the result is unclear, report what happened and let the user decide the next step. Repeated password
   logins are rate-limited by Dreame and can lock the account, so do not loop on login failures either.

## Verify the Result

After any write, the client re-reads status and includes it as `status_after`. Report that verified state, not
just that a command was sent. Cloud state lags: a vacuum told to start may still report charging for a few
seconds, and one told to dock reports returning before it reports charging. If the read-back fails, the client
reports the change as unconfirmed (`status_after: null` with a `verify_error`) — pass that on plainly rather
than trusting the command result alone. For a read-only request, report exactly what the cloud returned,
including numeric codes for anything unrecognized.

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
  differs from the enum documented by community integrations (0=sweep, 1=mop, 2=sweep-mop,
  3=mop-after-sweep), so the encoding may vary by model or firmware. On any other model, verify before
  trusting mode writes: set a mode in the Dreamehome app, read `status`, and confirm the reported mode
  matches the app; repeat for vacuum-only at minimum. If it does not match, do not use mode writes on that
  model — report the mismatch with the model string instead of guessing a corrected table.

## Sources

- Tasshack/dreame-vacuum (github.com/Tasshack/dreame-vacuum, MIT) — the Home Assistant integration whose
  protocol layer documents the Dreamehome cloud login, device discovery, MIoT property/action model, and
  segment-cleaning mechanics this client is built on. Original implementation; no code copied.

- genericJE/dreame-mocker research notes (github.com/genericJE/dreame-mocker) — plain-text documentation of
  the Dreamehome endpoints, headers, request signing, and account caveats (Google/Apple-linked accounts,
  email-code identity split, region handling).

- Dreame (dreametech.com) — model identification and manufacturer-stated capabilities for the L40/X50 vacuum
  families.
