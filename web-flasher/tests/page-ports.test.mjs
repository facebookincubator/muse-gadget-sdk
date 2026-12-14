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

// The page's own script (page.js), run on a minimal DOM built from index.html's
// elements: which buttons the page leaves on while Device settings or the
// token step holds a serial port. Clicks reach a button only while it's
// enabled, as in a browser.

import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";

import { STRINGS } from "../i18n.js";

const dir = new URL("../", import.meta.url);
const html = await readFile(new URL("index.html", dir), "utf8");

class Element {
  constructor(tag, attributes = {}) {
    this.localName = tag;
    this.attributes = { ...attributes };
    this.dataset = Object.fromEntries(Object.entries(attributes).filter(([name]) => name.startsWith("data-"))
      .map(([name, value]) => [name.slice(5).replace(/-(\w)/g, (_, c) => c.toUpperCase()), value]));
    this.disabled = "disabled" in attributes;
    this.hidden = "hidden" in attributes;
    this.checked = "checked" in attributes;
    this.value = attributes.value ?? "";
    this.textContent = "";
    this.className = attributes.class ?? "";
    this.children = [];
    this.listeners = {};
    this.options = [];
  }
  get ownerDocument() { return document; }
  setAttribute(name, value) { this.attributes[name] = String(value); }
  removeAttribute(name) { delete this.attributes[name]; }
  addEventListener(type, fn) { (this.listeners[type] ??= []).push(fn); }
  dispatch(type, event = {}) {
    return Promise.all((this.listeners[type] ?? []).map((fn) => fn({ target: this, preventDefault() {}, ...event })));
  }
  click() { return this.disabled ? Promise.resolve([]) : this.dispatch("click"); }
  focus() {}
  append(...nodes) { this.children.push(...nodes); }
  replaceChildren(...nodes) { this.children = nodes; }
  add(option) {
    this.options.push(option);
    if (this.options.length === 1) this.value = option.value;
  }
  checkValidity() { return true; }
  reportValidity() { return true; }
}

