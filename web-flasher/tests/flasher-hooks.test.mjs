// Copyright (c) Meta Platforms, Inc. and affiliates.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

import assert from "node:assert/strict";
import test from "node:test";

// The browser module, as it is (Node 22 loads it as an ES module).
const { installFlasherHooks } = await import(new URL("../flasher-hooks.js", import.meta.url));
const MB = 1024 * 1024;

function fixture({ minFlashBytes = 4 * MB, size = MB, failures = 0, erase = true, dialog } = {}) {
  const calls = { reads: 0, erases: [], writes: [], installed: [], erasing: 0 };
  // The page's selection; a test may change its minimum later.
  const selection = { usb: null, minFlashBytes, erase };
  const port = {};
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: { serial: { requestPort: async () => port } },
  });
  globalThis.window = {};
  installFlasherHooks({
    getSelection: () => selection,
    onInstalled: (installedPort) => calls.installed.push(installedPort),
    onErase: () => calls.erasing++,
    dialog,
  });
  const loader = {
    DETECTED_FLASH_SIZES: { 0x14: "1MB" },
    async readFlashId() {
      calls.reads++;
      if (calls.reads <= failures) throw new Error("chip ID read failed");
      return 0x140000;
    },
    flashSizeBytes: () => size,
    async eraseFlash(...args) { calls.erases.push(args); },
    async writeFlash(options) { calls.writes.push(options); },
  };
  window.esploader = loader;
  return { calls, loader, port, selection };
}

test("a failed capacity read before the erase skips it without throwing, and the write checks again", async () => {
  // The dialog doesn't catch eraseFlash(): a throw there would leave it on "Erasing".
  const { calls, loader } = fixture({ failures: 1 });
  await loader.eraseFlash();
  await assert.rejects(loader.writeFlash({}), /needs 4 MB.*has 1 MB/);
  assert.equal(calls.reads, 2);
  assert.deepEqual([calls.erases, calls.writes, calls.installed, calls.erasing], [[], [], [], 0]);
});

test("a board whose asked-for erase was skipped is never written, even when the flash fits", async () => {
  // The dialog shows "Device erased" and writes without erasing: pairing and Wi-Fi would stay.
  const { calls, loader } = fixture({ failures: 1, size: 16 * MB });
  await loader.eraseFlash();
  await assert.rejects(loader.writeFlash({}), /couldn't check this board's flash before erasing/);
  assert.deepEqual([calls.erases, calls.writes, calls.installed], [[], [], []]);
});

test("repeated read failures never allow an erase or write", async () => {
  const { calls, loader } = fixture({ failures: Infinity });
  await loader.eraseFlash();
  await assert.rejects(loader.writeFlash({}), /chip ID read failed/);
  assert.equal(calls.reads, 2);
  assert.deepEqual(calls.erases, []);
  assert.deepEqual(calls.writes, []);
});

test("a failed write capacity read can recover on a sufficiently large board", async () => {
  const { calls, loader } = fixture({ failures: 1, size: 4 * MB });
  await assert.rejects(loader.writeFlash({}), /chip ID read failed/);
  const options = { fileArray: [] };
  await loader.writeFlash(options);
  assert.equal(calls.reads, 2);
  assert.deepEqual(calls.writes, [options]);
});

test("successful capacity checks are cached and operations retain their arguments", async () => {
  const { calls, loader, port } = fixture({ size: 4 * MB });
  await navigator.serial.requestPort();
  await loader.eraseFlash("erase argument");
  const options = { fileArray: [] };
  await loader.writeFlash(options);
  assert.equal(calls.reads, 1);
  assert.deepEqual(calls.erases, [["erase argument"]]);
  assert.deepEqual(calls.writes, [options]);
  assert.deepEqual(calls.installed, [port]);
});

test("a known undersized board stays blocked after erase is skipped", async () => {
  const { calls, loader } = fixture();
  await loader.eraseFlash();
  await assert.rejects(loader.writeFlash({}), /needs 4 MB.*has 1 MB/);
  assert.equal(calls.reads, 1);
  assert.deepEqual(calls.erases, []);
  assert.deepEqual(calls.writes, []);
});

test("unknown capacity retains the existing allow behavior", async () => {
  const { calls, loader } = fixture({ size: 0 });
  await loader.eraseFlash();
  await loader.writeFlash({});
  assert.equal(calls.reads, 1);
  assert.equal(calls.erases.length, 1);
  assert.equal(calls.writes.length, 1);
});

