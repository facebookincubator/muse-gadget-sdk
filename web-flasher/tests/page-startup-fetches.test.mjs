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

// page.js while boards.json or build.json stalls or fails, on a minimal DOM built
// from index.html as page-ports.test.mjs builds it. Each case loads its own copy of
// page.js (a new URL is a new module instance) with its own DOM, fetch and timeouts.

import assert from "node:assert/strict";
import { readFile } from "node:fs/promises";
import test from "node:test";

const dir = new URL("../", import.meta.url);
const html = await readFile(new URL("index.html", dir), "utf8");
const boardList = JSON.parse(await readFile(new URL("boards.json", dir), "utf8"));
const { STRINGS } = await import(new URL("i18n.js", dir));
const REPO = "https://github.com/facebookincubator/muse-gadget-sdk";
const COMMIT = "0123456789abcdef0123456789abcdef01234567";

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
    this.href = attributes.href;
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

// A request that ends only when its signal aborts it, as fetch() and a body read do.
const stalled = (signal) => new Promise((resolve, reject) => signal?.addEventListener("abort", () => reject(signal.reason)));
const timedOut = () => new DOMException("signal timed out", "TimeoutError");
const answer = (body) => ({ ok: true, status: 200, json: async () => body });

// Loads a copy of page.js whose boards.json and build.json answer with boards(signal) and
// build(signal); a board's manifest answers at once. Every AbortSignal.timeout() is the
// test's to fire, found by the request it went with. The browser has no Web Serial.
let loads = 0;
const loadPage = ({ boards = () => answer(boardList), build = () => answer({ commit: COMMIT }) }) => {
  const elements = new Map();
  for (const [, tag, attrs] of html.matchAll(/<([a-z][\w-]*)\b([^>]*)>/g)) {
    const attributes = Object.fromEntries([...attrs.matchAll(/([\w-]+)(?:="([^"]*)")?/g)].map(([, n, v]) => [n, v ?? ""]));
    const id = attributes.id ?? (attributes["data-lang"] && `lang-${attributes["data-lang"]}`);
    if (id) elements.set(id, new Element(tag, attributes));
  }
  const el = (id) => {
    assert.ok(elements.has(id), id);
    return elements.get(id);
  };
  el("commit").textContent = html.match(/<a id="commit"[^>]*>([^<]*)<\/a>/)[1];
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
  globalThis.window = { localStorage: null, addEventListener() {} };
  Object.defineProperty(globalThis, "navigator", {
    configurable: true,
    value: { userAgent: "test", language: "en-US", languages: ["en-US"] },
  });
  const timeouts = new Map();   // signal -> { ms, controller }
  AbortSignal.timeout = (ms) => {
    const controller = new AbortController();
    timeouts.set(controller.signal, { ms, controller });
    return controller.signal;
  };
  const fetches = [];
  globalThis.fetch = async (path, options = {}) => {
    fetches.push({ path, timeout: timeouts.get(options.signal) });
    if (path === "boards.json") return boards(options.signal);
    if (path === "build.json") return build(options.signal);
    if (path.endsWith("/manifest.json")) return answer({ version: "1.0.0", min_flash_bytes: 4 * 1024 * 1024 });
    throw new TypeError("not found");
  };
  globalThis.customElements = { whenDefined: async () => {}, get: (n) => (n === "ewt-install-dialog" ? class {} : undefined) };

  let loaded = false;
  const ready = import(new URL(`page.js?startup-fetches=${++loads}`, dir)).then(() => { loaded = true; });
  return { el, ready, loaded: () => loaded, timeoutOf: (path) => fetches.find((f) => f.path === path)?.timeout };
};

// Lets the page's promises and timers run until `cond` holds.
const until = async (cond, what, ms = 5000) => {
  for (const end = Date.now() + ms; !cond() && Date.now() < end;) await new Promise((resolve) => setTimeout(resolve, 1));
  assert.ok(cond(), `never: ${what}`);
};
// The session log, as Save log saves it.
const savedLog = async (el) => {
  let saved;
  URL.createObjectURL = (blob) => { saved = blob; return "blob:log"; };
  URL.revokeObjectURL = () => {};
  await el("save-log").click();
  return saved.text();
};
// Startup is done: the page has its boards and the first one's manifest.
const started = (el) => {
  assert.equal(el("board").options.length, boardList.length);
  assert.equal(el("install").attributes.manifest, `firmware/${boardList[0].board}/manifest.json`);
};

for (const [what, boards] of [
  ["before it answers", stalled],
  ["in its body", (signal) => ({ ok: true, status: 200, json: () => stalled(signal) })],
]) {
  test(`a boards.json that stalls ${what} gives the board-list error once its timeout fires`, async () => {
    const page = loadPage({ boards });
    const { el } = page;
    await until(() => page.timeoutOf("boards.json"), "boards.json is requested with a timeout");
    const { ms, controller } = page.timeoutOf("boards.json");
    assert.ok(ms > 0 && ms <= 30000, `waits ${ms} ms`);
    await new Promise((resolve) => setTimeout(resolve, 20));
    assert.equal(page.loaded(), false, "the page waits for its board list until then");
    controller.abort(timedOut());
    await page.ready;
    assert.match(el("install-status").textContent, /couldn't load its list of boards, so it can't install/);
    assert.equal(el("install-status").className, "status error");
    assert.equal(el("board").options.length, 0);
    assert.equal(el("install").attributes.manifest, undefined);
    assert.match(await savedLog(el), /boards\.json failed to load \(signal timed out\)/);
  });
}

test("a build.json still on its way doesn't hold startup, and the footer and log fill in when it arrives", async () => {
  let arrive;
  const page = loadPage({ build: () => new Promise((resolve) => { arrive = () => resolve(answer({ commit: COMMIT })); }) });
  const { el } = page;
  await until(page.loaded, "startup finishes while build.json is pending");
  started(el);
  assert.equal(el("commit").textContent, "main", "the footer keeps the page's own text meanwhile");
  const early = await savedLog(el);
  assert.match(early, /build\.json still loading/, "a log saved meanwhile says the commit isn't known yet");
  assert.doesNotMatch(early, /built from/);
  arrive();
  await until(() => el("commit").textContent === COMMIT.slice(0, 7), "the footer names the commit");
  assert.equal(el("commit").href, `${REPO}/commit/${COMMIT}`);
  const later = await savedLog(el);
  assert.match(later, new RegExp(`built from ${COMMIT}`));
  assert.equal(later.match(/build\.json still loading/g).length, 1, "only the save made meanwhile says so");
});

for (const [what, build] of [
  ["before it answers", stalled],
  ["in its body", (signal) => ({ ok: true, status: 200, json: () => stalled(signal) })],
]) {
  test(`a build.json that stalls ${what} doesn't hold startup, and the footer says unknown once its timeout fires`, async () => {
    const page = loadPage({ build });
    const { el } = page;
    await until(page.loaded, "startup finishes while build.json is pending");
    started(el);
    const { ms, controller } = page.timeoutOf("build.json") ?? {};
    assert.ok(ms > 0 && ms <= 30000, `waits ${ms} ms`);
    controller.abort(timedOut());
    await until(() => el("commit").textContent !== "main", "the footer changes");
    assert.equal(el("commit").textContent, "an unknown commit");
    assert.equal(el("commit").href, REPO, "the link stays on the repository");
    assert.match(await savedLog(el), /built from an unknown commit \(build\.json: signal timed out\)/);
    await el("lang-ja").click();
    assert.equal(el("commit").textContent, STRINGS.ja["footer.built.unknown"], "in Japanese");
    await el("lang-en").click();
    assert.equal(el("commit").textContent, "an unknown commit", "and back");
  });
}

test("a timeout whose error has no message is logged by its name", async () => {
  const page = loadPage({ boards: stalled, build: stalled });
  const { el } = page;
  await until(() => page.timeoutOf("boards.json") && page.timeoutOf("build.json"), "both are requested with a timeout");
  for (const path of ["boards.json", "build.json"]) page.timeoutOf(path).controller.abort(new DOMException("", "TimeoutError"));
  await page.ready;
  await until(() => el("commit").textContent !== "main", "the footer changes");
  const saved = await savedLog(el);
  assert.match(saved, /boards\.json failed to load \(TimeoutError\)/);
  assert.match(saved, /built from an unknown commit \(build\.json: TimeoutError\)/);
});

for (const [what, build, logged] of [
  ["a fetch that fails", async () => { throw new TypeError("Failed to fetch"); }],
  ["an HTTP 404 page", async () => ({ ok: false, status: 404, json: async () => JSON.parse("<!DOCTYPE html>") }),
    /build\.json: HTTP 404\)/],
  ["an HTTP 500 whose body names a commit", async () => ({ ok: false, status: 500, json: async () => ({ commit: COMMIT }) })],
  ["JSON without a commit", () => answer({})],
  ["a commit that isn't text", () => answer({ commit: 1234567 })],
  ["a commit of spaces", () => answer({ commit: " ".repeat(40) })],
  ["a commit with a trailing newline", () => answer({ commit: `${COMMIT}\n` })],
  ["a commit that is a path to another repository", () => answer({ commit: "../../other/repo" })],
]) {
  test(`build.json as ${what} doesn't hold startup, and the footer says unknown`, async () => {
    const page = loadPage({ build });
    const { el } = page;
    await page.ready;
    started(el);
    await until(() => el("commit").textContent !== "main", "the footer changes");
    assert.equal(el("commit").textContent, "an unknown commit");
    assert.equal(el("commit").href, REPO);
    if (logged) assert.match(await savedLog(el), logged);
  });
}
