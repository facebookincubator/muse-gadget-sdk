# Skill Catalog

67 active skills: 65 device/family skills, one shared Google Cast skill, and one Linux wake-word setup skill.
Use the matching device skill for model compatibility, setup, safety and supported operations.

## Gadget setup

- [Linux Hey Muse wake word](gadget-linux-wakeword/SKILL.md) — build the native detector library from the SDK checkout and verify it locally before opting in to microphone use.

## Shared protocol

- [Google Cast](gadget-google-cast/SKILL.md) — media, volume and existing speaker groups.

## Lights and plugs

- [Lutron Smart Bridges](gadget-lutron-smart-bridges/SKILL.md) — lights and shades via HAP or LEAP.
- [Shelly Gen 4 plugs](gadget-shelly-plugs/SKILL.md) — switching and power metering.
- [Philips Hue bridges](gadget-philips-hue-bridges/SKILL.md) — lights, dimming and scenes.
- [Elgato Key Light](gadget-elgato-key-light/SKILL.md) — power, brightness and color temperature.
- [Meross smart plugs](gadget-meross-smart-plugs/SKILL.md) — local switching with supplied keys.
- [TP-Link Kasa EP10](gadget-tplink-kasa-ep10/SKILL.md) — relay and LED; no metering.
- [TP-Link Kasa EP25](gadget-tplink-kasa-ep25/SKILL.md) — relay, LED, energy and supported auto-off.
- [Nanoleaf](gadget-nanoleaf/SKILL.md) — power, brightness and color through the local API after button pairing.

## Speakers, displays and TVs

- [Amazon Echo](gadget-amazon-echo/SKILL.md) — cloud only; needs internet, a Linux Home Link and an Amazon login: TTS, volume, media and confirmed switching.
- [Apple HomePod mini](gadget-apple-homepod-mini/SKILL.md) — supported volume, transport and grouping controls.
- [Apple TV 4K](gadget-apple-tv-4k/SKILL.md) — paired remote, apps and keyboard.
- [Divoom Pixoo-64](gadget-pixoo-64/SKILL.md) — still frames and text via the local HTTP API.
- [Freebox Player Pop](gadget-freebox-player-pop/SKILL.md) — Cast and Android TV Remote v2.
- [Google Home](gadget-google-home-speaker/SKILL.md) — audio-only Cast.
- [Google Home Max](gadget-google-home-max/SKILL.md) — audio-only Cast.
- [Google Nest Audio](gadget-google-nest-audio/SKILL.md) — audio-only Cast.
- [Google Nest Hub](gadget-google-nest-hub/SKILL.md) — generation-dependent Cast media.
- [Google Nest Hub Max](gadget-google-nest-hub-max/SKILL.md) — Cast media; no camera access.
- [Google Nest Mini / Home Mini](gadget-google-nest-mini/SKILL.md) — audio-only Cast.
- [Google Pixel Tablet](gadget-google-pixel-tablet/SKILL.md) — Cast in supported docked/locked Hub Mode.
- [Google TV Streamer](gadget-google-tv-streamer/SKILL.md) — Cast and Android TV Remote v2.
- [Insignia Fire TVs](gadget-insignia-fire-tv/SKILL.md) — PIN-paired local remote, app launch, volume and mute through Home Link.
- [LG webOS TVs](gadget-lg-webos-tvs/SKILL.md) — local remote/apps/inputs; Cast when advertised.
- [Logitech Squeezebox](gadget-logitech-squeezebox/SKILL.md) — playback through an existing Lyrion server.
- [Music Assistant](gadget-music-assistant/SKILL.md) — playback, volume and queues on named players, authorized with a long-lived token.
- [Roku TVs and players](gadget-roku-tvs-and-players/SKILL.md) — local remote, apps, text entry and power over ECP; network-control setting must allow it.
- [Samsung Tizen TVs](gadget-samsung-tizen-tvs/SKILL.md) — local remote and model-specific Frame Art.
- [Sonos speakers](gadget-sonos-speakers/SKILL.md) — playback, volume and grouping.
- [Sony Bravia TVs](gadget-sony-bravia-tvs/SKILL.md) — local REST control of power, volume, inputs and apps with Pre-Shared Key authentication.
- [VIZIO D40f-G9](gadget-vizio-d40f-g9/SKILL.md) — SmartCast management; Cast when advertised.

## Printers and appliances