// Every element of index.html with an id, as its attributes say.
const elements = new Map();
for (const [, tag, attrs] of html.matchAll(/<([a-z][\w-]*)\b([^>]*)>/g)) {
  const attributes = Object.fromEntries([...attrs.matchAll(/([\w-]+)(?:="([^"]*)")?/g)].map(([, n, v]) => [n, v ?? ""]));
  if (attributes.id) elements.set(attributes.id, new Element(tag, attributes));
}
const el = (id) => {
  assert.ok(elements.has(id), id);
  return elements.get(id);
};

const documentListeners = {};
globalThis.document = {
  documentElement: {},
  title: "",
  getElementById: (id) => elements.get(id) ?? null,
  querySelectorAll: (selector) => {
    const name = selector.match(/^\[([\w-]+)\]$/)?.[1];
    assert.ok(name, selector);
    return [...elements.values()].filter((e) => name in e.attributes);
  },
  createElement: (tag) => new Element(tag),
  createTextNode: (text) => ({ textContent: text }),
  addEventListener: (type, fn) => (documentListeners[type] ??= []).push(fn),
};
globalThis.Option = class { constructor(text, value) { this.text = text; this.value = value; } };

// A gadget's USB serial port. open() and close() wait for the test; the
// console answers ">status".
const STATUS = { board: "Test board", device: { name: "MuseGadget-test", fw: "test", sleep: 0, brightness: 80, volume: 70, mic_gain: 30, speaker: true } };
class SerialPort {
  constructor(info = {}) {
    this.info = info;
    this.opens = 0;
    this.version = "1.0.0";   // what the gadget answers ">version"
    this.isOpen = false;
    this.opening = null;   // { resolve, reject } while open() waits
    this.closing = null;   // resolves a waiting close()
    this.streams();
  }
  // Each open gets new streams, as Web Serial gives.
  streams() {
    this._readable = new ReadableStream({ start: (c) => { this.controller = c; } });
    let pending = "";
    this._writable = new WritableStream({
      write: (bytes) => {
        pending += new TextDecoder().decode(bytes);
        let nl;
        while ((nl = pending.indexOf("\n")) >= 0) {
          const command = pending.slice(0, nl).trim();
          pending = pending.slice(nl + 1);
          if (command === ">status") this.controller.enqueue(new TextEncoder().encode(`@status ${JSON.stringify(STATUS)}\r\n`));
          if (command === ">version") this.controller.enqueue(new TextEncoder().encode(`@version ${this.version}\r\n`));
        }
      },
    });
  }
  get readable() { return this.isOpen ? this._readable : null; }
  get writable() { return this.isOpen ? this._writable : null; }
  open() {
    this.opens++;
    return new Promise((resolve, reject) => {
      this.opening = {
        resolve: () => { this.opening = null; if (this.opened) this.streams(); this.opened = this.isOpen = true; resolve(); },
        reject: (error) => { this.opening = null; reject(error); },
      };
    });
  }
  async setSignals() {}
  close() {
    return new Promise((resolve) => { this.closing = () => { this.closing = null; this.isOpen = false; resolve(); }; });
  }
  getInfo() { return this.info; }
}

// The port the user picks next, if any, and the ports the page may already use.
const picks = [];
let granted = [];
let portRequests = 0;
globalThis.SerialPort = SerialPort;
globalThis.window = { localStorage: null, SerialPort, addEventListener() {} };
Object.defineProperty(globalThis, "navigator", {
  configurable: true,
  value: {
    userAgent: "test", language: "en-US", languages: ["en-US"],
    serial: {
      requestPort: async () => {
        portRequests++;
        if (!picks.length) throw Object.assign(new Error("No port selected"), { name: "NotFoundError" });
        return picks.shift();
      },
      getPorts: async () => granted,
    },
  },
});
// A manifest the test holds back answers when the test says.
const heldManifests = new Map();
// The page's first manifest request stalls until its timeout signal (or the
// test) ends it; each AbortSignal.timeout() the page makes is the test's to fire.
const timeouts = [];
AbortSignal.timeout = (ms) => {
  const controller = new AbortController();
  timeouts.push({ ms, controller });
  return controller.signal;
};
let stallFirst = true;
let releaseStall = () => {};
globalThis.fetch = async (path, options = {}) => {
  if (path === "boards.json") return { json: async () => JSON.parse(await readFile(new URL(path, dir), "utf8")) };
  if (stallFirst && path.endsWith("/manifest.json")) {
    stallFirst = false;
    return new Promise((resolve, reject) => {
      options.signal?.addEventListener("abort", () => reject(options.signal.reason));
      releaseStall = () => resolve({ json: async () => ({ version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 }) });
    });
  }
  if (heldManifests.has(path)) {
    return {
      json: () => new Promise((resolve, reject) => {
        heldManifests.get(path).promise.then(resolve, reject);
        options.signal?.addEventListener("abort", () => reject(options.signal.reason));
      }),
    };
  }
  if (path.endsWith("/manifest.json")) return { json: async () => ({ version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 }) };
  throw new TypeError("not found");
};

// ESP Web Tools' install dialog, as far as flasher-hooks.js patches it (its
// method and Lit state names), so the page's install hooks are installed.
class InstallDialog {
  async _initialize() {}
  async _confirmInstall() {}
  _startInstall() {}
  _renderProgress() {}
  _renderInstall() {}
}
for (const name of ["_state", "_installState"]) {
  const slot = Symbol(name);
  Object.defineProperty(InstallDialog.prototype, name, {
    configurable: true, get() { return this[slot]; }, set(value) { this[slot] = value; },
  });
}
let dialogDefined = true;   // whether ESP Web Tools' dialog module has defined its element
globalThis.customElements = {
  whenDefined: async () => {},
  get: (n) => (n === "ewt-install-dialog" && dialogDefined ? InstallDialog : undefined),
};

// Lets the page's promises and streams run until `cond` holds.
const until = async (cond, what) => {
  for (let i = 0; i < 1000 && !cond(); i++) await new Promise((resolve) => setImmediate(resolve));
  assert.ok(cond(), `never: ${what}`);
};

// The page's module script, loading while its first manifest stalls.
const pageLoaded = import(new URL("page.js", dir));

test("a stalled first manifest times out instead of keeping the installer off", async () => {
  try {
    await until(() => !stallFirst && el("board").options.length > 1, "the first manifest is requested");
    const select = el("board");
    const first = select.value;
    const other = select.options.find((o) => o.value !== first).value;
    // Another board's manifest comes in while the first is still pending.
    select.value = other;
    await select.dispatch("change");
    const [stalled] = timeouts;
    assert.ok(stalled.ms > 0 && stalled.ms <= 30000, `waits ${stalled.ms} ms`);
    stalled.controller.abort(new DOMException("timed out", "TimeoutError"));
    await until(() => !el("install-activate").disabled, "the installer comes on for the board now chosen");
    assert.equal(el("install-status").textContent, "", "no error for a board no longer chosen");
    // The chosen board's own manifest timing out says so.
    heldManifests.set(`firmware/${first}/manifest.json`, { promise: new Promise(() => {}) });
    select.value = first;
    const requested = timeouts.length;
    const changing = select.dispatch("change");
    await until(() => timeouts.length > requested, "the first board's manifest is requested again");
    timeouts.at(-1).controller.abort(new DOMException("timed out", "TimeoutError"));
    await changing;
    heldManifests.delete(`firmware/${first}/manifest.json`);
    assert.equal(el("install-activate").disabled, true);
    assert.match(el("install-status").textContent, /couldn't load the build/);
  } finally {
    releaseStall();
    await pageLoaded;
  }
  const select = el("board");
  select.value = select.options[0].value;
  await select.dispatch("change");
  assert.equal(el("install-activate").disabled, false);
});
const portSteps = () => ({ install: el("install-activate").disabled, token: el("send-token").disabled });

test("the installer and the token step stay off while the card holds or is closing a port", async (t) => {
  assert.deepEqual(portSteps(), { install: false, token: false });

  const port = new SerialPort();
  let connecting;
  let closing;
  t.after(async () => {
    // Gives the port back even after a failure, for the next test.
    port.opening?.resolve();
    await connecting;
    if (!el("settings-reload").hidden && !closing) closing = el("settings-connect").click();
    if (!closing) return;
    await until(() => port.closing || !port.isOpen, "the card closes the port");
    port.closing?.();
    await closing;
  });
  picks.push(port);
  connecting = el("settings-connect").click();
  await until(() => port.opening, "the card opens the port");
  assert.deepEqual(portSteps(), { install: true, token: true }, "while the card opens the port");
  port.opening.resolve();
  await connecting;
  assert.equal(el("settings-reload").hidden, false, "the card is connected");
  assert.deepEqual(portSteps(), { install: true, token: true }, "while the card is connected");

  closing = el("settings-connect").click();
  await until(() => port.closing, "the card closes the port");
  for (let i = 0; i < 20; i++) await new Promise((resolve) => setImmediate(resolve));
  assert.deepEqual(portSteps(), { install: true, token: true }, "until the close resolves");
  port.closing();
  await closing;
  assert.deepEqual(portSteps(), { install: false, token: false }, "once the port is closed");
});

test("the card can't take a port while the token goes out", async (t) => {
  let sending;
  const port = new SerialPort();
  t.after(async () => {
    port.opening?.reject(new Error("unplugged"));
    await sending;
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  picks.push(port);
  sending = el("send-token").click();
  await until(() => port.opening, "the token step opens the port");
  assert.equal(el("settings-connect").disabled, true);
  const asked = portRequests;
  await el("settings-connect").click();
  assert.equal(portRequests, asked, "the card asked for a port");
  assert.equal(el("install-activate").disabled, true);

  port.opening.reject(new Error("unplugged"));
  await sending;
  assert.equal(el("settings-connect").disabled, false);
});

test("a silent gadget's token goes to no other port", async (t) => {
  t.mock.timers.enable({ apis: ["setTimeout", "Date"] });
  // Two gadgets on the chip's own USB (one VID:PID each), both used by this page before.
  const usb = { usbVendorId: 0x303a, usbProductId: 0x1001 };
  const picked = new SerialPort(usb);
  const other = new SerialPort(usb);
  granted = [picked, other];
  t.after(() => { granted = []; });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  picks.push(picked);
  let done = false;
  const sending = el("send-token").click().then(() => { done = true; });
  await until(() => picked.opening, "the token step opens the picked port");
  picked.opening.resolve();
  // The picked gadget never answers: past the 25 s the page waits for it.
  for (let i = 0; i < 400 && !done; i++) {
    t.mock.timers.tick(100);
    for (let j = 0; j < 5; j++) await new Promise((resolve) => setImmediate(resolve));
    picked.closing?.();
    other.opening?.reject(new Error("not this one"));
  }
  await sending;
  assert.equal(other.opens, 0, "the token went to a port the user didn't pick");
  assert.equal(el("token-status").textContent, STRINGS.en["token.noAnswerTryOther"]);
});

test("the installer stays off until ESP Web Tools' install dialog is defined", async (t) => {
  // The button opens the port before the dialog that closes it: a dialog module that
  // didn't load (a deploy or rollback took it away) must not leave a port held open.
  const select = el("board");
  t.after(async () => {
    dialogDefined = true;
    await select.dispatch("change");
  });
  dialogDefined = false;
  await select.dispatch("change");
  assert.equal(el("install-activate").disabled, true, "off without the dialog");
  dialogDefined = true;
  await select.dispatch("change");
  assert.equal(el("install-activate").disabled, false, "on once it is defined");
});

test("the installer stays off until the selected board's manifest is in, and off without its minimum", async (t) => {
  // Before page.js runs (it waits for the first manifest) the button is off too.
  assert.match(html, /<button [^>]*id="install-activate"[^>]*\sdisabled[\s>]/);
  const select = el("board");
  const first = select.value;
  const other = select.options.find((o) => o.value !== first).value;
  t.after(async () => {
    select.value = first;
    await select.dispatch("change");
  });
  for (const [body, on] of [[{ version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 }, true], [{ version: "1.0.0" }, false]]) {
    const path = `firmware/${other}/manifest.json`;
    let answer;
    heldManifests.set(path, { promise: new Promise((resolve) => { answer = resolve; }) });
    select.value = other;
    const changing = select.dispatch("change");
    await until(() => el("install-activate").disabled, "the installer goes off");
    assert.equal(el("install").attributes.manifest, undefined, "ESP Web Tools has no manifest while it loads");
    answer(body);
    await changing;
    heldManifests.delete(path);
    assert.equal(el("install-activate").disabled, !on, JSON.stringify(body));
    assert.equal(el("install").attributes.manifest, on ? path : undefined, JSON.stringify(body));
    if (!on) assert.match(el("install-status").textContent, /couldn't load the build/);
    select.value = first;
    await select.dispatch("change");
    assert.equal(el("install-activate").disabled, false, "the first board's manifest is in");
    assert.equal(el("install-status").textContent, "", "its error is gone");
  }
});

test("the version read back is the one the installer wrote, not an older manifest the page loaded", async (t) => {
  // The page loaded the board's manifest for 1.0.0; a newer build (2.0.0) was
  // published before the installer fetched its own manifest and wrote it.
  const port = new SerialPort();
  port.version = "0.9.0";
  t.after(() => { port.opening?.resolve(); });
  const opened = port.open({ baudRate: 115200 });
  port.opening.resolve();
  await opened;   // the dialog holds the port
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  await dialog._confirmInstall();
  dialog._manifest = { version: "2.0.0", min_flash_bytes: 4 * 1024 * 1024 };
  dialog._startInstall(false);
  dialog._installState = { state: "writing", details: { percentage: 100 }, manifest: dialog._manifest };
  window.esploader = {
    DETECTED_FLASH_SIZES: { 0x18: "16MB" },
    readFlashId: async () => 0x180000,
    flashSizeBytes: () => 16 * 1024 * 1024,
    eraseFlash: async () => {},
    writeFlash: async () => {},
  };
  await window.esploader.writeFlash({});
  port.version = "2.0.0";
  // The dialog lets the port go and closes.
  port.isOpen = false;
  const closing = Promise.all((documentListeners.closed ?? []).map((fn) => fn({ target: { localName: "ewt-install-dialog" } })));
  await until(() => port.opening, "the page opens the port to read the version back");
  port.opening.resolve();
  for (let i = 0; i < 100 && !port.closing; i++) await new Promise((resolve) => setTimeout(resolve, 20));
  assert.ok(port.closing, "the page reads the version and gives the port back");
  port.closing();
  const said = () => el("install-status").textContent;
  for (let i = 0; i < 100 && !/runs|didn't take/.test(said()); i++) await new Promise((resolve) => setTimeout(resolve, 20));
  const status = said();
  // The token step that follows a matching version: the gadget is unplugged.
  for (let i = 0; i < 50 && !port.opening; i++) await new Promise((resolve) => setTimeout(resolve, 20));
  port.opening?.reject(new Error("unplugged"));
  await closing;
  assert.match(status, /runs 2\.0\.0/);
  assert.doesNotMatch(status, /didn't take/);
});
