---
name: gadget-bambu-lab-printers
description: >-
  Read Bambu Lab printer status (job, progress, temperatures, filament) over the local network with the printer's
  access code; grab chamber-camera snapshots and monitor a running print (RTSPS on a P2S while cloud mode is
  kept, JPEG stills on P1 and A1 models); list and download sliced files over the local FTPS channel; and,
  only with LAN Only mode and Developer Mode enabled by the owner, start an owner-approved print. Not Bambu
  Cloud sign-in, arbitrary G-code, firmware or configuration changes; never enable Developer Mode on the
  user's behalf.
---

# Bambu Lab Printers

Use this skill when the home has a Bambu Lab printer (X1, P, A or H series) on the local network and the user asks
about print status, filament, a camera check, monitoring, or sending a print. For Klipper-based printers, use the
Moonraker skill instead.

Two local paths exist, for different jobs. With LAN Only off and LAN Only Liveview on, the printer stays on Bambu
Cloud: status, camera snapshots and monitoring work, and Bambu Handy keeps working. Print starts need LAN Only
mode plus Developer Mode, which disconnects the printer from the cloud. Confirm which path applies before acting.
The camera interface also differs by model family: the P2S (like the X1 and H series) serves RTSPS video, while
the P1 and A1 families serve low-rate JPEG stills. Both are covered below; use the one that matches the printer.

## Identify the Device

- Confirm the exact printer (model and serial) from LAN discovery or a user-confirmed address. Homes often
  have more than one; confirm which one a question is about.
- Get the printer's IPv4 address and 15-character serial number from the printer touchscreen or Bambu Handy.
  The P2S does not announce itself by name over mDNS or SSDP, so a network scan alone cannot identify it.
  Match the address from the touchscreen against the scan results.
- Confirm the model family before using a camera path. The P2S serves RTSPS video on port 322; the P1 and A1
  families have no RTSP interface and instead serve JPEG still frames over TLS on port 6000. Sending a P1 or
  A1 printer an RTSPS request, or a P2S a port-6000 request, fails silently or times out.

## Guided Setup Check

Walk through these in order. For a missing layer, give the user the step instead of improvising around it.

1. **LAN access code.** The owner reads the access code from the printer's network settings screen and stores
   it with the host's other device credentials, in a local file with restricted permissions. Clients read it
   from there in-process. The code is never pasted into chat, logged, passed in a command-line argument, or
   put in a URL passed on a command line. Validate the printer's TLS identity with a configured or pinned
   trust path before sending the code; do not disable certificate validation. If the printer's certificate
   changes, stop and ask the owner before trusting the new one. The access code rotates when LAN Only mode is
   toggled on the printer: after any mode change, have the owner re-read the code from the touchscreen and
   update the credential file instead of retrying with the stale one.
2. **Cloud-kept mode, for P2S camera snapshots and monitoring.** LAN status works in either mode and needs no
   change. For the camera, set **LAN Only** to off and **LAN Only Liveview** to on on the printer touchscreen.
   Liveview is a separate toggle from LAN Only Mode: with Liveview on and LAN Only off, the printer stays on Bambu
   Cloud, Bambu Handy and its live video keep working, and the local camera stream opens on the LAN. Verify Handy
   live video after changing the setting, and revert if it breaks.
3. **Developer Mode is the owner's decision, made knowingly, and only for print starts.** Starting prints
   from third-party tools requires LAN Only mode plus Developer Mode, enabled by the owner on the printer's
   touchscreen. Before they decide, state the trade plainly: while it is on, Bambu Handy, cloud printing,
   cloud print history and online firmware updates stop working; Bambu Studio on the same network still
   prints, and switching the mode off restores cloud features, though prints made in LAN mode are not added
   to the cloud history. Never enable it on the user's behalf, and never treat a question about printing as
   consent to switch modes.

## Prerequisites

Read and follow the Home Link networking and safety rules in `~/docs/devices/home_link.md`.

- The guided setup check passes for the path being used (LAN status in either mode, P2S camera and
  monitoring, or Developer-Mode print start).
- For a print start: a file the user explicitly selected, already sliced for this exact printer model, plus the user's
  confirmation that the build plate is clear and the printer is ready. Do not substitute another file.
- For pausing: the user's explicit request for that job, or a standing authorization the user gave for
  monitoring with the failure criteria agreed in advance.

## Workflow