- [Brother printers](gadget-brother-printers/SKILL.md) — IPP printing and job status.
- [HP Color LaserJet Pro M254dw](gadget-hp-color-laserjet-pro-m254dw/SKILL.md) — IPP printing and status.
- [Epson printers](gadget-epson-printers/SKILL.md) — IPP printing; eSCL scanning where supported.
- [Dyson HP04](gadget-dyson-pure-hot-cool-hp04/SKILL.md) — local status and supported fan/heating controls.
- [Miele G 7566](gadget-miele-g7566-dishwasher/SKILL.md) — local status; commands only if supported and permitted.
- [Moonraker 3D printers](gadget-moonraker-3d-printers/SKILL.md) — existing-service status and print/job controls.
- [Bambu Lab printers](gadget-bambu-lab-printers/SKILL.md) — local status, filament, P2S chamber-camera snapshots and monitoring, and owner-approved prints in Developer Mode.
- [HomeWhiz laundry](gadget-homewhiz-laundry/SKILL.md) — cloud only; needs internet and a HomeWhiz account: washer and dryer cycle state, read-only.
- [Pentair IntelliCenter](gadget-pentair-intellicenter/SKILL.md) — read-only pool and spa status over the controller's local TCP interface: temperatures, heating, pumps, freeze protection and chemistry.
- [VeSync purifiers](gadget-vesync-purifier/SKILL.md) — cloud only; needs internet and a VeSync account: Levoit purifier power, mode, fan level and filter life, guarded per exact model.

## Vacuums

- [iRobot Roomba / Braava](gadget-irobot-roomba-braava/SKILL.md) — compatible local status and cleaning commands.
- [Roborock](gadget-roborock-vacuums/SKILL.md) — compatible encrypted local TCP control.
- [eufy RoboVac, Tuya models](gadget-eufy-robovac-tuya/SKILL.md) — mapped local commands; not AIOT/X10.
- [Dreame vacuums](gadget-dreame-vacuums/SKILL.md) — cloud only; needs internet and a Dreamehome account: status, start/pause/dock, suction, mode and room cleaning; water level is read-only on self-wash-base models.

## Gateways and firmware families

- [ratgdo v32](gadget-ratgdo-v32-garage-door/SKILL.md) — installed garage-door, light and lock entities.
- [Zigbee2MQTT](gadget-zigbee2mqtt-gateways/SKILL.md) — existing gateway's exposed device capabilities.
- [ESPSomfy-RTS](gadget-espsomfy-rts/SKILL.md) — configured shade/group controls; estimated positions.
- [Sonoff RF Bridge R2](gadget-sonoff-rf-bridge/SKILL.md) — approved fixed-code capture/transmit.
- [VELUX KLF200](gadget-velux-klf200/SKILL.md) — commissioned nodes, positions and scenes.
- [ESPHome devices](gadget-esphome-devices/SKILL.md) — entities exposed by installed firmware.
- [Tuya Wi-Fi devices](gadget-tuya-wifi-devices/SKILL.md) — confirmed local protocol, keys and datapoint map.
- [Ecowitt gateways](gadget-ecowitt-gateways/SKILL.md) — read-only live weather from the user's own station.
- [WeatherXM WG1200](gadget-weatherxm-wg1200/SKILL.md) — outdoor LoRa weather telemetry, indoor pressure, sky-camera checks and 480x480 display cards.
- [Tuya cloud devices](gadget-tuya-cloud-devices/SKILL.md) — cloud only; needs internet and a Tuya end-user API key: status, confirmed control, weather, stats and snapshots.
- [SinricPro cloud devices](gadget-sinricpro-cloud-devices/SKILL.md) — cloud only; needs internet and a SinricPro API key: state, actions, scenes and schedules.
- [Xiaomi Mijia cloud devices](gadget-xiaomi-mijia-cloud-devices/SKILL.md) — cloud only; needs internet, a Linux Home Link and a mainland China Mi Home account: status, capped changes with confirmation codes, scenes; locks status-only.

## Read-only network and camera access

- [NUT UPS](gadget-nut-ups/SKILL.md) — read-only UPS and battery status from a Network UPS Tools upsd server, using upsc on a Linux gadget.
- [UniFi Network consoles](gadget-unifi-network-consoles/SKILL.md) — local inventory and status.
- [UPnP internet gateways](gadget-upnp-internet-gateways/SKILL.md) — read-only WAN link status, connection uptime and traffic counters from a router with UPnP turned on.
- [Wyze RTSP cameras](gadget-wyze-rtsp-cameras/SKILL.md) — viewing/capture with compatible legacy firmware already installed.
- [yi-hack cameras](gadget-yi-hack-cameras/SKILL.md) — snapshots/TCP streams with compatible firmware already installed.
- [Thingino cameras](gadget-thingino-cameras/SKILL.md) — HTTP snapshots or TCP RTSP frames from cameras already running Thingino firmware.

## Vehicles and climate

- [Tesla](gadget-tesla/SKILL.md) — self-hosted status, drive/charge history and efficiency analytics via Fleet API, TeslaMate and Fleet Telemetry; read-only by default.
- [Google Nest Thermostats](gadget-google-nest-thermostats/SKILL.md) — temperature and setpoints via a Smart Device Management bridge.
- [VeSync humidifier](gadget-vesync-humidifier/SKILL.md) — cloud only; needs internet and a VeSync account: Levoit humidifier state and control.
