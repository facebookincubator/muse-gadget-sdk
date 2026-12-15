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
// elements as page-ports.test.mjs builds it: when the board picker is off
// while a serial port is in use.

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
class SerialPort {
  constructor() {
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
    await this.port.close();
    await this.port.open({ baudRate: 115200 });
  }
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

await import(new URL("page.js", dir));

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

  // A second attempt anyway (these fakes don't need the button): its dialog fails before it connects.
  const { opening: openingSecond } = await openForInstall(second);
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

test("a finished install holds the board through the version read back and the token send", async (t) => {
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
  port.opening.reject(new Error("unplugged"));
  await closed;
  assert.equal(el("board").disabled, false, "once the install's last step is over");
  assert.match(el("install-status").textContent, /1\.0\.0 is installed and checked/);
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

test("a token send whose gadget goes away before it can read gives the board back when the send ends", async (t) => {
  await idle();
  const port = new SerialPort();
  let sending;
  t.after(() => settle(port, sending));
  el("token").value = `mgst_${"a".repeat(42)}A`;
  await el("token").dispatch("input");
  // Unplugged right after it opens: there's no stream to read, and the sender doesn't close it.
  Object.defineProperty(port, "readable", { configurable: true, get: () => null });
  picks.push(port);
  sending = el("send-token").click();
  await until(() => port.opening, "the token step opens the port");
  assert.equal(el("board").disabled, true, "while the token goes out");
  port.opening.resolve();
  await sending;
  assert.equal(port.closing, null, "nothing closed the port");
  assert.equal(el("board").disabled, false, "once the send has ended");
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
