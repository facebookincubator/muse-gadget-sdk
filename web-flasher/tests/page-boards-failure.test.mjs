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

// page.js when boards.json can't be used, on a minimal DOM built from index.html
// as page-ports.test.mjs builds it. Each case loads its own copy of page.js (a
// new URL is a new module instance) with its own DOM, Web Serial and fetch.

import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";

const dir = new URL("../", import.meta.url);
const html = await readFile(new URL("index.html", dir), "utf8");
const boardList = JSON.parse(await readFile(new URL("boards.json", dir), "utf8"));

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

const STATUS = { board: "Test board", device: { name: "MuseGadget-test", fw: "test", sleep: 0, brightness: 80, volume: 70, mic_gain: 30, speaker: true } };
const TOKEN = `mgst_${"a".repeat(42)}A`;

// Loads a copy of page.js whose boards.json fetch answers with boardsResponse().
// The user always picks a port; the gadget on it answers at once.
let loads = 0;
const loadPage = async (boardsResponse) => {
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

  // A class of its own for each load: page.js paces writes on its prototype.
  class SerialPort {
    constructor() { this.isOpen = false; }
    async open() {
      let controller;
      this._readable = new ReadableStream({ start: (c) => { controller = c; } });
      const say = (line) => controller.enqueue(new TextEncoder().encode(`${line}\r\n`));
      let pending = "";
      this._writable = new WritableStream({
        write: (bytes) => {
          pending += new TextDecoder().decode(bytes);
          let nl;
          while ((nl = pending.indexOf("\n")) >= 0) {
            const command = pending.slice(0, nl).trim();
            pending = pending.slice(nl + 1);
            if (command === ">status") say(`@status ${JSON.stringify(STATUS)}`);
            if (command === ">version") say("@version 1.0.0");
            if (command.startsWith(">sdk_token=")) say("@sdk_token ok");
          }
        },
      });
      this.isOpen = true;
    }
    get readable() { return this.isOpen ? this._readable : null; }
    get writable() { return this.isOpen ? this._writable : null; }
    async setSignals() {}
    async close() { this.isOpen = false; }
    getInfo() { return {}; }
  }
  const portRequests = [];
  globalThis.SerialPort = SerialPort;
  globalThis.window = { localStorage: null, SerialPort, addEventListener() {} };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: {
      userAgent: "test", language: "en-US", languages: ["en-US"],
      serial: {
        requestPort: async (options = {}) => {
          portRequests.push(options);
          return new SerialPort();
        },
      },
    },
  });
  globalThis.fetch = async (path) => {
    if (path === "boards.json") return boardsResponse();
    throw new TypeError("not found");
  };
  // The install dialog is defined, so only the missing board list keeps install off.
  globalThis.customElements = { whenDefined: async () => {}, get: (n) => (n === "ewt-install-dialog" ? class {} : undefined) };

  await import(new URL(`page.js?boards-failure=${++loads}`, dir));
  return { el, portRequests };
};

// The page says why it can't install, and what needs no board still works.
const checkPage = async ({ el, portRequests }) => {
  assert.match(el("install-status").textContent, /couldn't load its list of boards, so it can't install/);
  assert.equal(el("install-status").className, "status error");
  assert.equal(el("board").options.length, 0);
  assert.equal(el("install-activate").disabled, true, "Connect & install stays off");
  assert.equal(el("install").attributes.manifest, undefined);
  assert.equal(el("all-ports-row").hidden, true);

  await el("check-version").click();
  assert.match(el("token-status").textContent, /runs 1\.0\.0\. This page couldn't load its list of boards/, "Check version");

  await el("settings-connect").click();
  assert.match(el("settings-status").textContent, /current settings/, "Connect to gadget");
  await el("settings-connect").click();
  assert.equal(el("settings-status").textContent, "Disconnected.");

  assert.equal(portRequests.length, 2);
  for (const options of portRequests) assert.equal(options.filters, undefined, "no board, so no port filter");
};

test("a boards.json fetch that fails leaves a page that says why it can't install, logs why, and still sends tokens", async () => {
  const page = await loadPage(async () => { throw new TypeError("Failed to fetch"); });
  await checkPage(page);
  const { el, portRequests } = page;
  el("token").value = TOKEN;
  await el("token").dispatch("input");
  await el("send-token").click();
  assert.match(el("token-status").textContent, /restarts with your token/, "Send token");
  assert.equal(portRequests.at(-1).filters, undefined);
  let saved;
  URL.createObjectURL = (blob) => { saved = blob; return "blob:log"; };
  URL.revokeObjectURL = () => {};
  await el("save-log").click();
  assert.match(await saved.text(), /boards\.json failed to load \(Failed to fetch\)/);
});

const answer = (ok, status, body) => async () => ({ ok, status, json: async () => body });
for (const [what, response] of [
  ["an HTTP 404 page", async () => ({ ok: false, status: 404, json: async () => JSON.parse("<!DOCTYPE html>") })],
  ["an HTTP 500, even one whose body is a board list", answer(false, 500, boardList)],
  ["a 200 whose body isn't JSON", async () => ({ ok: true, status: 200, json: async () => JSON.parse("[{\"board\":") })],
  ["{}", answer(true, 200, {})],
  ["null", answer(true, 200, null)],
  ["a list whose boards have no ids", answer(true, 200, [{ name: "No id" }])],
  ["a list with an empty board id", answer(true, 200, [{ board: "", name: "Empty id" }])],
  ["a list with an empty board name", answer(true, 200, [{ board: "devkit", name: "" }])],
]) {
  test(`boards.json as ${what} is the same failure`, async () => {
    await checkPage(await loadPage(response));
  });
}