test("nothing is erased or written before the build's minimum is known", async () => {
  for (const minFlashBytes of [null, 0, undefined, "16777216"]) {
    const { calls, loader, selection } = fixture({ size: 16 * MB });
    selection.minFlashBytes = minFlashBytes;
    await loader.eraseFlash();
    await assert.rejects(loader.writeFlash({}), /doesn't know how much flash/);
    assert.deepEqual([calls.erases, calls.writes, calls.erasing], [[], [], 0], String(minFlashBytes));
  }
});

test("a minimum that arrives after a check without one is still checked", async () => {
  // A 4 MB board, its manifest still loading at the first check.
  const { calls, loader, selection } = fixture({ minFlashBytes: null, size: 4 * MB });
  await loader.eraseFlash();
  selection.minFlashBytes = 16 * MB;
  await loader.eraseFlash();
  await assert.rejects(loader.writeFlash({}), /needs 16 MB.*has 4 MB/);
  assert.equal(calls.reads, 1);
  assert.deepEqual(calls.erases, []);
  assert.deepEqual(calls.writes, []);
});

test("a check is kept only for the minimum it was made against", async () => {
  const { calls, loader, selection } = fixture({ minFlashBytes: 4 * MB, size: 8 * MB });
  await loader.eraseFlash();
  selection.minFlashBytes = 16 * MB;
  await assert.rejects(loader.writeFlash({}), /needs 16 MB.*has 8 MB/);
  assert.equal(calls.reads, 2);
  assert.deepEqual(calls.writes, []);
});

test("a board that is never erased skips the erase and is still written", async () => {
  const { calls, loader } = fixture({ size: 4 * MB, erase: false });
  await loader.eraseFlash();
  await loader.writeFlash({ fileArray: [] });
  assert.deepEqual(calls.erases, []);
  assert.equal(calls.erasing, 0, "the page isn't told the gadget was erased");
  assert.equal(calls.writes.length, 1);
});

// ESP Web Tools 10.4.0's install dialog, as far as the erase goes: a first
// install asks whether to erase when the manifest's new_install_prompt_erase
// is true and erases without asking when it's false; the erase question's
// Next and "Erase User Data" call _startInstall(erase). Lit's @state() keeps
// _state's accessor on the prototype.
async function dialogFixture(erase, { manifest = {}, ...options } = {}) {
  class Dialog {
    constructor() {
      this.states = [];
      this._manifest = { new_install_prompt_erase: true, ...manifest };
    }
    clickInstall() {
      if (this._manifest.new_install_prompt_erase) this._state = "ASK_ERASE";
      else this._startInstall(true);
    }
    _startInstall(eraseIt) {
      this._state = "INSTALL";
      this._installErase = eraseIt;
    }
    async _confirmInstall() { this.installs = (this.installs ?? 0) + 1; }
    _closeDialog() { this.closing = true; }
  }
  Object.defineProperty(Dialog.prototype, "_state", {
    configurable: true,
    get() { return this.state; },
    set(value) { this.state = value; this.states.push(value); },
  });
  globalThis.customElements = { whenDefined: async () => {}, get: () => Dialog };
  let hooks;
  try {
    hooks = fixture({ erase, ...options });
  } finally {
    delete globalThis.customElements;
  }
  await new Promise((resolve) => setTimeout(resolve, 0));   // the patch runs once the element is defined
  return Object.assign(new Dialog(), { hooks });
}

test("the installer never asks about or starts an erase on a board that is never erased", async () => {
  const dialog = await dialogFixture(false);
  dialog.clickInstall();
  assert.deepEqual(dialog.states, ["INSTALL"]);
  assert.equal(dialog._installErase, false);
  dialog._startInstall(true);   // "Erase User Data", or the question's Next with Erase ticked
  assert.equal(dialog._installErase, false);
});

test("other boards keep the erase question and its answer", async () => {
  const dialog = await dialogFixture(true);
  dialog.clickInstall();
  assert.deepEqual(dialog.states, ["ASK_ERASE"]);
  dialog._startInstall(true);
  assert.equal(dialog._installErase, true);
});

test("a dialog manifest without a minimum stops the install, whatever the page's says", async () => {
  for (const min_flash_bytes of [undefined, 0, "4194304"]) {
    const dialog = await dialogFixture(true, { manifest: { min_flash_bytes }, minFlashBytes: 4 * MB, size: 4 * MB });
    dialog._startInstall(true);
    const { calls, loader } = dialog.hooks;
    await loader.eraseFlash();
    await assert.rejects(loader.writeFlash({}), /doesn't know how much flash/);
    assert.deepEqual([calls.erases, calls.writes], [[], []], String(min_flash_bytes));
  }
});

test("the check uses the minimum of the manifest the dialog installs", async () => {
  // The page's copy says 4 MB; the manifest the dialog fetched and installs says 16 MB.
  const dialog = await dialogFixture(true, { manifest: { min_flash_bytes: 16 * MB }, minFlashBytes: 4 * MB, size: 4 * MB });
  dialog.clickInstall();
  dialog._startInstall(true);
  const { calls, loader } = dialog.hooks;
  await loader.eraseFlash();
  await assert.rejects(loader.writeFlash({}), /needs 16 MB.*has 4 MB/);
  assert.deepEqual([calls.erases, calls.writes], [[], []]);
});

test("the dialog's install runs only when the page's beforeInstall doesn't say no", async () => {
  let answer = false;
  const asked = [];
  const dialog = await dialogFixture(true, { dialog: { beforeInstall: async (d) => { asked.push(d); return answer; } } });
  await dialog._confirmInstall();
  assert.equal(dialog.installs, undefined, "false: no install");
  answer = true;
  await dialog._confirmInstall();
  answer = undefined;
  await dialog._confirmInstall();
  assert.equal(dialog.installs, 2, "true or nothing: the install runs");
  assert.deepEqual(asked, [dialog, dialog, dialog], "beforeInstall gets the dialog");
});

test("the page hears the dialog start to close, and every change of its screen", async () => {
  const heard = [];
  const dialog = await dialogFixture(true, {
    dialog: {
      onClosing: (d) => heard.push(["closing", d === dialog, d.closing ?? false]),
      onDialogState: (d, state) => heard.push(["state", d === dialog, state]),
    },
  });
  dialog.clickInstall();
  dialog._state = "DASHBOARD";
  dialog._closeDialog();
  assert.deepEqual(heard, [["state", true, "ASK_ERASE"], ["state", true, "DASHBOARD"], ["closing", true, false]]);
  assert.equal(dialog.closing, true, "and the dialog still closes");
});