1. **Status over LAN MQTT.** Connect to the printer on port 8883 over TLS, validating its certificate
   against the pinned trust path, and sign in as user `bblp` with the LAN access code read from the
   credential file. Subscribe to `device/<serial>/report`, and publish
   `{"pushing": {"sequence_id": "0", "command": "pushall"}}` to `device/<serial>/request` to get a full
   report. Report the fields the printer returns: `gcode_state` (IDLE, PREPARE, RUNNING, PAUSE, FINISH,
   FAILED), job name, `mc_percent`, `mc_remaining_time`, `layer_num` against `total_layer_num`, nozzle and
   bed temperatures against targets, `print_error`, and AMS tray contents (type, color, remaining amount)
   when an AMS is present, or the external spool otherwise. AMS reports include a per-tray remaining-filament
   percentage and which tray is feeding; report those when the user asks about filament, and warn before a
   print start if the feeding tray looks short for the job. The P2S reports no chamber temperature. Status
   reads are not free: each `pushall` makes the printer assemble a full report, and P1-series printers lag
   noticeably when it repeats more often than every few minutes. Read status when current state matters, not
   in a tight polling loop. If a
   connection attempt fails with a TLS timeout, retry once before reporting the printer unreachable; that
   failure is transient through the tunnel. A certificate mismatch is not transient: stop and report it. Treat a
   disconnected printer as unavailable, not idle.
2. **Camera snapshot over RTSPS (P2S only).** With LAN Only Liveview on, the chamber camera serves an H.264
   stream over RTSPS on port 322 at path `/streaming/live/1` (user `bblp`, password the access code; 1080p,
   30 fps). The RTSPS client cannot use the proxy directly, so run a small local TCP forwarder that opens
   the connection through the proxy's CONNECT method. TLS still runs end to end between the client and the
   printer, so validate the printer's certificate against the pinned trust path rather than the forwarder's
   local address. Pull one frame with the credential-aware client: for example, a short script that reads
   the access code from the credential file, builds the stream URL in memory, and opens it with an
   FFmpeg-based library using `rtsp_transport=tcp` and certificate verification on. Never pass a
   credential-bearing URL to a command such as `ffmpeg -i`. Write each snapshot to a new file; take snapshots
   only while a print is active if that is the user's rule.
3. **Camera snapshot over TLS JPEG stills (P1 and A1 families).** These models have no RTSP interface. The
   chamber camera serves JPEG still frames over a TLS connection to port 6000, authenticated by an 80-byte
   packet rather than a URL: little-endian uint32 `0x40` at offset 0, uint32 `0x3000` at offset 4, the username
   `bblp` at offset 16, and the LAN access code at offset 48, zero-padded to 80 bytes. Read the code from the
   credential file in-process and build the packet in memory; never put the code in a command-line argument or
   log. After sending the packet, the printer replies with a 16-byte header whose first three bytes are the
   frame size in little-endian, followed by that many bytes of JPEG. Read exactly one frame, verify it starts
   and ends with the JPEG markers, write it to a new file, and close the connection. A P1S frame is 1280x720.
   This is a stills interface, not video: one frame per connection is the reliable pattern, the frame rate is
   low, and there is no audio. Do not promise a live stream from a P1 or A1 printer. The same health-judging
   and monitoring steps below apply to these snapshots.
4. **Judge print health from the snapshot and telemetry.** Healthy: the part is on the plate and adhered,
   layers stack cleanly, stringing is minor, and early first layers look flat and thin. Alert-worthy:
   spaghetti or a growing filament nest, a part detached, tipped over, or being dragged, an empty plate well
   past the first layers, a blob on the nozzle, an obvious layer shift, a non-zero `print_error`, a FAILED
   state, an unexpected PAUSE, nozzle or bed temperature more than 15 degrees below target while running,
   or, while RUNNING, percent and layer both unchanged since the previous check for the same job. Attach a fresh
   snapshot to any alert when one can be taken, otherwise report the telemetry alone, and name the specific evidence.
5. **Monitor a running print by polling.** A workable pattern is a 20-minute interval check that reads status first,
   takes a snapshot only while `gcode_state` is PREPARE or RUNNING, and stays silent when nothing is printing, when
   the print is healthy, and when it finishes normally. A change to FAILED, an unexpected PAUSE, or a non-zero
   `print_error` always alerts, even though the print is no longer active. Keep the previous percent and layer in a
   state file so a stall is detectable, and suppress a repeat alert for the same job and problem for at least an hour.
6. **Pause, resume and stop.** On the user's explicit request for that job, pause it. Under a standing monitoring authorization,
   pause only a clear-cut visual failure seen in a fresh snapshot (obvious spaghetti, a fully detached or dragged
   part, an empty plate well into the print, a large nozzle blob). Publish
   `{"print": {"sequence_id": "0", "command": "pause"}}` to `device/<serial>/request`, once. Borderline or
   telemetry-only problems get an alert, not a pause. Pause acceptance in cloud mode has not been confirmed:
   always verify after pausing (see below), and never present a cloud-mode pause as working until it is.
   Resume and stop use the same topic and shape, with `"command": "resume"` or `"command": "stop"`, and only
   on the user's explicit request for that job — never under a monitoring pause authorization. None of these
   commands is acknowledged by the printer: a published command is not proof it took effect, so verify every
   one with a follow-up status read (see below). Stop is not reversible.
