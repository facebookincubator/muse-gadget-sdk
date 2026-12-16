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

// The page's own script (page.js), on a minimal DOM built from index.html's
// elements as page-ports.test.mjs builds it: when the board picker and the
// actions that take a port are off while a serial port is in use.

import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";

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
// console answers ">status" and ">version".
const STATUS = { board: "Test board", device: { name: "MuseGadget-test", fw: "test", sleep: 0, brightness: 80, volume: 70, mic_gain: 30, speaker: true } };
class SerialPort extends EventTarget {
  constructor() {
    super();
    this.version = "1.0.0";
    this.isOpen = false;
    this.opening = null;   // { resolve, reject } while open() waits
    this.closing = null;   // resolves a waiting close()
    this.streams();
  }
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
  getInfo() { return {}; }
}

// The port the user picks next, if any (a promise: the picker answers when it settles).
const picks = [];
globalThis.SerialPort = SerialPort;
globalThis.window = { localStorage: null, SerialPort, addEventListener() {} };
Object.defineProperty(globalThis, "navigator", {
  configurable: true,
  value: {
    userAgent: "test", language: "en-US", languages: ["en-US"],
    serial: {
      requestPort: async () => {
        if (!picks.length) throw Object.assign(new Error("No port selected"), { name: "NotFoundError" });
        return await picks.shift();
      },
    },
  },
});
AbortSignal.timeout = () => new AbortController().signal;
globalThis.fetch = async (path) => {
  if (path === "boards.json") return { ok: true, json: async () => JSON.parse(await readFile(new URL(path, dir), "utf8")) };
  if (path.endsWith("/manifest.json")) return { ok: true, json: async () => ({ version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 }) };
  throw new TypeError("not found");
};

// ESP Web Tools' install dialog, as far as flasher-hooks.js patches it.
class InstallDialog {
  localName = "ewt-install-dialog";
  async _initialize() {}
  // To install, it closes the port and esptool opens it again.
  async _confirmInstall() {
    this.installs = (this.installs ?? 0) + 1;
    await this.port.close();
    await this.port.open({ baudRate: 115200 });
  }
  _startInstall() {}
  _renderProgress() {}
  _renderInstall() {}
  // Its X, or the page, closes it: the page hears it close once its closing animation is over.
  _closeDialog() {
    this.closeCalls = (this.closeCalls ?? 0) + 1;
    this.closedByPage = Promise.resolve(this.closeAnimation).then(() => dialogClosed(this));
  }
}
for (const name of ["_state", "_installState"]) {
  const slot = Symbol(name);
  Object.defineProperty(InstallDialog.prototype, name, {
    configurable: true, get() { return this[slot]; }, set(value) { this[slot] = value; },
  });
}
globalThis.customElements = {
  whenDefined: async () => {},
  get: (n) => (n === "ewt-install-dialog" ? InstallDialog : undefined),
};

// Lets the page's promises, streams and timers run until `cond` holds.
const until = async (cond, what, ms = 5000) => {
  for (const end = Date.now() + ms; !cond() && Date.now() < end;) await new Promise((resolve) => setTimeout(resolve, 1));
  assert.ok(cond(), `never: ${what}`);
};
// Nothing left holding a port from an earlier test.
const idle = () => until(
  () => !el("check-version").disabled && !el("install-activate").disabled && !el("board").disabled,
  "the page is idle",
);
// The page hears the install dialog close (after ESP Web Tools' own listener has started closing its port).
const dialogClosed = (dialog) => Promise.all((documentListeners.closed ?? []).map((fn) => fn({ target: dialog })));
// Something redraws the page meanwhile (a language switch, a settings field).
const redraw = () => el("set-brightness").dispatch("input");
// After a test, gives the port back and answers whatever the page still waits on
// (opens fail, closes finish) until `pending` settles, so a failure can't hold the next test.
const settle = async (port, pending, closing) => {
  port.opening?.reject(new Error("test over"));
  if (port.isOpen && !closing) closing = port.close();
  let done = false;
  Promise.all([pending, closing]).finally(() => { done = true; });
  for (const end = Date.now() + 5000; !done && Date.now() < end;) {
    port.opening?.reject(new Error("test over"));
    port.closing?.();
    await new Promise((resolve) => setTimeout(resolve, 5));
  }
};
// ESP Web Tools' button, and its Try Again after a cancelled picker, run the same steps
// (vendor/esp-web-tools/install-button.js): ask for a port, open it, then make the dialog.
// None of it goes through the page's own button: these tests never click it.
const openForInstall = async (port) => {
  picks.push(port);
  const picked = await navigator.serial.requestPort();
  const opening = picked.open({ baudRate: 115200, bufferSize: 8192 });
  return { picked, opening };
};

// A port that refuses as Web Serial does: open() while it's open, opening or closing, and close()
// while another close() is pending.
const strictPort = () => {
  const port = new SerialPort();
  port.open = function (...options) {
    if (this.isOpen || this.closing) return Promise.reject(new DOMException("The port is already open.", "InvalidStateError"));
    if (this.opening) return Promise.reject(new DOMException("A call to open() is already in progress.", "InvalidStateError"));
    return SerialPort.prototype.open.apply(this, options);
  };
  port.closes = 0;
  port.close = function () {
    this.closes++;
    if (this.closing) return Promise.reject(new DOMException("A call to close() is already in progress.", "InvalidStateError"));
    return SerialPort.prototype.close.call(this);
  };
  return port;
};
// An install on `port` up to the firmware written; resolves to its dialog.
const install = async (port) => {
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  dialog._manifest = { version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 };
  dialog._startInstall(false);
  window.esploader = {
    DETECTED_FLASH_SIZES: { 0x18: "16MB" },
    readFlashId: async () => 0x180000,
    flashSizeBytes: () => 16 * 1024 * 1024,
    eraseFlash: async () => {},
    writeFlash: async () => {},
  };
  await window.esploader.writeFlash({});
  return dialog;
};
// What Save log would download.
const savedLog = async () => {
  let saved;
  URL.createObjectURL = (blob) => { saved = blob; return "blob:log"; };
  URL.revokeObjectURL = () => {};
  await el("save-log").click();
  return saved.text();
};
// Waits for `promise`, but no longer than `ms`.
const atMost = (promise, ms) => {
  let timer;
  return Promise.race([promise, new Promise((resolve) => { timer = setTimeout(resolve, ms); })]).finally(() => clearTimeout(timer));
};
const pause = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
// Whether `promise` has settled by now.
const settledNow = (promise) => Promise.race([promise.then(() => true, () => true), pause(0).then(() => false)]);
const PORT_ACTIONS = ["board", "install-activate", "send-token", "check-version", "settings-connect"];
const actionsOn = () => PORT_ACTIONS.every((id) => !el(id).disabled);

await import(new URL("page.js", dir));
const { DeviceSettingsSession } = await import(new URL("device-settings.js", dir));

test("a port picker holds the board from its call until it's cancelled, or the port it gave fails to open", async (t) => {
  await idle();
  const port = new SerialPort();
  let pick;
  t.after(() => {
    pick?.(port);
    port.opening?.reject(new Error("test over"));
  });
  const cancelled = navigator.serial.requestPort();
  assert.equal(el("board").disabled, true, "while the picker is open");
  await assert.rejects(cancelled, { name: "NotFoundError" });
  assert.equal(el("board").disabled, false, "after a cancel");

  picks.push(new Promise((resolve) => { pick = resolve; }));
  const asking = navigator.serial.requestPort();
  await redraw();
  assert.equal(el("board").disabled, true, "while the picker is open");
  pick(port);
  const opening = (await asking).open({ baudRate: 115200, bufferSize: 8192 });
  await redraw();
  assert.equal(el("board").disabled, true, "while the port opens");
  assert.ok(port.opening, "the port is opening");
  port.opening.reject(new DOMException("Failed to open serial port.", "NetworkError"));
  await assert.rejects(opening, { name: "NetworkError" });
  assert.equal(el("board").disabled, false, "after a failed open, which leaves nothing to close");

  // A port something else has open: the open fails with its streams still there.
  const taken = new SerialPort();
  taken.isOpen = true;
  const { opening: reopening } = await openForInstall(taken);
  assert.equal(el("board").disabled, true, "while the taken port opens");
  taken.opening.reject(new DOMException("The port is already open.", "InvalidStateError"));
  await assert.rejects(reopening, { name: "InvalidStateError" });
  assert.equal(el("board").disabled, false, "after any failed open");
});

