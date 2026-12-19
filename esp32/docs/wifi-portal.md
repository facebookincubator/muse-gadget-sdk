<!-- SPDX-License-Identifier: Apache-2.0 -->
# Add Wi-Fi from a phone

The Waveshare ESP32-S3-Touch-AMOLED-1.8 can host a setup page whether
it is online or offline. Your phone needs a camera or a Wi-Fi settings
screen and a browser with JavaScript. You can still use the gadget keyboard.

## Connect

1. Finish any call. On the gadget, turn on **Settings → Wi-Fi** and tap
   **Set up with phone**. Muse pauses its connection and scans for networks.
2. Scan the QR code with your phone, or use the temporary network name and
   password under it. Stay connected when your phone warns about no internet.
   If the setup page does not appear, open [http://192.168.4.1](http://192.168.4.1/).
3. Choose a 2.4 GHz network. For a hidden network, select **Other network**
   and enter the name exactly. Enter the network password on your phone.
4. Tap **Send to gadget**. The hotspot closes. Check the network name and
   password status on the gadget. Tap **Join network** within one minute to
   approve it, or use **Back** to discard the request. Only a finger on the
   gadget's screen approves it, with a tap that starts after **Join network**
   appears. A touch already on the screen, a scripted or Bluetooth press, or
   a tap while another prompt covers the screen approves nothing.
5. Allow up to 20 seconds for the connection. **Connected and saved** means
   the gadget joined and obtained an IP address. Check **Online** separately
   for the Muse connection.

| Scan the gadget | Choose a network | Enter the password | Confirm on the gadget |
| --- | --- | --- | --- |
| ![QR code and countdown on the gadget](images/wifi-portal-gadget.png) | ![Phone showing nearby networks](images/wifi-portal-networks.png) | ![Phone showing a masked password](images/wifi-portal-password.png) | ![Gadget asking to join the selected network](images/wifi-portal-confirm.png) |

These screenshots use the S3-18 layout in the LVGL simulator and the embedded
page in a mobile browser viewport. All names, credentials and the QR code are examples.

## Privacy and retries

The QR code lets one phone join a temporary WPA2 network. Keep the screen
private. The setup page uses local HTTP over that connection. The browser
sends the network details directly to the gadget. This step needs no Muse
token or internet service and does not pair an account.

The hotspot closes after three minutes or on submission. Leaving the
confirmation screen or letting its timer expire discards the request.
If a connection fails, the gadget keeps the previous credentials and
resumes looking for saved networks. Check the password and signal, then
start again for a new code. A router that requires a browser sign-in may
provide an IP address without granting internet access.

## Build and test

In a Waveshare S3-18 build, enable **Muse → Set up Wi-Fi with a phone**
in menuconfig or use the optional CI overlay below. This is off by default.
It selects LVGL QR support and requires PSRAM, SoftAP and the DHCP server.
Run from `esp32/` with a fresh build directory.

```sh
idf.py -B build-phone -DIDF_TARGET=esp32s3 -DSDKCONFIG=build-phone/sdkconfig \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;devices/sdkconfig.muse;devices/sdkconfig.muse-waveshare-s3-18;devices/sdkconfig.muse-waveshare-s3-18-wifi-portal" build
python3 tests/test_wifi_portal.py
```

The host tests use a C compiler and Node.js. They cover the embedded page,
DNS and fragmented HTTP on loopback, confirmation and expiry, which taps
approve a network, a 12-second join with display sleep set to 10 seconds,
and keeping the joined network after an earlier failed join. For a device check,
leave the QR code untouched for over 30 seconds, send a network and check
that the gadget waits for approval. Confirm it and check the result.
Repeat with Back and with a wrong password to check recovery.