7. **Print start (Developer Mode only), each step from a fresh status read:**
   - Confirm the printer is idle with no active or paused job and no error.
   - Confirm the loaded filament (AMS tray or external spool) matches the file's material. If the printer cannot
     report it, as with an external spool, ask the user to confirm the loaded filament instead of assuming it.
   - Confirm with the user this exact file, this exact printer and a clear build plate.
   - Upload the selected file over the local file channel, then send one documented start request for it. If
     any check fails or is unclear, stop and report.

   The local file channel is implicit FTPS on port 990, signing in as user `bblp` with the LAN access code
   read from the credential file. The same channel lists and downloads the sliced files already on the
   printer (`.gcode.3mf` and similar), which is useful for confirming what is stored there or retrieving a
   file the user names. Upload only sliced print files the user explicitly selected, and confirm the remote
   name with the user before overwriting anything already on the printer.

   Report the start with the slicer's own estimates (filament, time) and the exact file and printer used,
   not guesses.

## Verify the Result

- A successful request is not proof that printing started. Re-read status: it should show printing with the
  expected job name and progressing layers.
- If the printer stayed idle or the result is uncertain, report it and inspect the current job. Never resend
  a start automatically, and never restart a running print.
- After a requested pause, stop or resume, re-read status and report it done only when the state has changed.
- A published MQTT command is not proof it took effect. After a pause, wait about 15 seconds, read status again,
  and report the pause as done only when `gcode_state` reads PAUSE. If status still reads RUNNING after a pause
  attempt, report the pause as failed and tell the user to pause in Bambu Handy right away. Control commands can
  be refused when the printer is not in LAN or Developer Mode.
- Before describing or attaching a snapshot, check that the client exited successfully and wrote a new file
  for this request, then view it. Never describe an older image as the current view.

## Limits

- No Bambu Cloud sign-in or cloud print dispatch. Bambu authorizes cloud jobs itself; do not route around
  that authorization.
- No cloud camera path: Bambu Handy is phone-only, and Bambu's cloud liveview uses a proprietary
  peer-to-peer ticket system that refuses third-party clients (OrcaSlicer gets a 403 on cloud liveview while
  its cloud status works). LAN access through Home Link is the working route.
- No live video from P1 or A1 printers: their camera interface is low-rate JPEG stills over TLS port 6000,
  one frame per connection. Do not promise a stream, and do not use extracted Bambu Connect certificates or
  pose as Bambu Studio to get one.
- No arbitrary or raw G-code, firmware or configuration changes, temperature, speed or light changes, calibration
  or homing moves, or bypassing thermal and motion protections.
- Pause, stop or resume only on the user's explicit request for that job. The one exception is a single pause of a
  clear-cut visual failure under a standing monitoring authorization with criteria agreed in advance. Intervening
  in someone else's print wastes filament and can ruin the part.
- No starting prints outside Developer Mode, and no resume or stop under a pause authorization. Resuming is
  the user's decision, and stop destroys the print.
- Timelapse recording is separate from liveview: the P2S has no microSD slot and records timelapses to a
  USB flash drive in the front USB-A port, which is not included in the box.
- Changing LAN Only, LAN Only Liveview or Developer Mode is the owner's decision, never the agent's.
- Developer Mode relaxes Bambu's LAN authorization; it belongs on a trusted home network only.
- Bambu can change firmware authorization or LAN behavior at any time; an update may close paths this skill
  relies on.

## Sources

- [Bambu Lab Wiki](https://wiki.bambulab.com/)
- [Bambu Lab](https://bambulab.com/)
- [Building a Public Bambu Lab P2S Live Dashboard](https://www.mattcharlton.co.uk/posts/2026-10-07-bambu/) — the LAN Only Liveview configuration and the local RTSPS and MQTT paths, verified against a P2S.
- [Bambu Lab forum: MQTT commands](https://forum.bambulab.com/t/mqtt-for-a1/50033?page=2) — the `pause`, `resume`, and `stop` JSON commands on `device/<serial>/request`.
- [bambu-p2s-bridge PROTOCOL.md](https://github.com/kevinlibaba/bambu-p2s-bridge/blob/HEAD/PROTOCOL.md) — P2S LAN protocol notes for MQTT state and control on port 8883 and the camera on port 322.
- [OpenBambuAPI](https://github.com/Doridian/OpenBambuAPI) — community documentation of the Bambu MQTT and cloud HTTP protocols.
- [ha-bambulab](https://github.com/greghesp/ha-bambulab) — the Home Assistant integration and its `pybambu` client, another working implementation of the same MQTT reports.

> P2S camera, monitoring and failure-pause sections contributed by @sidhanthp. Status, camera and monitoring
> verified on a real P2S in cloud mode, with Handy live video working alongside the LAN camera; cloud-mode pause
> is not yet confirmed.
>
> P1/A1 JPEG-still camera, FTPS file channel, AMS remaining-filament and `pushall` rate notes verified on a
> real P1S in LAN Only mode with Developer Mode enabled: status reads, single-frame camera grabs and FTPS file
> listing exercised end to end. Pause, resume and stop commands follow the documented MQTT shapes but were not
> exercised against a running print in that setup; verify state after sending, as above.
