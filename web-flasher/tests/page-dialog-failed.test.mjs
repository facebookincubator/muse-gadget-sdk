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

// The page's own script (page.js) when ESP Web Tools' install dialog module
// can't load, on a minimal DOM built from index.html's elements, as
// page-ports.test.mjs builds it.

import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import { register } from "node:module";
import test from "node:test";

// The dialog module fails to load, as it would when a deploy has removed it.
register(`data:text/javascript,${encodeURIComponent(`
  export async function resolve(specifier, context, next) {
    if (specifier.includes("install-dialog-")) throw new Error("blocked by the test");
    return next(specifier, context);
  }`)}`);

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
  addEventListener() {},
};
globalThis.Option = class { constructor(text, value) { this.text = text; this.value = value; } };

// Web Serial is there; no port is ever picked here.
class SerialPort {
  get readable() { return null; }
  get writable() { return null; }
  async open() {}
  async close() {}
  async setSignals() {}
  getInfo() { return {}; }
}
globalThis.SerialPort = SerialPort;
globalThis.window = { localStorage: null, SerialPort, addEventListener() {} };
Object.defineProperty(globalThis, "navigator", {
  configurable: true,
  value: {
    userAgent: "test", language: "en-US", languages: ["en-US"],
    serial: { requestPort: async () => { throw Object.assign(new Error("No port selected"), { name: "NotFoundError" }); } },
  },
});
// Boards whose manifest the site doesn't have.
const missing = new Set();
// Shaped like fetch's Response where the page reads it: ok and json().
globalThis.fetch = async (path) => {
  if (path === "boards.json") return { ok: true, json: async () => JSON.parse(await readFile(new URL(path, dir), "utf8")) };
  if (path.endsWith("/manifest.json") && !missing.has(path)) {
    return { ok: true, json: async () => ({ version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 }) };
  }
  throw new TypeError("not found");
};
// The dialog's element is never defined.
globalThis.customElements = { whenDefined: () => new Promise(() => {}), get: () => undefined };

// The resolve hook runs on the loader's own thread: wait by the clock, not by turns.
const until = async (cond, what, ms = 10000) => {
  for (const end = Date.now() + ms; !cond() && Date.now() < end;) await new Promise((resolve) => setTimeout(resolve, 10));
  assert.ok(cond(), `never: ${what}`);
};

await import(new URL("page.js", dir));

test("a dialog module that can't load is logged, and a note says why install stays off, across board changes", async () => {
  await until(() => !el("install-dialog-failed").hidden, "the note shows");
  assert.match(el("install-dialog-failed").textContent, /installer couldn't load/);
  assert.equal(el("install-activate").disabled, true);

  const select = el("board");
  const [first, other] = select.options.map((o) => o.value);
  missing.add(`firmware/${other}/manifest.json`);
  select.value = other;
  await select.dispatch("change");
  assert.match(el("install-status").textContent, /couldn't load the build/);
  select.value = first;
  await select.dispatch("change");
  assert.equal(el("install-status").textContent, "", "the board's own status clears");
  assert.equal(el("install-dialog-failed").hidden, false, "the note stays");
  assert.equal(el("install-activate").disabled, true);

  let saved;
  URL.createObjectURL = (blob) => { saved = blob; return "blob:log"; };
  URL.revokeObjectURL = () => {};
  await el("save-log").click();
  assert.match(await saved.text(), /installer dialog failed to load \(blocked by the test\)/);
});
