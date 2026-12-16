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

"""tools/muse/ble_setup.html's own script in Node, against a fake gadget over a fake Web Bluetooth: a Save that
Muse refuses keeps the server and VM the user typed (the status read after it leaves them), one it takes shows
what Muse kept; a join to an open network sends no wifi.pass."""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PAGE = ROOT / "tools" / "muse" / "ble_setup.html"

DRIVER = r"""
const fs = require('fs');
const assert = require('assert');
const html = fs.readFileSync(process.argv[2], 'utf8');
const script = html.slice(html.indexOf('<script>') + 8, html.indexOf('</script>'));

const elements = {};
const document = {
  activeElement: null,
  getElementById(id) {
    if (!elements[id]) {
      elements[id] = { id, value: '', textContent: '', innerHTML: '', disabled: false, checked: false,
                       className: '', prepend() {} };
    }
    return elements[id];
  },
  createElement() { return { textContent: '', className: '' }; },
};

// The gadget: its status, and its answer to each line ("cmd: ok" or a refusal), as a notification.
const gadget = { host: 'hatch.metaaivm.com', vm: '', refuse: new Set(), lines: [], brightness: 80, floor: undefined };
function status() {
  return { name: 'MuseGadget-test', fw: '1.0', wifi: { on: true, state: 'connected', ssid: 'Home', ip: '' },
           hatch: { state: 'ready', host: gadget.host, vm: gadget.vm, token: false }, battery: -1, volume: 50,
           speaker: true, mic_gain: 12, brightness: gadget.brightness, brightness_min: gadget.floor, sleep: 60 };
}
let notify = null;
const enc = s => new TextEncoder().encode(s);
const cmdChar = {
  async writeValueWithResponse(bytes) {
    const line = new TextDecoder().decode(bytes);
    const i = line.indexOf('=');
    const cmd = line.slice(0, i), v = line.slice(i + 1);
    gadget.lines.push(line);
    let res = 'ok';
    if (gadget.refuse.has(cmd)) res = 'error: server not allowed';
    else if (cmd === 'hatch.host') gadget.host = v;
    else if (cmd === 'hatch.vm') gadget.vm = v;
    setTimeout(() => notify && notify({ target: { value: enc(`${cmd}: ${res}`) } }), 0);
  },
};
const statusChar = {
  async readValue() { return enc(JSON.stringify(status())); },
  async startNotifications() {},
  addEventListener(ev, fn) { if (ev === 'characteristicvaluechanged') notify = fn; },
};
const device = {
  name: 'MuseGadget-test',
  addEventListener() {},
  gatt: {
    async connect() {
      return { async getPrimaryService() {
        return { async getCharacteristic(uuid) { return uuid.startsWith('4d757365-0002') ? cmdChar : statusChar; } };
      } };
    },
    disconnect() {},
  },
};
const navigator = { bluetooth: { async requestDevice() { return device; } } };
const settle = () => new Promise(r => setTimeout(r, 20));
const $ = id => document.getElementById(id);

new Function('document', 'navigator', script)(document, navigator);

(async () => {
  $('connect').onclick();
  await settle();
  assert.strictEqual($('host').value, 'hatch.metaaivm.com');

  if (process.argv[3] === 'under') {
    // A gadget showing a brightness under 10 without reporting a floor: the slider still shows it.
    gadget.brightness = 3;
    notify({ target: { value: enc('volume: ok') } });
    await settle();
    assert.strictEqual($('bright').min, 3);
    assert.strictEqual(Number($('bright').value), 3);
    console.log('PASS under');
    process.exit(0);
  }
  if (process.argv[3] === 'floor') {
    // The brightness slider starts at the gadget's own floor when it reports one, else at 10.
    assert.strictEqual($('bright').min, 10);
    gadget.floor = 1; gadget.brightness = 3;
    notify({ target: { value: enc('volume: ok') } });
    await settle();
    assert.strictEqual($('bright').min, 1);
    assert.strictEqual(Number($('bright').value), 3);
    gadget.floor = undefined;   // a status too long to carry the floor: what this connection learned holds
    notify({ target: { value: enc('volume: ok') } });
    await settle();
    assert.strictEqual($('bright').min, 1);
    assert.strictEqual(Number($('bright').value), 3);
    console.log('PASS floor');
    process.exit(0);
  }

  // A refused Save: the server and VM typed stay, through the status read that follows.
  $('host').value = 'custom.example.com'; $('host').oninput();
  $('vm').value = 'my-vm'; $('vm').oninput();
  gadget.refuse.add('hatch.host');
  await $('hatch-save').onclick();
  await settle();
  assert.deepStrictEqual(gadget.lines, ['hatch.host=custom.example.com']);   // the refusal stopped the VM
  assert.strictEqual($('host').value, 'custom.example.com');
  assert.strictEqual($('vm').value, 'my-vm');

  // Taken: the fields follow the gadget again, what it kept first.
  gadget.refuse.clear(); gadget.lines = [];
  await $('hatch-save').onclick();
  await settle();
  assert.deepStrictEqual(gadget.lines, ['hatch.host=custom.example.com', 'hatch.vm=my-vm']);
  gadget.host = 'hatch.metaaivm.com';   // changed on the gadget since: the next status shows it
  notify({ target: { value: enc('volume: ok') } });
  await settle();
  assert.strictEqual($('host').value, 'hatch.metaaivm.com');

  // An open network: no wifi.pass.
  gadget.lines = [];
  $('ssid').value = 'Cafe'; $('pass').value = '';
  await $('wifi-join').onclick();
  await settle();
  assert.deepStrictEqual(gadget.lines, ['wifi.ssid=Cafe', 'wifi.connect=']);

  console.log('PASS ble_setup');
  process.exit(0);   // the page's 40 s result timers would hold Node open
})().catch(e => { console.error(e); process.exit(1); });
"""


@unittest.skipUnless(shutil.which("node"), "needs Node (CI installs nodejs)")
class BleSetupPage(unittest.TestCase):
    def run_page(self, *mode: str) -> str:
        with tempfile.TemporaryDirectory(prefix="ble-setup-") as tmp:
            driver = Path(tmp) / "driver.js"
            driver.write_text(DRIVER)
            run = subprocess.run(["node", str(driver), str(PAGE), *mode], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        return run.stdout

    def test_a_refused_save_keeps_what_was_typed(self) -> None:
        self.assertIn("PASS ble_setup", self.run_page())

    def test_the_brightness_slider_starts_at_the_gadgets_floor(self) -> None:
        self.assertIn("PASS floor", self.run_page("floor"))

    def test_the_brightness_slider_shows_a_brightness_under_10(self) -> None:
        self.assertIn("PASS under", self.run_page("under"))


if __name__ == "__main__":
    unittest.main()
