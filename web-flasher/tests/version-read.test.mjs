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
import test from "node:test";

import { LocalizedError } from "../i18n.js";
import { readGadgetVersion } from "../version-read.js";

// A port whose first `failures` opens throw errorName (a close still finishing), then answers ">version".
function port(failures = 0, errorName = "InvalidStateError") {
  let controller;
  const p = {
    calls: 0, writes: [], signals: [], closes: 0,
    readable: null, writable: null,
    async open() {
      this.calls++;
      if (this.calls <= failures) {
        throw new DOMException("The port is already open.", errorName);
      }
      this.readable = new ReadableStream({ start(c) { controller = c; } });
      this.writable = new WritableStream({
        write(value) {
          p.writes.push(new TextDecoder().decode(value));
          controller.enqueue(new TextEncoder().encode("@version 1.2.3\n"));
        },
      });
    },
    async setSignals(signals) { this.signals.push(signals); },
    async close() {
      this.closes++;
      this.readable = this.writable = null;
    },
  };
  return p;
}

test("waits for closing to finish even when both streams are already null", async () => {
  const p = port(2);
  const found = await readGadgetVersion(p, { firstAskMs: 0, timeoutMs: 3000, openRetryMs: 1 });
  assert.deepEqual(found, { version: "1.2.3", source: "answer" });
  assert.equal(p.calls, 3);
  assert.deepEqual(p.writes, ["\n>version\n"]);
  assert.equal(p.closes, 1);
  assert.deepEqual(p.signals, [{ dataTerminalReady: false, requestToSend: false }]);
});

