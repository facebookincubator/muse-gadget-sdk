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
import { readFile } from "node:fs/promises";
import test from "node:test";

const page = await readFile(new URL("../page.js", import.meta.url), "utf8");
const { flashMinimum } = await import(new URL("../flasher-hooks.js", import.meta.url));
const { hasString, renderRich, t } = await import(new URL("../i18n.js", import.meta.url));
const start = page.indexOf("let board;");
const end = page.indexOf("redraws.push(() => board && showBoardNote());", start);
assert.ok(start >= 0 && end > start);
const makeSelection = (...args) => new Function("boards", "select", "button", "pacing", "$", "fetch",
  "showStatus", "message", "flashMinimum", "hasString", "renderRich", "t",
  page.slice(start, end) + "\nreturn { update, minimum: () => minFlashBytes };")(...args, flashMinimum, hasString, renderRich, t);
// The page's elements by id, each with the text nodes and elements renderRich() gives it.
const pageElements = () => {
  const doc = { createTextNode: (textContent) => ({ textContent }), createElement: (localName) => ({ localName, textContent: "" }) };
  const elements = {};
  const $ = (id) => (elements[id] ??= { ownerDocument: doc, children: [], replaceChildren(...nodes) { this.children = nodes; } });
  return { $, shown: (id) => $(id).children.map((node) => node.textContent).join("") };
};

for (const latest of ["second", "first"]) {
  test(`a stale manifest cannot overwrite the newest selection of ${latest}`, async () => {
    const select = { value: "first" };
    const boards = [{ board: "first" }, { board: "second" }];
    const requests = [];
    let activeManifest;
    const { update, minimum } = makeSelection(boards, select,
      { setAttribute: (_, value) => { activeManifest = value; }, removeAttribute: () => { activeManifest = undefined; } },
      null, pageElements().$,
      () => new Promise((resolve) => requests.push((bytes) =>
        resolve({ json: async () => ({ min_flash_bytes: bytes }) }))),
      () => {}, (key) => key,
    );

    const stale = update();
    select.value = "second";
    const second = update();
    select.value = latest;
    const current = latest === "second" ? second : update();

    requests.at(-1)(16 * 1024 * 1024);
    await current;
    requests[0](4 * 1024 * 1024);
    await stale;
    if (second !== current) {
      requests[1](8 * 1024 * 1024);
      await second;
    }

    assert.equal(activeManifest, `firmware/${latest}/manifest.json`);
    assert.equal(minimum(), 16 * 1024 * 1024);
  });
}

test("a selection that matches no board drops the last board's manifest, note and port option", async () => {
  const select = { value: "muse-aipi" };
  let activeManifest;
  const statuses = [];
  const { $, shown } = pageElements();
  const { update, minimum } = makeSelection([{ board: "muse-aipi", usb: ["303a:1001"] }], select,
    { setAttribute: (_, value) => { activeManifest = value; }, removeAttribute: () => { activeManifest = undefined; } },
    null, $,
    async () => ({ json: async () => ({ min_flash_bytes: 4 * 1024 * 1024 }) }),
    (_, text) => statuses.push(text), (key) => key,
  );
  assert.equal(await update(), true);
  assert.equal(activeManifest, "firmware/muse-aipi/manifest.json");
  assert.equal(shown("board-note"), t("note.muse-aipi").replace(/\*\*|`/g, ""), "the board's note is shown");
  assert.equal($("all-ports-row").hidden, false);
  select.value = "";
  assert.equal(await update(), false);
  assert.equal(activeManifest, undefined);
  assert.equal(minimum(), null);
  assert.deepEqual($("board-note").children, [], "the board note is empty");
  assert.equal($("all-ports-row").hidden, true);
  assert.equal(statuses.at(-1), "install.noBoards");
});

test("ESP Web Tools gets a board's manifest only once the page has its minimum", async () => {
  const select = { value: "first" };
  let activeManifest = "firmware/earlier/manifest.json";
  const statuses = [];
  let answer;
  const { update, minimum } = makeSelection([{ board: "first" }], select,
    { setAttribute: (_, value) => { activeManifest = value; }, removeAttribute: () => { activeManifest = undefined; } },
    null, pageElements().$,
    () => new Promise((resolve) => { answer = (body) => resolve({ json: async () => body }); }),
    (_, text) => statuses.push(text), (key) => key,
  );
  for (const [body, installs] of [[{ min_flash_bytes: 4 * 1024 * 1024 }, true], [{ version: "1.0.0" }, false],
    [{ min_flash_bytes: -1 }, false]]) {
    const pending = update();
    assert.equal(activeManifest, undefined, "while the manifest loads");
    assert.equal(minimum(), null, "while the manifest loads");
    answer(body);
    await pending;
    assert.equal(activeManifest, installs ? "firmware/first/manifest.json" : undefined, JSON.stringify(body));
    assert.equal(statuses.at(-1), installs ? statuses.at(-1) : "install.noManifest", JSON.stringify(body));
  }
});
