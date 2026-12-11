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

// The page runs only scripts from its own site: the vendored ESP Web Tools
// files are the ones SOURCE.json pins, the Content-Security-Policy allows
// scripts from the site alone, and the site the Pages job assembles has every
// script the page loads.

import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { existsSync } from "node:fs";
import { mkdtemp, readdir, readFile, rm, symlink } from "node:fs/promises";
import { tmpdir } from "node:os";
import path from "node:path";
import test from "node:test";
import { fileURLToPath } from "node:url";

const dir = fileURLToPath(new URL("../", import.meta.url));
const vendor = path.join(dir, "vendor/esp-web-tools");
const html = await readFile(path.join(dir, "index.html"), "utf8");
const sha256 = (data) => createHash("sha256").update(data).digest("hex");

test("the vendored ESP Web Tools files are the ones SOURCE.json pins", async () => {
  const source = JSON.parse(await readFile(path.join(vendor, "SOURCE.json"), "utf8"));
  assert.equal(source.package, "esp-web-tools");
  assert.equal(source.tarball, `https://registry.npmjs.org/esp-web-tools/-/esp-web-tools-${source.version}.tgz`);
  assert.match(source.integrity, /^sha512-[A-Za-z0-9+/]{86}==$/);
  assert.match(source.tarball_sha256, /^[0-9a-f]{64}$/);
  // Nothing else is in the directory the Pages job publishes.
  const all = (await readdir(vendor)).sort();
  const files = all.filter((f) => f.endsWith(".js"));
  assert.deepEqual(all.filter((f) => !f.endsWith(".js")),
    [".gitattributes", "LICENSE", "LICENSE-GPL-2.0", "SOURCE.json", "THIRD_PARTY_LICENSES.md"]);
  assert.deepEqual(files, Object.keys(source.files).sort());
  for (const file of files) assert.equal(sha256(await readFile(path.join(vendor, file))), source.files[file], file);
  assert.match(await readFile(path.join(vendor, "LICENSE"), "utf8"), /Apache License\s+Version 2\.0/);
  const notices = await readFile(path.join(vendor, "THIRD_PARTY_LICENSES.md"), "utf8");
  assert.match(notices, /esptool-js/);
  // The stub flashers it ships are GPL-2.0-or-later, with their source named and the license beside them.
  const stubs = notices.slice(notices.indexOf("## The flasher stubs"));
  for (const says of ["stub_flasher_*.js", "GPL-2.0-or-later", "/flasher_stub", "LICENSE-GPL-2.0"]) assert.ok(stubs.includes(says), says);
  assert.match(await readFile(path.join(vendor, "LICENSE-GPL-2.0"), "utf8"), /GNU GENERAL PUBLIC LICENSE\s+Version 2/);
  // flasher-hooks.js patches this version's dialog.
  assert.match(html, new RegExp(`ESP Web Tools ${source.version.replace(/\./g, "\\.")}, vendored`));
  assert.match(await readFile(path.join(dir, "flasher-hooks.js"), "utf8"), new RegExp(`version ${source.version.replace(/\./g, "\\.")} works`));
});

test("the page's policy runs scripts from the site only, and the page has no other kind", () => {
  const head = html.slice(0, html.indexOf("</head>"));
  const policy = head.match(/<meta http-equiv="Content-Security-Policy" content="([^"]+)">/)?.[1];
  assert.ok(policy, "a Content-Security-Policy");
  assert.ok(head.indexOf("Content-Security-Policy") < html.indexOf("<script"), "the policy comes before any script");
  const directives = Object.fromEntries(policy.split(";").map((d) => d.trim().split(/\s+/)).map(([k, ...v]) => [k, v]));
  assert.deepEqual(directives["script-src"], ["'self'"]);
  assert.deepEqual(directives["default-src"], ["'self'"]);
  assert.deepEqual(directives["connect-src"], ["'self'"]);
  assert.deepEqual(directives["object-src"], ["'none'"]);
  assert.deepEqual(directives["base-uri"], ["'none'"]);
  const scripts = [...html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script>/g)];
  assert.ok(scripts.length >= 2);
  for (const [tag, attrs, body] of scripts) {
    const src = attrs.match(/\bsrc="([^"]+)"/)?.[1];
    assert.ok(src && !/^[a-z]+:|^\/\//i.test(src), `a script from the site: ${tag}`);
    assert.equal(body.trim(), "", `no inline script: ${tag}`);
  }
  assert.doesNotMatch(html, /\son[a-z]+="/i, "no inline event handlers");
});

