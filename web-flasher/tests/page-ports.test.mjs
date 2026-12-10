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

// The page's own script, run on a minimal DOM built from index.html's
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
    this.isOpen = false;
    this.opening = null;   // { resolve, reject } while open() waits
    this.closing = null;   // resolves a waiting close()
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
        resolve: () => { this.opening = null; this.isOpen = true; resolve(); },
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
globalThis.fetch = async (path) => {
  if (path === "boards.json") return { json: async () => JSON.parse(await readFile(new URL(path, dir), "utf8")) };
  if (path.endsWith("/manifest.json")) return { json: async () => ({ version: "1.0.0" }) };
  throw new TypeError("not found");
};

// The page's module script, its imports pointed at the files beside it.
const start = html.indexOf('<script type="module">') + '<script type="module">'.length;
const script = html.slice(start, html.indexOf("</script>", start))
  .replace(/from "\.\/([\w-]+\.js)"/g, (_, file) => `from ${JSON.stringify(new URL(file, dir).href)}`);
await import(`data:text/javascript,${encodeURIComponent(script)}`);

// Lets the page's promises and streams run until `cond` holds.
const until = async (cond, what) => {
  for (let i = 0; i < 1000 && !cond(); i++) await new Promise((resolve) => setImmediate(resolve));
  assert.ok(cond(), `never: ${what}`);
};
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