test("an install's port holds the board from its picker until it has closed, through redraws, with no button click", async (t) => {
  await idle();
  const port = new SerialPort();
  let closing;
  let closed;
  t.after(() => settle(port, closed, closing));
  const { picked, opening } = await openForInstall(port);
  assert.equal(picked, port);
  await redraw();
  assert.equal(el("board").disabled, true, "while the port opens");
  assert.ok(port.opening, "the port is opening");
  port.opening.resolve();
  await opening;
  await redraw();
  assert.equal(el("board").disabled, true, "the port is open; the dialog hasn't connected yet");

  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  assert.equal(el("board").disabled, true, "the dialog has connected");

  // The page waits for the port to close by checking its streams.
  let checks = 0;
  const readable = Object.getOwnPropertyDescriptor(SerialPort.prototype, "readable").get;
  Object.defineProperty(port, "readable", { configurable: true, get() { checks++; return readable.call(this); } });
  // Closed before confirming.
  closing = port.close();
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "the dialog closed before confirming");
  await until(() => checks >= 2, "the page waits for the port to close");
  await redraw();
  assert.equal(el("board").disabled, true, "until the port has closed");

  assert.ok(port.closing, "ESP Web Tools closes the port");
  port.closing();
  await closing;
  await closed;
  assert.equal(el("board").disabled, false, "once the port has closed");
  assert.match(el("install-status").textContent, /Nothing was installed/);
});

test("one install at a time, and a second dialog closing leaves the first run alone", async (t) => {
  await idle();
  const first = new SerialPort();
  const second = new SerialPort();
  let closingFirst;
  let closedFirst;
  let closingSecond;
  let closedSecond;
  t.after(async () => {
    await settle(second, closedSecond, closingSecond);
    await settle(first, closedFirst, closingFirst);
  });
  const { opening } = await openForInstall(first);
  assert.equal(el("install-activate").disabled, true, "while the first port opens");
  first.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = first;
  await dialog._initialize();
  assert.equal(el("install-activate").disabled, true, "while the first dialog is up");

  // A second attempt anyway, as ESP Web Tools' late Try Again makes one: it gets no port.
  picks.push(second);
  assert.equal(await navigator.serial.requestPort(), null, "a second attempt gets no port");
  assert.equal(picks.splice(0).length, 1, "and no picker opened");
  // A second dialog anyway, on a port that skipped the picker: it fails before it connects.
  const openingSecond = second.open({ baudRate: 115200 });
  second.opening.resolve();
  await openingSecond;
  const failed = new InstallDialog();
  failed.port = second;
  failed._state = "ERROR";
  await failed._initialize();
  closingSecond = second.close();
  closedSecond = dialogClosed(failed);
  second.closing();
  await closingSecond;
  await closedSecond;
  assert.equal(el("board").disabled, true, "the first run still holds the board");

  closingFirst = first.close();
  closedFirst = dialogClosed(dialog);
  first.closing();
  await closingFirst;
  await closedFirst;
  assert.match(el("install-status").textContent, /Nothing was installed/, "the first run is the one cleaned up");
  assert.equal(el("board").disabled, false, "nothing is left holding the board");
  assert.equal(el("install-activate").disabled, false);
});

test("a dialog that fails before it connects holds the board until its port has closed", async (t) => {
  await idle();
  const port = new SerialPort();
  let closing;
  let closed;
  t.after(() => settle(port, closed, closing));
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  // Its manifest didn't load: the dialog shows an error and never connects.
  const dialog = new InstallDialog();
  dialog.port = port;
  dialog._state = "ERROR";
  await dialog._initialize();
  closing = port.close();
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "while the port closes");
  assert.ok(port.closing, "ESP Web Tools closes the port");
  port.closing();
  await closing;
  await closed;
  assert.equal(el("board").disabled, false, "once the port has closed");
});

test("the board stays put until the port's close has settled, even once its streams are gone", async (t) => {
  await idle();
  const port = new SerialPort();
  let closing;
  let closed;
  t.after(() => settle(port, closed, closing));
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  dialog._state = "ERROR";
  await dialog._initialize();
  let checks = 0;
  const readable = Object.getOwnPropertyDescriptor(SerialPort.prototype, "readable").get;
  Object.defineProperty(port, "readable", { configurable: true, get() { checks++; return readable.call(this); } });
  closing = port.close();
  port.isOpen = false;   // Web Serial has cleared both streams; the close hasn't settled yet
  closed = dialogClosed(dialog);
  await until(() => checks >= 1, "the page checks the port");
  await redraw();
  assert.equal(el("board").disabled, true, "while the close is still settling");
  assert.ok(port.closing, "ESP Web Tools' close is pending");
  port.closing();
  await closing;
  await closed;
  assert.equal(el("board").disabled, false, "once the close has settled");
});

test("a dialog closed before it connects gives the board back once the page has tried to close a port that won't", async (t) => {
  await idle();
  const port = new SerialPort();
  port.close = () => Promise.reject(new DOMException("The port is locked.", "InvalidStateError"));
  let closed;
  t.after(async () => {
    port.opening?.reject(new Error("test over"));
    await closed;
  });
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  dialog._state = "ERROR";
  await dialog._initialize();
  await assert.rejects(port.close(), { name: "InvalidStateError" }, "ESP Web Tools' own close fails");
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "while the page waits for the port to close");
  await closed;   // the page waits 2 s, then tries closing it itself
  assert.equal(el("board").disabled, false, "once the page has tried");
});

test("an install run whose port didn't come through the picker still holds the board", async (t) => {
  await idle();
  const port = new SerialPort();
  let closed;
  t.after(() => settle(port, closed));
  const opening = port.open({ baudRate: 115200 });
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  await redraw();
  assert.equal(el("board").disabled, true, "while the dialog holds the port");
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "while the page waits for the port to close");
  const closing = port.close();
  port.closing();
  await closing;
  await closed;
  assert.equal(el("board").disabled, false, "once the page is done with the port");
});