// Every module a script imports, as written (static, side-effect and dynamic),
// and any import from another origin.
const imports = (code) =>
  [...code.matchAll(/(?:\bfrom|\bimport)\s*\(?\s*["'`]([^"'`\s]+\.m?js(?:\?[^"'`\s]*)?)["'`]/g)].map((m) => m[1]);
const remoteImport = /(?:\bfrom|\bimport)\s*\(?\s*["'`](?:[a-z][a-z0-9+.-]*:|\/\/)/i;

test("the site the Pages job assembles has every script the page loads, all from the site and this deploy's", async (t) => {
  // The "Add page" step's file commands, run as written against this checkout.
  const workflow = await readFile(path.join(dir, "../.github/workflows/esp32.yml"), "utf8");
  const step = workflow.slice(workflow.indexOf("- name: Add page"));
  const run = step.slice(step.indexOf("run: |") + 6, step.search(/\n\s*- (?:uses|name):/)).split("\n")
    .map((line) => line.trim()).filter((line) => /^(?:cp|mkdir|python3) /.test(line));
  assert.ok(run.some((line) => line.includes("vendor")), run.join("\n"));
  const work = await mkdtemp(path.join(tmpdir(), "web-flasher-site-"));
  t.after(() => rm(work, { recursive: true, force: true }));
  await symlink(dir, path.join(work, "web-flasher"));
  const commit = "0123456789abcdef0123456789abcdef01234567";
  execFileSync("bash", ["-euc", `mkdir -p site\n${run.join("\n")}`],
    { cwd: work, env: { ...process.env, GITHUB_SHA: commit } });
  const site = path.join(work, "site");
  const deployed = await readFile(path.join(site, "index.html"), "utf8");

  // The page's own modules (the site's top level) are loaded at this deploy's URLs
  // only: a cached module from another deploy is another URL, never paired with them.
  const urls = new Map();   // module file -> the URLs it is loaded at
  const load = (file, spec) => {
    const own = path.dirname(file) === site;
    if (own) assert.ok(spec.endsWith(`?v=${commit}`), `${path.relative(site, file)} at ${spec}`);
    urls.set(file, new Set([...(urls.get(file) ?? []), spec.replace(/^.*\//, "")]));
    return file;
  };
  const seen = new Set();
  const pending = [...deployed.matchAll(/<script\b[^>]*\bsrc="([^"]+)"/g)]
    .map((m) => load(path.join(site, m[1].split("?")[0]), m[1]));
  assert.ok(pending.includes(path.join(site, "page.js")));
  while (pending.length) {
    const file = pending.pop();
    if (seen.has(file)) continue;
    seen.add(file);
    assert.ok(existsSync(file), `the site has ${path.relative(site, file)}`);
    const code = await readFile(file, "utf8");
    assert.doesNotMatch(code, remoteImport, path.relative(site, file));
    for (const spec of imports(code)) {
      assert.match(spec, /^\.\.?\//, `${path.relative(site, file)} imports ${spec}`);
      pending.push(load(path.resolve(path.dirname(file), spec.split("?")[0]), spec));
    }
  }
  assert.ok([...seen].some((f) => path.basename(f).startsWith("install-dialog-")), "the dialog loads");
  assert.ok(seen.has(path.join(site, "flasher-hooks.js")));
  for (const [file, specs] of urls) assert.equal(specs.size, 1, `${path.relative(site, file)} loads once: ${[...specs]}`);

  // A page opened before a later deploy or rollback still opens the install dialog:
  // page.js loads the dialog's module with the page, at the URL the button imports it
  // by on Connect, so the button never needs it from the site again.
  const button = path.join(site, "vendor/esp-web-tools/install-button.js");
  const [dialog] = imports(await readFile(button, "utf8")).filter((s) => /install-dialog-/.test(s))
    .map((s) => path.resolve(path.dirname(button), s));
  assert.ok(dialog && existsSync(dialog), "the button imports the dialog");
  const eager = imports(await readFile(path.join(site, "page.js"), "utf8"))
    .filter((s) => path.resolve(site, s) === dialog);
  assert.deepEqual(eager, [`./vendor/esp-web-tools/${path.basename(dialog)}`], "page.js loads the dialog's module itself");
});
