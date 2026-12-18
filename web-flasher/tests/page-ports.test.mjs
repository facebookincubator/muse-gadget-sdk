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
let requestError = null;   // when set, the picker rejects with it
globalThis.SerialPort = SerialPort;
globalThis.window = { localStorage: null, SerialPort, addEventListener() {} };
Object.defineProperty(globalThis, "navigator", {
  configurable: true,
  value: {
    userAgent: "test", language: "en-US", languages: ["en-US"],
    serial: {
      requestPort: async () => {
        portRequests++;
        if (requestError) throw requestError;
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
const timeouts = new Map();   // signal -> { ms, controller }
AbortSignal.timeout = (ms) => {
  const controller = new AbortController();
  timeouts.set(controller.signal, { ms, controller });
  return controller.signal;
};
let stallFirst = true;
let releaseStall = () => {};
const fetches = [];   // what the page asked for, with the options that matter here
// The timeouts of each request for path, oldest first.
const timeoutsOf = (path) => fetches.filter((f) => f.path === path).map((f) => f.timeout);
globalThis.fetch = async (path, options = {}) => {
  fetches.push({ path, cache: options.cache, timeout: timeouts.get(options.signal) });
  if (path === "boards.json") return { ok: true, json: async () => JSON.parse(await readFile(new URL(path, dir), "utf8")) };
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

test("a stalled first manifest times out instead of keeping the installer off, and every JSON fetch revalidates", async () => {
  try {
    await until(() => !stallFirst && el("board").options.length > 1, "the first manifest is requested");
    const select = el("board");
    const first = select.value;
    const firstManifest = `firmware/${first}/manifest.json`;
    const other = select.options.find((o) => o.value !== first).value;
    // Another board's manifest comes in while the first is still pending.
    select.value = other;
    await select.dispatch("change");
    const [stalled] = timeoutsOf(firstManifest);
    assert.ok(stalled.ms > 0 && stalled.ms <= 30000, `waits ${stalled.ms} ms`);
    stalled.controller.abort(new DOMException("timed out", "TimeoutError"));
    await until(() => !el("install-activate").disabled, "the installer comes on for the board now chosen");
    assert.equal(el("install-status").textContent, "", "no error for a board no longer chosen");
    // The chosen board's own manifest timing out says so.
    heldManifests.set(firstManifest, { promise: new Promise(() => {}) });
    select.value = first;
    const changing = select.dispatch("change");
    await until(() => timeoutsOf(firstManifest).length > 1, "the first board's manifest is requested again");
    timeoutsOf(firstManifest).at(-1).controller.abort(new DOMException("timed out", "TimeoutError"));
    await changing;
    heldManifests.delete(firstManifest);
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
  // boards.json, build.json and each manifest are revalidated, each under its own timeout.
  for (const path of ["boards.json", "build.json"]) {
    const asked = fetches.filter((f) => f.path === path);
    assert.ok(asked.length, `${path} is requested`);
    for (const f of asked) assert.deepEqual([f.cache, Boolean(f.timeout)], ["no-cache", true], path);
  }
  const manifests = fetches.filter((f) => f.path.endsWith("/manifest.json"));
  assert.ok(manifests.length, "a manifest is requested");
  for (const f of manifests) assert.deepEqual([f.cache, Boolean(f.timeout)], ["no-cache", true], `${f.path} keeps its timeout`);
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

const STATUS_LINES = ["token-check", "install-status", "token-status", "settings-status"];

test("the status lines are polite live regions from the start, errors included", async (t) => {
  const input = el("token");
  t.after(async () => {
    input.value = "";
    await input.dispatch("input");
  });
  input.value = "mgst_not-a-token";
  await input.dispatch("input");
  assert.equal(el("token-check").className, "status error");
  for (const id of STATUS_LINES) {
    assert.equal(el(id).attributes.role, "status", id);
    assert.equal(el(id).attributes["aria-live"], undefined, `${id}: role="status" is polite on its own`);
  }
});

test("a status line that hasn't changed isn't written again, so it isn't announced again", async (t) => {
  const input = el("token");
  const check = el("token-check");
  let text = check.textContent;
  const writes = [];
  Object.defineProperty(check, "textContent", {
    configurable: true,
    get: () => text,
    set: (value) => { writes.push(value); text = value; },
  });
  t.after(async () => {
    delete check.textContent;
    check.textContent = text;
    input.value = "";
    await input.dispatch("input");
  });
  for (const typed of ["mgst_a", "mgst_ab"]) {
    input.value = typed;
    await input.dispatch("input");
  }
  assert.equal(writes.length, 1, JSON.stringify(writes));
  assert.match(writes[0], /isn't an SDK token/);
  input.value = "";
  await input.dispatch("input");
  assert.deepEqual(writes.slice(1), [""], "clearing the field clears the line once");
  assert.equal(check.className, "status", "a cleared line isn't an error");
});

test("install progress that shows the same lines writes the install status once", async (t) => {
  const status = el("install-status");
  const select = el("board");
  let text = status.textContent;
  const writes = [];
  Object.defineProperty(status, "textContent", {
    configurable: true,
    get: () => text,
    set: (value) => { writes.push(value); text = value; },
  });
  t.after(async () => {
    delete status.textContent;
    status.textContent = text;
    // A manifest that fails, then one that loads, clears the install status as the page does.
    const path = `firmware/${select.value}/manifest.json`;
    heldManifests.set(path, { promise: Promise.resolve({ version: "1.0.0" }) });
    await select.dispatch("change");
    heldManifests.delete(path);
    await select.dispatch("change");
    assert.equal(status.textContent, "");
  });
  const dialog = new InstallDialog();
  for (const percentage of [10, 20]) dialog._installState = { state: "writing", details: { percentage } };
  assert.equal(writes.length, 1, JSON.stringify(writes));
  assert.match(writes[0], /Don't unplug or touch the gadget/);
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

test("with Web Serial the token and settings cards show no unsupported note, and their buttons come on", async () => {
  assert.equal(el("token-unsupported").hidden, true);
  assert.equal(el("settings-unsupported").hidden, true);
  const ids = ["send-token", "check-version", "settings-connect"];
  for (const id of ids) {
    const [, , attrs] = [...html.matchAll(/<([a-z][\w-]*)\b([^>]*)>/g)].find(([, , a]) => a.includes(`id="${id}"`));
    assert.match(attrs, /\bdisabled\b/, `${id} starts disabled in the markup`);
  }
  await until(() => ids.every((id) => !el(id).disabled), "the page turns on the buttons the markup starts disabled");
});

// Waits by the clock, for what takes real time (a version read asks after 300 ms).
const untilClock = async (cond, what, ms = 5000) => {
  for (const end = Date.now() + ms; !cond() && Date.now() < end;) await new Promise((resolve) => setTimeout(resolve, 5));
  assert.ok(cond(), `never: ${what}`);
};
// A gadget that's there but never answers.
const quietPort = () => {
  const port = new SerialPort();
  port._writable = new WritableStream({ write() {} });
  return port;
};
const givesBack = async (port) => {
  await untilClock(() => port.closing, "the version read gives the port back");
  port.closing();
};
// Runs a version read out to its 20 s timeout on mocked timers (enabled before the read starts), then gives the port back.
const runsOut = async (t, port) => {
  for (let i = 0; i < 1000 && !port.closing; i++) {
    t.mock.timers.tick(50);
    await new Promise((resolve) => setImmediate(resolve));
  }
  assert.ok(port.closing, "the read runs out its time and gives the port back");
  port.closing();
};

test("Check version says why it couldn't open or read the port, and a later read with no answer doesn't repeat it", async (t) => {
  // An earlier test's token step may still hold its port.
  await until(() => !el("check-version").disabled, "nothing holds a port");
  const busyPort = new SerialPort();
  const lostPort = new SerialPort();
  const quiet = quietPort();
  let checking;
  t.after(async () => {
    t.mock.timers.reset();
    busyPort.opening?.reject(new Error("test over"));
    lostPort.opening?.reject(new Error("test over"));
    if (lostPort.isOpen) await givesBack(lostPort);
    quiet.opening?.resolve();
    if (quiet.isOpen) await givesBack(quiet);
    await checking;
  });
  picks.push(busyPort);
  checking = el("check-version").click();
  await until(() => busyPort.opening, "the version read opens the port");
  busyPort.opening.reject(new DOMException("Failed to open serial port.", "NetworkError"));
  await checking;
  assert.equal(
    el("token-status").textContent,
    "Couldn't open the port (Failed to open serial port). Close any other tab or program using it, then try again.",
  );
  assert.equal(el("token-status").className, "status error");
  assert.equal(el("check-version").disabled, false, "Check version is back");
  assert.equal(el("settings-connect").disabled, false, "Device settings can connect again");

  picks.push(lostPort);
  checking = el("check-version").click();
  await until(() => lostPort.opening, "the version read opens the port");
  lostPort.opening.resolve();
  lostPort.controller.error(new DOMException("The device has been lost.", "NetworkError"));
  await givesBack(lostPort);
  await checking;
  assert.equal(
    el("token-status").textContent,
    "Couldn't read the port (The device has been lost). Unplug the gadget, plug it back in and try again.",
  );
  assert.equal(el("token-status").className, "status error");

  t.mock.timers.enable({ apis: ["setTimeout", "Date"], now: Date.now() });
  picks.push(quiet);
  checking = el("check-version").click();
  await until(() => quiet.opening, "the version read opens the port");
  quiet.opening.resolve();
  await runsOut(t, quiet);
  await checking;
  t.mock.timers.reset();
  assert.match(el("token-status").textContent, /didn't report its version/);
  assert.doesNotMatch(el("token-status").textContent, /Couldn't/);
});

test("a read's failure stays with that read when another runs alongside it", async (t) => {
  // The buttons keep reads apart; this drives the installer's dialog directly so two overlap.
  await until(() => !el("check-version").disabled, "nothing holds a port");
  const quiet = quietPort();
  const gone = new SerialPort();   // its streams are gone: the dialog's read of it fails
  let checking;
  let closing;
  const closeDialog = () =>
    Promise.all((documentListeners.closed ?? []).map((fn) => fn({ target: { localName: "ewt-install-dialog" } })));
  t.after(async () => {
    t.mock.timers.reset();
    quiet.opening?.resolve();
    if (quiet.isOpen) await givesBack(quiet);
    await checking;
    await (closing ?? closeDialog());
  });
  t.mock.timers.enable({ apis: ["setTimeout", "Date"], now: Date.now() });
  picks.push(quiet);
  checking = el("check-version").click();
  await until(() => quiet.opening, "Check version opens its port");
  const dialog = new InstallDialog();
  dialog.port = gone;
  await dialog._initialize();
  quiet.opening.resolve();
  await runsOut(t, quiet);
  await checking;
  t.mock.timers.reset();
  assert.match(el("token-status").textContent, /didn't report its version/);
  assert.doesNotMatch(el("token-status").textContent, /Couldn't read/);
  closing = closeDialog();
  await closing;
});

test("after an install, a version read that can't open the port says why and keeps the install's advice", async (t) => {
  await until(() => !el("check-version").disabled, "nothing holds a port");
  const port = new SerialPort();
  let closing;
  t.after(async () => {
    port.opening?.reject(new Error("test over"));
    await closing;
  });
  const opened = port.open({ baudRate: 115200 });
  port.opening.resolve();
  await opened;   // the dialog holds the port
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  await dialog._confirmInstall();
  dialog._manifest = { version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 };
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
  // The dialog lets the port go and closes.
  port.isOpen = false;
  closing = Promise.all((documentListeners.closed ?? []).map((fn) => fn({ target: { localName: "ewt-install-dialog" } })));
  await until(() => port.opening, "the page opens the port to read the version back");
  port.opening.reject(new DOMException("Failed to open serial port.", "NetworkError"));
  await closing;
  assert.equal(
    el("install-status").textContent,
    "The firmware is written, but this page couldn't check the gadget's version (Failed to open serial port). " +
      "Unplug the gadget, plug it back in, then use Check version under “Already installed?”.",
  );
  assert.equal(el("install-status").className, "status error");
});

test("a read that fails while a write is stuck shows at once, and Check version waits for the write", async (t) => {
  await until(() => !el("check-version").disabled, "nothing holds a port");
  const port = new SerialPort();
  let release;
  port._writable = new WritableStream({ write: () => new Promise((resolve) => { release = resolve; }) });
  let checking;
  t.after(async () => {
    port.opening?.reject(new Error("test over"));
    release?.();
    if (port.isOpen) await givesBack(port);
    await checking;
  });
  picks.push(port);
  checking = el("check-version").click();
  await until(() => port.opening, "the version read opens the port");
  port.opening.resolve();
  await untilClock(() => release, "the version read asks");
  port.controller.error(new DOMException("The device has been lost.", "NetworkError"));
  await untilClock(() => /Couldn't read/.test(el("token-status").textContent), "the read failure shows");
  assert.equal(
    el("token-status").textContent,
    "Couldn't read the port (The device has been lost). Unplug the gadget, plug it back in and try again.",
  );
  assert.equal(el("check-version").disabled, true, "the port stays reserved while the write is out");
  release();
  await givesBack(port);
  await checking;
  assert.equal(el("check-version").disabled, false, "Check version is back once the write has settled");
  assert.match(el("token-status").textContent, /Couldn't read the port/);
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

test("a cancelled picker leaves its status alone, any other picker failure says why", async () => {
  try {
    el("token").value = `mgst_${"a".repeat(42)}A`;
    await el("token").dispatch("input");
    await until(() => !el("send-token").disabled && !el("check-version").disabled && !el("settings-connect").disabled,
      "the buttons that ask for a port are on");
    for (const [button, status] of [["send-token", "token-status"], ["check-version", "token-status"], ["settings-connect", "settings-status"]]) {
      el(status).textContent = "unchanged";
      requestError = Object.assign(new Error("No port selected"), { name: "NotFoundError" });
      const asked = portRequests;
      await el(button).click();
      assert.equal(portRequests, asked + 1, `${button} asks for a port`);
      assert.equal(el(status).textContent, "unchanged", `${button}: cancelling says nothing`);
      requestError = Object.assign(new Error("blocked"), { name: "SecurityError" });
      await el(button).click();
      assert.match(el(status).textContent, /Couldn't open the port picker \(blocked\)/, button);
      assert.equal(el(status).className, "status error", button);
    }
    assert.equal(el("settings-reload").hidden, true, "the card stays disconnected");
  } finally {
    requestError = null;
  }
});