test("a finished install holds the board through the version read back and the token send, and says why the send failed", async (t) => {
  await idle();
  const port = new SerialPort();
  let closing;
  let closed;
  t.after(() => settle(port, closed, closing));
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  const confirming = dialog._confirmInstall();
  await until(() => port.closing, "the dialog closes the port to install");
  port.closing();
  await until(() => port.opening, "esptool opens the port again");
  await redraw();
  assert.equal(el("board").disabled, true, "between the dialog's close and esptool's open");
  port.opening.resolve();
  await confirming;
  dialog._manifest = { version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 };
  dialog._startInstall(false);
  let finishWrite;
  window.esploader = {
    DETECTED_FLASH_SIZES: { 0x18: "16MB" },
    readFlashId: async () => 0x180000,
    flashSizeBytes: () => 16 * 1024 * 1024,
    eraseFlash: async () => {},
    writeFlash: () => new Promise((resolve) => { finishWrite = resolve; }),
  };
  const writing = window.esploader.writeFlash({});
  await until(() => finishWrite, "esptool writes");
  await redraw();
  assert.equal(el("board").disabled, true, "while it writes");
  finishWrite();
  await writing;
  // esptool lets the port go, and the dialog opens it again before it closes.
  const lettingGo = port.close();
  port.closing();
  await lettingGo;
  await redraw();
  assert.equal(el("board").disabled, true, "after esptool lets the port go");
  const reopening = port.open({ baudRate: 115200 });
  port.opening.resolve();
  await reopening;

  // The page waits for the port to close by checking its streams; it closes while the page waits.
  let checks = 0;
  const readable = Object.getOwnPropertyDescriptor(SerialPort.prototype, "readable").get;
  Object.defineProperty(port, "readable", { configurable: true, get() { checks++; return readable.call(this); } });
  closing = port.close();
  closed = dialogClosed(dialog);
  await until(() => checks >= 1, "the page waits for the port to close");
  assert.ok(port.closing, "ESP Web Tools closes the port");
  port.closing();
  await closing;
  await redraw();
  assert.equal(el("board").disabled, true, "the installer's port has closed; the read-back is next");
  await until(() => port.opening, "the page opens the port to read the version back");
  await redraw();
  assert.equal(el("board").disabled, true, "while the version is read back");
  port.opening.resolve();
  await until(() => port.closing, "the read-back gives the port back");
  port.closing();
  await until(() => port.opening, "the token step opens the port");
  await redraw();
  assert.equal(el("board").disabled, true, "while the token goes out");
  port.opening.reject(new DOMException("Failed to open serial port.", "NetworkError"));
  await closed;
  assert.equal(el("board").disabled, false, "once the install's last step is over");
  assert.equal(
    el("install-status").textContent,
    "1.0.0 is installed and checked, but your SDK token didn't go through: Couldn't open the port (Failed to open serial port). "
      + "Close any other tab or program using it, or unplug the gadget and plug it back in, then try again.",
  );
});