test("does not retry permission or I/O failures or close another owner", async () => {
  for (const name of ["SecurityError", "NetworkError"]) {
    const p = port(1, name);
    await assert.rejects(readGadgetVersion(p, { firstAskMs: 0, timeoutMs: 3000 }), /Couldn't open the port/);
    assert.equal(p.calls, 1);
    assert.equal(p.closes, 0);
    assert.equal(p.writes.length, 0);
  }
});

// A port that opens, then hands out `readable` instead of a stream that answers.
function portReading(readable) {
  const p = port();
  const open = p.open;
  p.open = async function () {
    await open.call(this);
    this.readable = readable();
  };
  return p;
}
const lost = () => new DOMException("The device has been lost.", "NetworkError");
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

test("a port that can't be opened, or whose reader can't be had, rejects with why", async () => {
  // A port another program holds; the browser's message ends in a full stop the brackets drop.
  const busy = port(1, "NetworkError");
  await assert.rejects(readGadgetVersion(busy, { firstAskMs: 0, timeoutMs: 3000 }), (e) => {
    assert.ok(e instanceof LocalizedError);
    assert.equal(e.message, "Couldn't open the port (The port is already open). Close any other tab or program using it, then try again.");
    assert.equal(e.reason, "The port is already open");
    return true;
  });
  assert.equal(busy.closes, 0);

  // A port the browser won't let this page open (a permission or policy).
  const denied = port();
  denied.open = async () => { throw new DOMException("Access denied.", "SecurityError"); };
  await assert.rejects(readGadgetVersion(denied, { firstAskMs: 0, timeoutMs: 3000 }), (e) => {
    assert.equal(e.message, "Couldn't open the port (Access denied). Reload the page and try again.");
    return true;
  });

  // An error with no message shows its name.
  const blank = port();
  blank.open = async () => { throw new DOMException("", "NetworkError"); };
  await assert.rejects(readGadgetVersion(blank, { firstAskMs: 0, timeoutMs: 3000 }), (e) => {
    assert.equal(e.reason, "NetworkError");
    return true;
  });

  const noReader = portReading(() => ({ getReader() { throw new TypeError("no reader"); } }));
  await assert.rejects(readGadgetVersion(noReader, { firstAskMs: 0, timeoutMs: 3000 }), (e) => {
    assert.ok(e instanceof LocalizedError);
    assert.equal(e.message, "Couldn't read the port (no reader). Unplug the gadget, plug it back in and try again.");
    return true;
  });
  assert.equal(noReader.closes, 1, "the port it opened is closed");
});

test("a read that fails rejects with why once the port is closed, without waiting out the timeout", async () => {
  const p = portReading(() => new ReadableStream({ pull(c) { c.error(lost()); } }));
  const started = Date.now();
  await assert.rejects(readGadgetVersion(p, { firstAskMs: 0, timeoutMs: 10000 }), (e) => {
    assert.ok(e instanceof LocalizedError);
    assert.equal(e.message, "Couldn't read the port (The device has been lost). Unplug the gadget, plug it back in and try again.");
    assert.equal(p.closes, 1, "closed before it rejects");
    return true;
  });
  assert.ok(Date.now() - started < 5000, `${Date.now() - started} ms`);
});

test("a read that fails while a write is stuck is told at once, not as a write timeout, and rejects once the write settles", async () => {
  let failRead;
  let finishWrite;
  let writeStarted;
  const writing = new Promise((resolve) => { writeStarted = resolve; });
  const p = port();
  p.open = async function () {
    this.readable = new ReadableStream({ start(c) { failRead = () => c.error(lost()); } });
    this.writable = new WritableStream({
      write: () => new Promise((resolve) => {
        finishWrite = resolve;
        writeStarted();
      }),
    });
  };
  let timedOut = false;
  let heard = null;
  let settled = false;
  const reading = readGadgetVersion(p, {
    firstAskMs: 0, timeoutMs: 100, onWriteTimeout: () => { timedOut = true; }, onReadError: (e) => { heard = e; },
  });
  reading.catch(() => {}).finally(() => { settled = true; });
  await writing;
  failRead();
  await sleep(200);   // past the 100 ms deadline, with the write still out
  assert.equal(heard?.message, "Couldn't read the port (The device has been lost). Unplug the gadget, plug it back in and try again.");
  assert.equal(timedOut, false, "no write timeout");
  assert.equal(settled, false, "the call waits for the write");
  assert.equal(p.closes, 0, "the port stays open while the write is out");
  finishWrite();
  await assert.rejects(reading, (e) => {
    assert.equal(e, heard);
    assert.equal(p.closes, 1);
    return true;
  });
});

test("a version read before the read fails still counts", async () => {
  const lines = ["@version 1.2.3\n"];
  const p = portReading(() => new ReadableStream({
    pull(c) {
      if (lines.length) c.enqueue(new TextEncoder().encode(lines.shift()));
      else c.error(lost());
    },
  }));
  assert.deepEqual(await readGadgetVersion(p, { firstAskMs: 0, timeoutMs: 3000 }), { version: "1.2.3", source: "answer" });
  assert.equal(p.closes, 1);
});

test("a version read before the read fails while a write is stuck still gets the write timeout at the deadline", async () => {
  let ctl;
  let finishWrite;
  let writeStarted;
  const writing = new Promise((resolve) => { writeStarted = resolve; });
  const p = port();
  p.open = async function () {
    this.readable = new ReadableStream({ start(c) { ctl = c; } });
    this.writable = new WritableStream({
      write: () => new Promise((resolve) => {
        finishWrite = resolve;
        writeStarted();
      }),
    });
  };
  let timedOut = false;
  let heard = null;
  let settled = false;
  const reading = readGadgetVersion(p, {
    firstAskMs: 0, timeoutMs: 100, onWriteTimeout: () => { timedOut = true; }, onReadError: (e) => { heard = e; },
  });
  reading.catch(() => {}).finally(() => { settled = true; });
  await writing;
  ctl.enqueue(new TextEncoder().encode("@version 1.2.3\n"));
  await sleep(20);
  ctl.error(lost());
  await sleep(200);   // past the 100 ms deadline, with the write still out
  assert.equal(timedOut, true, "the stalled port is told");
  assert.equal(heard, null, "a read failure after the version isn't told");
  assert.equal(settled, false, "the call waits for the write");
  assert.equal(p.closes, 0, "the port stays open while the write is out");
  finishWrite();
  await assert.rejects(reading, (e) => {
    assert.equal(e.i18n?.key, "version.writeTimeout");
    assert.equal(p.closes, 1);
    return true;
  });
});

test("a gadget that never answers resolves to null, not an error", async () => {
  const p = portReading(() => new ReadableStream());
  assert.equal(await readGadgetVersion(p, { firstAskMs: 0, askEveryMs: 50, timeoutMs: 200 }), null);
  assert.ok(p.writes.length >= 2, `asked ${p.writes.length} times`);
  assert.equal(p.closes, 1);
});

test("does not wait for an already open port owned by another reader", async () => {
  const p = port();
  await p.open();
  p.open = async () => {
    p.calls++;
    throw new DOMException("The port is already open.", "InvalidStateError");
  };
  await assert.rejects(readGadgetVersion(p, { firstAskMs: 0, timeoutMs: 3000 }), /Couldn't open the port/);
  assert.equal(p.calls, 2);
  assert.equal(p.closes, 0);
  assert.equal(p.writes.length, 0);
  assert.ok(p.readable);
  assert.ok(p.writable);
  await p.readable.cancel();
  await p.writable.close();
});

test("fails within a bounded deadline when the port stays busy", async () => {
  const p = port(Infinity);
  const started = Date.now();
  await assert.rejects(readGadgetVersion(p, { openTimeoutMs: 30, openRetryMs: 5 }), /Couldn't open the port/);
  assert.ok(p.calls > 1);
  assert.ok(Date.now() - started >= 30);
  assert.ok(Date.now() - started < 1000);
  assert.equal(p.closes, 0);
  assert.equal(p.writes.length, 0);
});