test("the board is off while a token goes out and while a version read holds the port", async (t) => {
  await idle();
  const tokenPort = new SerialPort();
  const readPort = new SerialPort();
  let sending;
  let checking;
  t.after(async () => {
    tokenPort.opening?.reject(new Error("test over"));
    await sending;
    readPort.opening?.resolve();
    if (checking && readPort.isOpen) {
      await until(() => readPort.closing, "the version read gives the port back");
      readPort.closing();
    }
    await checking;
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");

  picks.push(tokenPort);
  sending = el("send-token").click();
  await until(() => tokenPort.opening, "the token step opens the port");
  assert.equal(el("board").disabled, true, "while the token goes out");
  tokenPort.opening.reject(new Error("unplugged"));
  await sending;
  assert.equal(el("board").disabled, false, "after the token step");

  picks.push(readPort);
  checking = el("check-version").click();
  await until(() => readPort.opening, "the version read opens the port");
  assert.equal(el("board").disabled, true, "while the version read opens the port");
  readPort.opening.resolve();
  await until(() => readPort.closing, "the version read gives the port back");
  assert.equal(el("board").disabled, true, "until the port has closed");
  readPort.closing();
  await checking;
  assert.equal(el("board").disabled, false, "once the version read is over");
  assert.match(el("token-status").textContent, /runs 1\.0\.0/);
});

// The five controls that take a port.
// A token send first writes a lone newline, ending a command an earlier send left half-written.
const isFlush = (bytes) => new TextDecoder().decode(bytes) === "\n";
const PORT_CONTROLS = ["board", "install-activate", "send-token", "check-version", "settings-connect"];
const DISCONNECTED = "Couldn't read the port: the connection dropped as soon as the port opened. Unplug the gadget, plug it back in and try again.";

test("a token send whose gadget goes away before it can read says so at once, and keeps the port controls off until its close settles", async (t) => {
  await idle();
  const port = new SerialPort();
  let sending;
  // A close still pending is the send's own: settle() would start another.
  t.after(() => { port.closing?.(); return settle(port, sending); });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  // Unplugged right after it opens: there's no stream to read.
  Object.defineProperty(port, "readable", { configurable: true, get: () => null });
  picks.push(port);
  sending = el("send-token").click();
  await until(() => port.opening, "the token step opens the port");
  port.opening.resolve();
  await until(() => port.closing, "the send closes the port it opened");
  await redraw();
  assert.equal(el("token-status").textContent, DISCONNECTED, "said before the close settles");
  assert.equal(el("token-status").className, "status error");
  for (const id of PORT_CONTROLS) assert.equal(el(id).disabled, true, `${id} stays off while the port closes`);
  port.closing();
  await sending;
  for (const id of PORT_CONTROLS) assert.equal(el(id).disabled, false, `${id} comes back once it has closed`);
  assert.equal(el("token-status").textContent, DISCONNECTED);
});

test("a token send reads on past a framing error, logs it, and says Done", async (t) => {
  await idle();
  const encode = (text) => new TextEncoder().encode(text);
  let controller;
  let stream = null;
  let garbled = false;
  // The line garbles as the token goes out; the browser's next stream carries the gadget's answer.
  const port = {
    isOpen: false, closes: 0,
    async open() {
      this.isOpen = true;
      stream = new ReadableStream({ start: (c) => { controller = c; } });
      this.writable = new WritableStream({
        write: (bytes) => {
          if (isFlush(bytes) || garbled) return;
          garbled = true;
          controller.error(new DOMException("Framing error.", "FramingError"));
          stream = new ReadableStream({ start: (c) => c.enqueue(encode("@sdk_token ok\r\n")) });
        },
      });
    },
    get readable() { return this.isOpen ? stream : null; },
    async setSignals() {},
    async close() {
      this.closes++;
      this.isOpen = false;
    },
    getInfo() { return {}; },
  };
  const { createObjectURL, revokeObjectURL } = URL;
  t.after(() => Object.assign(URL, { createObjectURL, revokeObjectURL }));
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  picks.push(port);
  await el("send-token").click();
  assert.equal(el("token-status").textContent, "Done. The gadget restarts with your token; set it up in the Muse app.");
  assert.equal(port.closes, 1);
  let saved;
  URL.createObjectURL = (blob) => { saved = blob; return "blob:log"; };
  URL.revokeObjectURL = () => {};
  await el("save-log").click();
  assert.match(await saved.text(), /\[token\] read error, reading on: FramingError \(Framing error\.\)/);
});

test("a token send logs its first three recoverable read errors, then how many more", async (t) => {
  await idle();
  const encode = (text) => new TextEncoder().encode(text);
  let controller;
  let stream = null;
  let broken = 0;
  // As the token goes out the line breaks, and the next three streams are broken too; the fourth carries the answer.
  const port = {
    isOpen: false,
    async open() {
      this.isOpen = true;
      stream = new ReadableStream({ start: (c) => { controller = c; } });
      this.writable = new WritableStream({
        write: (bytes) => {
          if (isFlush(bytes) || broken) return;
          broken = 1;
          controller.error(new DOMException("Break received.", "BreakError"));
          stream = null;
        },
      });
    },
    get readable() {
      if (!this.isOpen) return null;
      stream ??= new ReadableStream({
        start: (c) => {
          if (broken++ < 4) c.error(new DOMException("Break received.", "BreakError"));
          else c.enqueue(encode("@sdk_token ok\r\n"));
        },
      });
      const current = stream;
      if (broken <= 4) stream = null;
      return current;
    },
    async setSignals() {},
    async close() { this.isOpen = false; },
    getInfo() { return {}; },
  };
  const { createObjectURL, revokeObjectURL } = URL;
  t.after(() => Object.assign(URL, { createObjectURL, revokeObjectURL }));
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  picks.push(port);
  await el("send-token").click();
  assert.equal(el("token-status").textContent, "Done. The gadget restarts with your token; set it up in the Muse app.");
  let saved;
  URL.createObjectURL = (blob) => { saved = blob; return "blob:log"; };
  URL.revokeObjectURL = () => {};
  await el("save-log").click();
  const text = await saved.text();
  assert.equal(text.match(/\[token\] read error, reading on: BreakError \(Break received\.\)/g)?.length, 3, text);
  assert.match(text, /\[token\] 1 more read error, read on the same way/);
});

const STALLED = "The gadget stored your token, but the serial port is stuck. Unplug the gadget to release it, then plug it back in and set it up in the Muse app.";

test("a paced retry stuck as the first command's ok arrives shows Done at once, then that the port is stuck, with the port controls off until the write settles", async (t) => {
  await idle();
  const select = el("board");
  const first = select.value;
  select.value = "muse-sensecap-watcher";   // paced: 32-byte chunks
  await select.dispatch("change");
  await idle();
  const port = new SerialPort();
  const realSetTimeout = globalThis.setTimeout;
  let finishWrite = null;
  let sending;
  t.after(async () => {
    globalThis.setTimeout = realSetTimeout;
    finishWrite?.();
    port.closing?.();
    await settle(port, sending);
    select.value = first;
    await select.dispatch("change");
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  // The send's 25 s deadline, and nothing shorter, comes after 400 ms.
  globalThis.setTimeout = (fn, ms, ...args) => realSetTimeout(fn, ms > 10000 ? 400 : ms, ...args);
  picks.push(port);
  sending = el("send-token").click();
  await until(() => port.opening, "the token step opens the port");
  port.opening.resolve();
  // The bridge takes the first command's chunks, but the retry's first chunk sticks.
  const sizes = [];
  port._writable = new WritableStream({
    write: (bytes) => {
      if (isFlush(bytes)) return undefined;
      sizes.push(bytes.length);
      return sizes.length === 3 ? new Promise((resolve) => { finishWrite = resolve; }) : undefined;
    },
  });
  await until(() => finishWrite, "the retry sticks", 8000);
  assert.deepEqual(sizes, [32, 29, 32], "the commands go out paced");
  port.controller.enqueue(new TextEncoder().encode("@sdk_token ok\r\n"));   // the first command's answer, late
  await until(() => el("token-status").className === "status ok", "the answer is shown");
  assert.equal(el("token-status").textContent, "Done. The gadget restarts with your token; set it up in the Muse app.");
  assert.equal(port.closing, null, "before the send has let the port go");
  await until(() => el("token-status").textContent === STALLED, "at the deadline, the stuck port is told");
  assert.equal(el("token-status").className, "status error");
  await redraw();
  for (const id of PORT_CONTROLS) assert.equal(el(id).disabled, true, `${id} stays off while the write is stuck`);
  finishWrite();
  await until(() => port.closing, "the send closes the port once the write has settled");
  port.closing();
  await sending;
  for (const id of PORT_CONTROLS) assert.equal(el(id).disabled, false, `${id} comes back once the port has closed`);
  assert.equal(el("token-status").textContent, "Done. The gadget restarts with your token; set it up in the Muse app.");
});

// Runs an install through its version read back, with no checks. Resolves once the
// token step is opening the port, to { closed }: the page's handling of the dialog's close.
async function installUntilTokenStep(port) {
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  const confirming = dialog._confirmInstall();
  await until(() => port.closing, "the dialog closes the port to install");
  port.closing();
  await until(() => port.opening, "esptool opens the port again");
  port.opening.resolve();
  await confirming;
  dialog._manifest = { version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 };
  dialog._startInstall(false);
  window.esploader = {
    DETECTED_FLASH_SIZES: { 0x18: "16MB" },
    readFlashId: async () => 0x180000,
    flashSizeBytes: () => 16 * 1024 * 1024,
    eraseFlash: async () => {},
    writeFlash: async () => {},
  };
  await window.esploader.writeFlash({});
  const lettingGo = port.close();
  port.closing();
  await lettingGo;
  const reopening = port.open({ baudRate: 115200 });
  port.opening.resolve();
  await reopening;
  const closing = port.close();
  const closed = dialogClosed(dialog);
  port.closing();
  await closing;
  await until(() => port.opening, "the page opens the port to read the version back");
  port.opening.resolve();
  await until(() => port.closing, "the read-back gives the port back");
  port.closing();
  await until(() => port.opening, "the token step opens the port");
  return { closed };
}

test("after an install, a stalled token write is told at once in the install's words, and holds the board until it settles", async (t) => {
  await idle();
  const port = new SerialPort();
  let closed;
  let finishWrite;
  const realSetTimeout = globalThis.setTimeout;
  t.after(() => {
    globalThis.setTimeout = realSetTimeout;
    finishWrite?.();
    return settle(port, closed);
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  ({ closed } = await installUntilTokenStep(port));
  // The token send's 25 s deadline, and nothing shorter, comes after 50 ms.
  globalThis.setTimeout = (fn, ms, ...args) => realSetTimeout(fn, ms > 10000 ? 50 : ms, ...args);
  port.opening.resolve();
  port._writable = new WritableStream({
    write: (bytes) => (isFlush(bytes) ? undefined : new Promise((resolve) => { finishWrite = resolve; })),
  });
  await until(() => finishWrite, "the token goes out");
  await until(() => el("install-status").className === "status error", "the stall is told");
  assert.equal(
    el("install-status").textContent,
    "1.0.0 is installed and checked, but your SDK token didn't go through: "
      + "The serial write stalled. Unplug the gadget to release the port, then plug it back in and retry.",
  );
  await redraw();
  assert.equal(el("board").disabled, true, "the stuck write still holds the port");
  assert.equal(port.closing, null, "and the port isn't closed yet");
  finishWrite();
  await until(() => port.closing, "the send closes the port once the write has settled");
  port.closing();
  await closed;
  assert.equal(el("board").disabled, false, "once the port has closed");
});

test("after an install, an answer during a stuck write says Done at once, then that the port is stuck, never that the token didn't go through", async (t) => {
  await idle();
  const port = new SerialPort();
  let closed;
  let finishWrite;
  const realSetTimeout = globalThis.setTimeout;
  t.after(() => {
    globalThis.setTimeout = realSetTimeout;
    finishWrite?.();
    port.closing?.();
    return settle(port, closed);
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  ({ closed } = await installUntilTokenStep(port));
  // The token send's 25 s deadline, and nothing shorter, comes after 300 ms.
  globalThis.setTimeout = (fn, ms, ...args) => realSetTimeout(fn, ms > 10000 ? 300 : ms, ...args);
  port.opening.resolve();
  port._writable = new WritableStream({
    write: (bytes) => (isFlush(bytes) ? undefined : new Promise((resolve) => { finishWrite = resolve; })),
  });
  await until(() => finishWrite, "the token goes out");
  port.controller.enqueue(new TextEncoder().encode("@sdk_token ok\r\n"));
  await until(() => el("install-status").className === "status ok", "the answer is shown");
  assert.equal(el("install-status").textContent, "Done. The gadget runs 1.0.0 and restarts with your token; set it up in the Muse app.");
  await until(() => el("install-status").textContent === STALLED, "at the deadline, the stuck port is told");
  await redraw();
  assert.equal(el("board").disabled, true, "the stuck write still holds the port");
  finishWrite();
  await until(() => port.closing, "the send closes the port once the write has settled");
  port.closing();
  await closed;
  assert.equal(el("board").disabled, false);
  assert.equal(el("install-status").textContent, "Done. The gadget runs 1.0.0 and restarts with your token; set it up in the Muse app.");
});

test("a refusal during a stuck write stays in view past the deadline, with the unplug advice after it, for Send token and after an install", async (t) => {
  const REFUSED = "The gadget couldn't store the token (error storage).";
  const STUCK_TOO = "The serial port is stuck too: unplug the gadget to release it, then plug it back in and try again.";
  const realSetTimeout = globalThis.setTimeout;
  const ports = [];
  let pending = [];
  t.after(async () => {
    globalThis.setTimeout = realSetTimeout;
    for (const port of ports) {
      port.finishWrite?.();
      port.closing?.();
    }
    await Promise.all(ports.map((port, i) => settle(port, pending[i])));
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  // Runs one send on `port` (already opening) to its end: the first write sticks, the gadget refuses the token
  // while it's out, the deadline passes, then the write settles.
  const refuse = async (port, statusEl, before, done) => {
    globalThis.setTimeout = (fn, ms, ...args) => realSetTimeout(fn, ms > 10000 ? 300 : ms, ...args);
    port.opening.resolve();
    port._writable = new WritableStream({
      write: (bytes) => (isFlush(bytes) ? undefined : new Promise((resolve) => { port.finishWrite = resolve; })),
    });
    await until(() => port.finishWrite, "the token goes out");
    port.controller.enqueue(new TextEncoder().encode("@sdk_token error storage\r\n"));
    await until(() => el(statusEl).textContent === `${before}${REFUSED}`, "the refusal is shown at once");
    await until(() => el(statusEl).textContent === `${before}${REFUSED} ${STUCK_TOO}`, "at the deadline, the stuck port is added");
    await redraw();
    assert.equal(el("board").disabled, true, "the stuck write still holds the port");
    globalThis.setTimeout = realSetTimeout;
    port.finishWrite();
    await until(() => port.closing, "the send closes the port once the write has settled");
    port.closing();
    await done();
    assert.equal(el(statusEl).textContent, `${before}${REFUSED}`, "the refusal is what's left");
    assert.equal(el(statusEl).className, "status error");
  };

  await idle();
  const alone = new SerialPort();
  ports.push(alone);
  picks.push(alone);
  pending[0] = el("send-token").click();
  await until(() => alone.opening, "Send token opens the port");
  await refuse(alone, "token-status", "", () => pending[0]);

  await idle();
  const installed = new SerialPort();
  ports.push(installed);
  const { closed } = await installUntilTokenStep(installed);
  pending[1] = closed;
  await refuse(installed, "install-status", "1.0.0 is installed and checked, but your SDK token didn't go through: ", () => closed);
});

test("after an install, a token send that can't read says so at once in the install's words, and holds the board until its close settles", async (t) => {
  await idle();
  const port = new SerialPort();
  let closed;
  t.after(() => { port.closing?.(); return settle(port, closed); });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  ({ closed } = await installUntilTokenStep(port));
  assert.match(el("install-status").textContent, /Sending your SDK token/);
  Object.defineProperty(port, "readable", { configurable: true, get: () => null });
  port.opening.resolve();
  await until(() => port.closing, "the send closes the port it opened");
  await redraw();
  assert.equal(
    el("install-status").textContent,
    `1.0.0 is installed and checked, but your SDK token didn't go through: ${DISCONNECTED}`,
    "said before the close settles",
  );
  assert.equal(el("install-status").className, "status error");
  assert.equal(el("board").disabled, true, "the install still holds the board");
  port.closing();
  await closed;
  assert.equal(el("board").disabled, false, "once the install's last step is over");
});

test("Device settings leaves the board on, and changing it closes the card's port", async (t) => {
  await idle();
  const port = new SerialPort();
  const select = el("board");
  const first = select.value;
  const other = select.options.find((o) => o.value !== first).value;
  let connecting;
  let changing;
  t.after(async () => {
    port.opening?.resolve();
    await connecting;
    if (!changing && !el("settings-reload").hidden) changing = el("settings-connect").click();
    if (changing) {
      await until(() => port.closing || !port.isOpen, "the card closes the port");
      port.closing?.();
      await changing;
    }
    select.value = first;
    await select.dispatch("change");
  });
  picks.push(port);
  connecting = el("settings-connect").click();
  await until(() => port.opening, "the card opens the port");
  port.opening.resolve();
  await connecting;
  assert.equal(el("settings-reload").hidden, false, "the card is connected");
  assert.equal(select.disabled, false, "the board can still change");

  select.value = other;
  changing = select.dispatch("change");
  await until(() => port.closing, "the board change closes the card's port");
  port.closing();
  await changing;
  assert.equal(el("settings-reload").hidden, true, "the card let the port go");
  assert.equal(el("settings-connect").disabled, false);
});

test("a failed Device settings open on the installer's port leaves the installer's hold until its own open fails", async (t) => {
  await idle();
  const port = strictPort();
  let opening;
  t.after(async () => {
    port.opening?.reject(new Error("test over"));
    await opening?.catch(() => {});
  });
  ({ opening } = await openForInstall(port));
  assert.ok(port.opening, "the installer's open is pending");
  await assert.rejects(new DeviceSettingsSession(port).connect(), { code: "OPEN" });
  await redraw();
  assert.equal(el("board").disabled, true, "the installer's open is still pending");
  assert.equal(el("install-activate").disabled, true, "no second install meanwhile");
  port.opening.reject(new DOMException("Failed to open serial port.", "NetworkError"));
  await assert.rejects(opening, { name: "NetworkError" });
  assert.equal(el("board").disabled, false, "the installer's own failed open gives the board back");
  assert.equal(el("install-activate").disabled, false);
});

test("after an install nothing else can take a port until the page has read the version back and sent the token", async (t) => {
  await idle();
  const port = new SerialPort();
  const other = new SerialPort();   // a second gadget
  let closing;
  let closed;
  let checking;
  t.after(async () => {
    other.opening?.reject(new Error("test over"));
    await checking;
    picks.splice(0);
    await settle(port, closed, closing);
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  const dialog = await install(port);

  const actions = ["send-token", "check-version", "settings-connect"];
  const off = (when) => {
    for (const id of actions) assert.equal(el(id).disabled, true, `${id} ${when}`);
  };
  closing = port.close();
  closed = dialogClosed(dialog);
  await redraw();
  off("while the page waits for the installer's port to close");
  port.closing();
  await closing;
  await until(() => port.opening, "the page opens the port to read the version back");
  await redraw();
  off("during the read-back");
  // Check version on the second gadget: it would share the read-back's version-read flag.
  picks.push(other);
  checking = el("check-version").click();
  await checking;
  assert.equal(picks.length, 1, "Check version asked for no port");
  assert.equal(other.opening, null, "nor opened one");
  port.opening.resolve();
  await until(() => port.closing, "the read-back gives the port back");
  port.closing();
  await until(() => port.opening, "the token step opens the port");
  await redraw();
  off("while the token goes out");
  port.opening.reject(new Error("unplugged"));
  await closed;
  for (const id of actions) assert.equal(el(id).disabled, false, `${id} once the install's last step is over`);
});

test("ESP Web Tools' Try Again asks for no port until the page is done with an install's port", async (t) => {
  await idle();
  const port = new SerialPort();
  const other = new SerialPort();
  let closing;
  let closed;
  const tries = [];
  t.after(async () => {
    picks.splice(0);
    // A Try Again that got a port holds the board until that port's open fails.
    for (const got of await Promise.all(tries)) {
      if (!got || got.opening) continue;
      const failing = got.open({ baudRate: 115200 });
      got.opening.reject(new Error("test over"));
      await failing.catch(() => {});
    }
    other.opening?.reject(new Error("test over"));
    await settle(port, closed, closing);
  });
  const tryAgain = () => {
    tries.push(navigator.serial.requestPort());
    return tries.at(-1);
  };
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  // The "No port selected" dialog from an earlier cancelled picker loads late; its
  // Try Again runs the button's steps, which stop when no port comes back.
  picks.push(other);
  closing = port.close();
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "the page waits for the installer's port to close");
  assert.equal(await tryAgain(), null, "Try Again gets no port meanwhile");
  assert.equal(picks.length, 1, "and no picker opened");
  port.closing();
  await closing;
  await closed;
  assert.equal(el("board").disabled, false, "the refused Try Again left no hold behind");

  // Once Connect & install is back on, Try Again asks as the button does.
  assert.equal(await tryAgain(), other);
  assert.equal(el("board").disabled, true, "its pick holds the board");
  const reopening = other.open({ baudRate: 115200 });
  other.opening.reject(new DOMException("Failed to open serial port.", "NetworkError"));
  await assert.rejects(reopening, { name: "NetworkError" });
  assert.equal(el("board").disabled, false);
});

test("ESP Web Tools' Try Again asks for no port while Device settings holds one", async (t) => {
  await idle();
  const port = new SerialPort();
  const other = new SerialPort();
  let connecting;
  let disconnecting;
  let tried;
  t.after(async () => {
    picks.splice(0);
    const got = await tried;
    if (got) {
      const failing = got.open({ baudRate: 115200 });
      got.opening.reject(new Error("test over"));
      await failing.catch(() => {});
    }
    port.opening?.resolve();
    await connecting;
    if (!disconnecting && !el("settings-reload").hidden) disconnecting = el("settings-connect").click();
    if (disconnecting) {
      await until(() => port.closing || !port.isOpen, "the card closes the port");
      port.closing?.();
      await disconnecting;
    }
  });
  picks.push(port);
  connecting = el("settings-connect").click();
  await until(() => port.opening, "the card opens the port");
  port.opening.resolve();
  await connecting;
  assert.equal(el("install-activate").disabled, true, "Connect & install is off while the card holds the port");
  picks.push(other);
  tried = navigator.serial.requestPort();
  assert.equal(await tried, null, "Try Again gets no port");
  assert.equal(picks.length, 1, "and no picker opened");
  assert.equal(el("board").disabled, false, "nor holds the board");
  assert.match(await savedLog(), /Try Again while Connect & install is off: no port asked for/);
  disconnecting = el("settings-connect").click();
  await until(() => port.closing, "the card closes the port");
  port.closing();
  await disconnecting;
});

test("a close already pending is waited for, not answered with a second close", async (t) => {
  await idle();
  const port = strictPort();
  let closed;
  t.after(() => settle(port, closed));
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  const dialog = await install(port);
  // ESP Web Tools' close takes 3.2 s, past the page's 2 s wait for the streams, which stay till then.
  const closing = port.close();
  setTimeout(() => port.closing?.(), 3200);
  closed = dialogClosed(dialog);
  await closing;
  await until(() => port.opening, "the page opens the port to read the version back");
  assert.equal(port.closes, 1, "ESP Web Tools' close was the only one");
  port.opening.resolve();
  await until(() => port.closing, "the read-back gives the port back");
  port.closing();
  await until(() => port.opening, "the token step opens the port");
  port.opening.reject(new Error("unplugged"));
  await closed;
  assert.match(el("install-status").textContent, /1\.0\.0 is installed and checked/);
});

test("a finished install whose port never closes skips the read-back and the token, says what to do, and gives the port actions back", async (t) => {
  await idle();
  const port = strictPort();
  port.close = function () { this.closes++; return new Promise(() => {}); };
  let closed;
  t.after(async () => {
    port.opening?.reject(new Error("test over"));
    await atMost(closed, 5000);
  });
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  const dialog = await install(port);
  port.close();   // ESP Web Tools' own close, which hangs
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "while the page waits for the port to close");
  // Up to 2 s for the streams, then up to 2 s for the pending close.
  await until(actionsOn, "the page gives up waiting", 8000);
  await closed;
  assert.equal(port.closes, 1, "the page started no close of its own while one was pending");
  assert.equal(port.opening, null, "no read-back and no token send");
  assert.match(el("install-status").textContent, /the installer's port didn't close.*Check version and Send token/);
});

// The version read made when the dialog connects writes ">version"; this gadget never takes it.
const stallReads = (port) => {
  let drain;
  port._writable = new WritableStream({ write: () => new Promise((resolve) => { drain = resolve; }) });
  // Web Serial can't close a port while its writer is held.
  port.close = function () {
    this.closes++;
    if (this._writable.locked) return Promise.reject(new TypeError("Cannot abort a locked stream"));
    if (this.closing) return Promise.reject(new DOMException("A call to close() is already in progress.", "InvalidStateError"));
    if (this.closeHangs) return new Promise(() => {});
    return SerialPort.prototype.close.call(this);
  };
  return () => drain;
};
// After a test: finishes the port's pending closes and fails its opens until `pending` settles.
const drive = async (port, pending) => {
  let done = false;
  Promise.resolve(pending).catch(() => {}).then(() => { done = true; });
  for (const end = Date.now() + 5000; !done && Date.now() < end;) {
    port.opening?.reject(new Error("test over"));
    port.closing?.();
    await pause(5);
  }
};
// An install dialog on `port`, connected, whose version read's write is held until `release()`.
const heldDialog = async (port) => {
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const held = stallReads(port);
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  await until(() => held(), "the read's write is held");
  return { dialog, held, release: () => held()() };
};
// After a test: the stuck write ends and the read lets go of the port's writer.
const unstall = async (port, drain) => {
  drain?.()?.();
  await until(() => !port._writable.locked, "the read lets go of the writer", 2000).catch(() => {});
};

test("a version read stuck on a write gives the port actions back after 2 s and keeps only its port out until the write ends", async (t) => {
  await idle();
  const port = strictPort();
  const other = new SerialPort();
  let closed;
  let checking;
  let drain;
  t.after(async () => {
    picks.splice(0);
    await unstall(port, drain);
    other.opening?.resolve();
    if (other.isOpen) await until(() => other.closing, "the version read gives the port back").then(() => other.closing());
    await checking;
    await settle(port, closed);
  });
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  drain = stallReads(port);
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  await until(() => drain(), "the read's write is stuck");
  port.close().catch(() => {});   // ESP Web Tools' own close, which fails
  const began = Date.now();
  closed = dialogClosed(dialog);
  await redraw();
  assert.equal(el("board").disabled, true, "while the page waits for the read to stop");
  await until(actionsOn, "the port actions come back", 4000);
  assert.ok(Date.now() - began >= 1900, "after the 2 s the read gets");
  await closed;
  assert.match(el("install-status").textContent, /Nothing was installed.*stopped taking data.*Unplug the gadget/);

  // That port stays out of use, from every picker.
  picks.push(port);
  await el("check-version").click();
  assert.match(el("token-status").textContent, /stopped taking data/);
  assert.equal(port.opening, null, "Check version didn't open it");
  picks.push(port);
  assert.equal(await navigator.serial.requestPort(), null, "nor does the installer get it");
  assert.equal(el("board").disabled, false, "and holds nothing");
  // Another gadget works as usual.
  picks.push(other);
  checking = el("check-version").click();
  await until(() => other.opening, "Check version opens the other gadget's port");
  other.opening.resolve();
  await until(() => other.closing, "the version read gives the port back");
  other.closing();
  await checking;
  assert.match(el("token-status").textContent, /runs 1\.0\.0/);

  // The write ends (unplugging ends it): the page closes the port and lets it back in.
  drain()();
  await until(() => port.closing, "the page closes the port once the write ends");
  port.closing();
  await new Promise((resolve) => setTimeout(resolve, 20));   // the page lets it back in once that close settles
  picks.push(port);
  const picked = await navigator.serial.requestPort();
  assert.equal(picked, port, "the installer can have it again");
  const failing = picked.open({ baudRate: 115200 });
  port.opening.reject(new Error("test over"));
  await failing.catch(() => {});
});

test("an install confirmed while the version read is stuck installs nothing and the page says why", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  t.after(async () => {
    await unstall(port, held);
    await drive(port, dialog?.closedByPage);
  });
  ({ dialog, held } = await heldDialog(port));
  await atMost(dialog._confirmInstall(), 4000);
  assert.equal(dialog.installs, undefined, "the dialog's own install never ran");
  assert.equal(port.closes, 0, "nothing took the port");
  assert.ok(dialog.closedByPage, "the page closed the dialog");
  await atMost(dialog.closedByPage, 4000);
  assert.ok(actionsOn(), "the port actions are back");
  assert.match(el("install-status").textContent, /Nothing was installed.*stopped taking data/);
});

test("Install clicked twice while the version read is stuck installs nothing, even once the write drains", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  const clicks = [];
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([...clicks, dialog?.closedByPage]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  clicks.push(dialog._confirmInstall());
  await pause(750);
  clicks.push(dialog._confirmInstall());
  await atMost(clicks[0], 4000);
  await atMost(dialog.closedByPage, 4000);
  await until(actionsOn, "the port actions come back", 4000);
  release();   // the gadget takes the write after all
  await atMost(clicks[1], 4000);
  await pause(50);
  assert.equal(dialog.installs, undefined, "the dialog's own install never ran");
  assert.equal(port.opening, null, "esptool never opened the port");
  assert.ok(actionsOn(), "the port actions stay on");
  assert.match(el("install-status").textContent, /Nothing was installed.*stopped taking data/);
});

test("Install clicked twice while the version read is slow starts one install", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  const clicks = [];
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([...clicks, dialog && dialogClosed(dialog)]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  clicks.push(dialog._confirmInstall().catch(() => {}));
  await pause(300);
  clicks.push(dialog._confirmInstall().catch(() => {}));
  assert.equal(await settledNow(clicks[1]), true, "the second click is dropped at once");
  await pause(300);
  release();   // the read ends 600 ms in
  await until(() => port.closing, "the install closes the port to take it");
  assert.equal(dialog.installs, 1, "one install");
  assert.equal(await settledNow(clicks[0]), false, "from the first click, still under way");
});

test("an install confirmed while the version read is slow doesn't start once its dialog has closed", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let closed;
  let confirming;
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([confirming, closed]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  confirming = dialog._confirmInstall();
  await pause(400);
  port.close().catch(() => {});   // ESP Web Tools' own close, which fails on the held writer
  closed = dialogClosed(dialog);
  await pause(100);
  release();
  await atMost(confirming, 3000);
  assert.equal(dialog.installs, undefined, "the dialog's own install never ran");
  await until(() => port.closing, "the page closes the port", 4000);
  port.closing();
  await atMost(closed, 4000);
  assert.equal(port.opening, null, "esptool never opened the port");
  assert.match(el("install-status").textContent, /Nothing was installed/);
});

test("an install confirmed while the version read is slow doesn't start once its dialog is closing", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let confirming;
  let finishClosing;
  t.after(async () => {
    finishClosing?.();
    port.close().catch(() => {});   // ESP Web Tools' own close
    await unstall(port, held);
    await drive(port, Promise.allSettled([confirming, dialog?.closedByPage]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  dialog.closeAnimation = new Promise((resolve) => { finishClosing = resolve; });
  confirming = dialog._confirmInstall();
  await pause(300);
  dialog._closeDialog();   // its X: the dialog starts to close
  await pause(100);
  release();
  await atMost(confirming, 3000);
  assert.equal(dialog.installs, undefined, "the dialog's own install never ran");
  assert.equal(port.opening, null, "esptool never opened the port");
});

test("a stuck port stays out of use while its close doesn't succeed, until it's unplugged", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let closed;
  let picked;
  t.after(async () => {
    picks.splice(0);
    await unstall(port, held);
    if (picked) {
      port.isOpen = false;
      const failing = picked.open({ baudRate: 115200 });
      port.opening?.reject(new Error("test over"));
      await failing.catch(() => {});
    }
    await atMost(closed, 5000);
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  port.close().catch(() => {});   // ESP Web Tools' own close, which fails on the held writer
  closed = dialogClosed(dialog);
  await until(actionsOn, "the port actions come back", 4000);
  await closed;
  port.closeHangs = true;
  release();   // the write ends, but the port's close never settles
  await pause(4500);   // longer than the page waits for a close
  picks.push(port);
  await el("check-version").click();
  assert.match(el("token-status").textContent, /stopped taking data/, "the port is still refused");
  assert.equal(port.opening, null, "and wasn't opened");
  port.dispatchEvent(new Event("disconnect"));   // unplugged
  picks.push(port);
  picked = await navigator.serial.requestPort();
  assert.equal(picked, port, "the installer can have it again");
});

test("a pending close whose streams went first gets the whole wait, and the read-back waits for it", async (t) => {
  await idle();
  const port = strictPort();
  let closed;
  t.after(() => settle(port, closed));
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  const dialog = await install(port);
  // ESP Web Tools' close: Web Serial clears the streams at once, the close settles at 2.6 s.
  port.close();
  port.isOpen = false;
  let closedAt = null;
  setTimeout(() => { closedAt = Date.now(); port.closing?.(); }, 2600);
  closed = dialogClosed(dialog);
  await until(() => port.opening, "the page opens the port to read the version back", 6000);
  assert.ok(closedAt, "only once the close has settled");
  port.opening.resolve();
  await until(() => port.closing, "the read-back gives the port back");
  port.closing();
  await until(() => port.opening, "the token step opens the port");
  port.opening.reject(new Error("unplugged"));
  await closed;
  assert.match(el("install-status").textContent, /1\.0\.0 is installed and checked/);
});


test("Back on the install screen drops a pending Install click", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let confirming;
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([confirming, dialog && dialogClosed(dialog)]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  dialog._state = "INSTALL";
  confirming = dialog._confirmInstall();
  await pause(300);
  dialog._state = "DASHBOARD";   // Back
  await pause(100);
  release();
  await atMost(confirming, 3000);
  await pause(50);
  assert.equal(dialog.installs, undefined, "the dialog's own install never ran");
  assert.equal(port.opening, null, "esptool never opened the port");
});

test("Back, then Install again: only the new click installs", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  const clicks = [];
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([...clicks, dialog && dialogClosed(dialog)]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  dialog._state = "INSTALL";
  clicks.push(dialog._confirmInstall());
  await pause(300);
  dialog._state = "DASHBOARD";   // Back
  dialog._state = "INSTALL";     // Install again
  clicks.push(dialog._confirmInstall());
  await pause(100);
  release();
  await until(() => port.closing, "the install closes the port to take it");
  assert.equal(dialog.installs, 1, "one install");
  assert.equal(await settledNow(clicks[0]), true, "the first click gave up");
  assert.equal(await settledNow(clicks[1]), false, "the second click is the install, still under way");
});

test("Back with the version read stuck leaves the dialog up: the dropped click doesn't close it", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let confirming;
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([confirming, dialog && dialogClosed(dialog)]));
  });
  ({ dialog, held } = await heldDialog(port));
  dialog._state = "INSTALL";
  confirming = dialog._confirmInstall();
  await pause(300);
  dialog._state = "DASHBOARD";   // Back
  await atMost(confirming, 4000);
  assert.equal(await settledNow(confirming), true, "the click gave up");
  assert.equal(dialog.closeCalls, undefined, "the dialog is still up");
  assert.equal(dialog.installs, undefined, "and nothing installed");
});

test("a stuck port unplugged while an Install click waits on its read is free when it comes back", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let picked;
  const clicks = [];
  t.after(async () => {
    picks.splice(0);
    await unstall(port, held);
    if (picked) {
      port.isOpen = false;
      const failing = picked.open({ baudRate: 115200 });
      port.opening?.reject(new Error("test over"));
      await failing.catch(() => {});
    }
    await drive(port, Promise.allSettled([...clicks, dialog?.closedByPage]));
  });
  ({ dialog, held } = await heldDialog(port));
  dialog._state = "INSTALL";
  clicks.push(dialog._confirmInstall());
  await pause(300);
  dialog._state = "DASHBOARD";   // Back
  dialog._state = "INSTALL";     // Install again: a second 2 s wait on the stuck read
  clicks.push(dialog._confirmInstall());
  await pause(1850);   // the first click's wait is over, the second's isn't
  port.dispatchEvent(new Event("disconnect"));   // unplugged
  await atMost(Promise.allSettled(clicks), 4000);
  await until(actionsOn, "the port actions come back", 6000);
  assert.equal(dialog.installs, undefined, "nothing installed");
  picks.push(port);
  picked = await navigator.serial.requestPort();
  assert.equal(picked, port, "plugged back in, the port isn't kept out of use");
});

test("a gadget unplugged while an Install click waits on the version read closes the dialog instead of installing", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  let confirming;
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([confirming, dialog?.closedByPage]));
  });
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  dialog._state = "INSTALL";
  confirming = dialog._confirmInstall();
  await pause(300);
  port.dispatchEvent(new Event("disconnect"));   // unplugged: the stuck write fails and the read ends
  release();
  await atMost(confirming, 4000);
  assert.equal(await settledNow(confirming), true, "the click gave up");
  assert.equal(dialog.installs, undefined, "nothing installs on the unplugged port");
  assert.equal(dialog.closeCalls, 1, "the dialog closes");
  await dialog.closedByPage;
  await until(actionsOn, "the port actions come back", 6000);
});

test("a gadget unplugged after the installer picked it, before its dialog connected, gets no install", async (t) => {
  await idle();
  const port = strictPort();
  let dialog;
  let confirming;
  t.after(async () => {
    await drive(port, Promise.allSettled([confirming, dialog?.closedByPage]));
  });
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  port.dispatchEvent(new Event("disconnect"));   // while the installer still fetches its manifest
  dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  dialog._state = "INSTALL";
  confirming = dialog._confirmInstall();
  await atMost(confirming, 4000);
  assert.equal(await settledNow(confirming), true, "the click gave up");
  assert.equal(dialog.installs, undefined, "nothing installs on the unplugged port");
  assert.equal(dialog.closeCalls, 1, "the dialog closes");
  await dialog.closedByPage;
  await until(actionsOn, "the port actions come back", 6000);
});

test("an unplugged stuck port that comes back as the same object is never closed by its old quarantine", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let connecting;
  let disconnecting;
  t.after(async () => {
    picks.splice(0);
    await unstall(port, held);
    port.opening?.resolve();
    await connecting;
    if (!disconnecting && !el("settings-reload").hidden) disconnecting = el("settings-connect").click();
    await drive(port, disconnecting);
  });
  let dialog;
  let release;
  ({ dialog, held, release } = await heldDialog(port));
  port.close().catch(() => {});   // ESP Web Tools' own close, which fails on the held writer
  const closed = dialogClosed(dialog);
  await until(actionsOn, "the port actions come back", 4000);
  await closed;
  release();   // the write ends, and the page sets about closing the port
  const drained = Date.now();
  await pause(300);   // it's waiting for the streams to go
  // Unplugged and plugged back in: the browser hands back the same object, which opens afresh.
  port.dispatchEvent(new Event("disconnect"));
  port.open = SerialPort.prototype.open;
  picks.push(port);
  connecting = el("settings-connect").click();
  await until(() => port.opening, "Device settings opens the port");
  port.opening.resolve();
  await connecting;
  assert.equal(el("settings-reload").hidden, false, "Device settings is connected");
  const closes = port.closes;
  // Device settings has its reader and writer: nothing else has reason to look at the port's streams.
  let looks = 0;
  for (const name of ["readable", "writable"]) {
    const get = Object.getOwnPropertyDescriptor(SerialPort.prototype, name).get;
    Object.defineProperty(port, name, { configurable: true, get() { looks++; return get.call(this); } });
  }
  await pause(Math.max(0, drained + 2600 - Date.now()));   // past the page's 2 s wait for the old streams
  assert.equal(port.closes, closes, "nothing tried to close the port Device settings holds");
  assert.equal(looks, 0, "nor looked at its streams");
  disconnecting = el("settings-connect").click();
  await until(() => port.closing, "Device settings closes its port");
  port.closing();
  await disconnecting;
});

test("in a tab whose timers run late, the page still gives up on the port after about 4 s", async (t) => {
  await idle();
  const port = strictPort();
  port.close = function () { this.closes++; return new Promise(() => {}); };
  const realSetTimeout = globalThis.setTimeout;
  let closed;
  t.after(async () => {
    globalThis.setTimeout = realSetTimeout;
    port.opening?.reject(new Error("test over"));
    await atMost(closed, 8000);
  });
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  port.close();   // ESP Web Tools' own close, which hangs
  // Every timer fires 400 ms late, as in a throttled background tab.
  globalThis.setTimeout = (fn, ms = 0, ...args) => realSetTimeout(fn, Math.max(0, ms) + 400, ...args);
  const began = Date.now();
  closed = dialogClosed(dialog);
  await until(actionsOn, "the page gives up waiting", 7500);
  globalThis.setTimeout = realSetTimeout;
  assert.ok(Date.now() - began < 7500, `gave up after ${Date.now() - began} ms`);
  await atMost(closed, 2000);
  assert.match(el("install-status").textContent, /Nothing was installed/);
});

test("a stuck read closes the dialog once, however many Install clicks wait on it", async (t) => {
  await idle();
  const port = strictPort();
  let held;
  let dialog;
  const clicks = [];
  t.after(async () => {
    await unstall(port, held);
    await drive(port, Promise.allSettled([...clicks, dialog?.closedByPage]));
  });
  ({ dialog, held } = await heldDialog(port));
  dialog._state = "INSTALL";
  clicks.push(dialog._confirmInstall());
  await pause(300);
  dialog._state = "DASHBOARD";   // Back
  dialog._state = "INSTALL";     // Install again
  clicks.push(dialog._confirmInstall());
  await atMost(Promise.allSettled(clicks), 4000);
  assert.equal(dialog.closeCalls, 1, "closed once");
  assert.equal(dialog.installs, undefined, "and nothing installed");
});

test("a clock stepped back doesn't stretch the wait for the port", async (t) => {
  await idle();
  const port = strictPort();
  port.close = function () { this.closes++; return new Promise(() => {}); };
  const realNow = Date.now;
  let closed;
  t.after(async () => {
    Date.now = realNow;
    port.opening?.reject(new Error("test over"));
    await atMost(closed, 8000);
  });
  const { opening } = await openForInstall(port);
  port.opening.resolve();
  await opening;
  const dialog = new InstallDialog();
  dialog.port = port;
  await dialog._initialize();
  port.close();   // ESP Web Tools' own close, which hangs
  const began = performance.now();
  closed = dialogClosed(dialog);
  await pause(500);
  Date.now = () => realNow() - 5000;   // the computer's clock is set back 5 s
  while (!actionsOn() && performance.now() - began < 7000) await pause(20);
  Date.now = realNow;
  const took = performance.now() - began;
  assert.ok(actionsOn() && took < 6000, `the page gave up after ${Math.round(took)} ms`);
  await atMost(closed, 2000);
});
