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

import { setLanguage } from "../i18n.js";
import { installPacedSerial } from "../paced-serial.js";
import { sendSdkToken } from "../sdk-token.js";

const token = "mgst_" + "A".repeat(43);
// A send first writes a lone newline, ending a command an earlier send left half-written; the fakes answer commands.
const isFlush = (bytes) => new TextDecoder().decode(bytes) === "\n";

test("a stalled paced token write reports the timeout before releasing the port", { timeout: 5000 }, async () => {
  let finishWrite;
  let closed = false;
  class Port {
    constructor() {
      this.readable = new ReadableStream();
      this.serialWritable = new WritableStream({
        write: () => new Promise((resolve) => { finishWrite = resolve; }),
      });
    }
    get writable() { return this.serialWritable; }
    async open() {}
    async setSignals() {}
    async close() {
      assert.equal(this.readable.locked, false);
      assert.equal(this.serialWritable.locked, false);
      assert.equal(this.writable.locked, false);
      closed = true;
    }
  }
  installPacedSerial(Port).set({ chunk: 128, factor: 0 });
  const port = new Port();
  let reportTimeout;
  const reported = new Promise((resolve) => { reportTimeout = resolve; });
  const send = sendSdkToken(port, token, {
    timeoutMs: 1500,
    onWriteTimeout: reportTimeout,
  });
  const rejected = assert.rejects(send, (error) => error.i18n?.key === "token.writeTimeout");
  try {
    const error = await Promise.race([reported, send]);
    assert.equal(error.i18n.key, "token.writeTimeout");
    assert.equal(port.serialWritable.locked, true);
    assert.equal(closed, false);
  } finally {
    finishWrite?.();
  }
  await rejected;
  assert.equal(closed, true);
});

test("an acknowledged token write still succeeds and closes the port", async () => {
  let reader;
  let closed = false;
  const port = {
    readable: new ReadableStream({ start: (controller) => { reader = controller; } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return;
        assert.equal(new TextDecoder().decode(bytes), "\n>sdk_token=" + token + "\n");
        reader.enqueue(new TextEncoder().encode("@sdk_token ok\n"));
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { closed = true; },
  };
  await sendSdkToken(port, token);
  assert.equal(closed, true);
  assert.equal(port.readable.locked, false);
  assert.equal(port.writable.locked, false);
});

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
          if (isFlush(value)) return undefined;
          p.writes.push(new TextDecoder().decode(value));
          controller.enqueue(new TextEncoder().encode("@sdk_token ok\n"));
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
  await sendSdkToken(p, token, { retryMs: 10, openRetryMs: 1 });
  assert.equal(p.calls, 3);
  assert.deepEqual(p.writes, [`\n>sdk_token=${token}\n`]);
  assert.equal(p.closes, 1);
  assert.deepEqual(p.signals, [{ dataTerminalReady: false, requestToSend: false }]);
});

test("does not retry permission or I/O failures or close another owner", async () => {
  for (const [name, key] of [["SecurityError", "token.openDenied"], ["NetworkError", "token.openFailed"]]) {
    const p = port(1, name);
    await assert.rejects(sendSdkToken(p, token), (error) => error.i18n?.key === key);
    assert.equal(p.calls, 1);
    assert.equal(p.closes, 0);
    assert.equal(p.writes.length, 0);
  }
});

// The error a send rejects with when every open of its port throws `error`.
async function openFailure(error) {
  const p = port();
  p.open = async () => { throw error; };
  let thrown;
  await assert.rejects(sendSdkToken(p, token), (e) => { thrown = e; return true; });
  assert.equal(p.closes, 0);
  return thrown;
}

const ja = (fn) => {
  setLanguage("ja");
  try {
    fn();
  } finally {
    setLanguage("en");
  }
};

test("a failed open says why without the browser's full stop, and a denied one says to reload, in both languages", async () => {
  const busy = await openFailure(new DOMException("Failed to open serial port.", "NetworkError"));
  const denied = await openFailure(new DOMException("Access denied.", "SecurityError"));
  const blank = await openFailure(new DOMException("", "NetworkError"));
  const plain = await openFailure(" The port is busy. ");
  const nothings = [await openFailure(null), await openFailure(undefined), await openFailure("")];
  const advice = "Close any other tab or program using it, or unplug the gadget and plug it back in, then try again.";
  const jaAdvice = "このポートを使っている他のタブやプログラムを閉じるか、実機のUSBを抜き差ししてから、もう一度お試しください。";
  assert.equal(busy.message, `Couldn't open the port (Failed to open serial port). ${advice}`);
  assert.equal(denied.message, "Couldn't open the port (Access denied). Reload the page and try again.");
  assert.equal(blank.message, `Couldn't open the port (NetworkError). ${advice}`);
  assert.equal(plain.message, `Couldn't open the port (The port is busy). ${advice}`);
  for (const nothing of nothings) assert.equal(nothing.message, `Couldn't open the port (unknown error). ${advice}`);
  ja(() => {
    assert.equal(busy.message, `ポートを開けませんでした（Failed to open serial port）。${jaAdvice}`);
    assert.equal(denied.message, "ポートを開けませんでした（Access denied）。ページを再読み込みして、もう一度お試しください。");
    for (const nothing of nothings) assert.equal(nothing.message, `ポートを開けませんでした（不明なエラー）。${jaAdvice}`);
  });
});

// A port that opens, then hands out readable(port) instead of a stream that answers.
function portReading(readable) {
  const p = port();
  const open = p.open;
  p.open = async function () {
    await open.call(this);
    this.readable = readable(this);
  };
  return p;
}
const framingError = () => new DOMException("Framing error.", "FramingError");
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

test("a port that opens with no stream to read says so at once, then closes it", async () => {
  const p = portReading(() => null);
  const events = [];
  const close = p.close;
  p.close = async function () {
    events.push("close");
    return close.call(this);
  };
  let heard = null;
  await assert.rejects(sendSdkToken(p, token, { onReadError: (e) => { heard = e; events.push("told"); } }), (error) => {
    assert.equal(error, heard);
    return true;
  });
  assert.deepEqual(events, ["told", "close"]);
  assert.equal(p.writes.length, 0);
  assert.equal(heard.message, "Couldn't read the port: the connection dropped as soon as the port opened. Unplug the gadget, plug it back in and try again.");
  ja(() => assert.equal(heard.message, "ポートを読み取れませんでした。ポートを開いた直後に接続が切れました。実機のUSBを抜き差しして、もう一度お試しください。"));
});

test("a stream another reader holds stays theirs: the send says why, and the close it tries fails", async () => {
  let controller;
  const stream = new ReadableStream({ start(c) { controller = c; } });
  const theirs = stream.getReader();
  let why;
  try {
    stream.getReader();
  } catch (e) {
    why = e.message.replace(/\.$/, "");
  }
  const p = portReading(() => stream);
  let closeFailed = false;
  // As in Web Serial, close() cancels the readable first, which fails while another reader holds it.
  p.close = async function () {
    this.closes++;
    try {
      await this.readable?.cancel();
    } catch (e) {
      closeFailed = true;
      throw e;
    }
    this.readable = this.writable = null;
  };
  let heard = null;
  await assert.rejects(sendSdkToken(p, token, { onReadError: (e) => { heard = e; } }), (error) => {
    assert.equal(error, heard);
    return true;
  });
  assert.equal(heard.message, `Couldn't read the port (${why}). Unplug the gadget, plug it back in and try again.`);
  ja(() => assert.equal(heard.message, `ポートを読み取れませんでした（${why}）。実機のUSBを抜き差しして、もう一度お試しください。`));
  assert.equal(p.closes, 1, "it tried to close the port once");
  assert.equal(closeFailed, true, "the close failed");
  assert.equal(p.readable, stream, "so the port is still open");
  assert.equal(stream.locked, true, "the other reader keeps its lock");
  controller.enqueue(new Uint8Array([7]));
  assert.deepEqual((await theirs.read()).value, new Uint8Array([7]), "and still reads");
  assert.equal(p.writes.length, 0);
});

const lost = () => new DOMException("The device has been lost.", "NetworkError");

// A port whose stream fails with error() as the token goes out, after "@sdk_token ok" if `answers`. From then
// on port.readable gives `after`: "fresh" (a new, silent stream), "none", or "same" (the failed stream).
function failingPort(error, { answers = false, after = "fresh" } = {}) {
  let controller;
  let failed = false;
  const first = new ReadableStream({ start(c) { controller = c; } });
  const fresh = new ReadableStream();
  const p = {
    writes: [], closes: 0, taken: 0,
    get readable() {
      if (!failed || after === "same") return first;
      if (after !== "fresh") return null;
      p.taken++;
      return fresh;
    },
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        if (answers) controller.enqueue(new TextEncoder().encode("@sdk_token ok\n"));
        failed = true;
        controller.error(error());
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  return p;
}

test("a fatal read error mid-send is told at once and rejects promptly, unless the gadget had already answered", async () => {
  const cases = [
    ["a lost device, though a fresh stream is on offer", lost, {}, "The device has been lost", 0],
    ["an unknown error", () => new DOMException("It broke.", "UnknownError"), {}, "It broke", 0],
    ["a framing error with no stream after it", framingError, { after: "none" }, "Framing error", 1],
    ["a framing error that leaves only the failed stream", framingError, { after: "same" }, "Framing error", 1],
    ["a lost device after the answer", lost, { answers: true }, null, 0],
    ["a framing error after the answer", framingError, { answers: true }, null, 0],
  ];
  await Promise.all(cases.map(async ([what, error, options, why, retries]) => {
    const p = failingPort(error, options);
    let heard = null;
    let told = 0;
    let retried = 0;
    const started = Date.now();
    const send = sendSdkToken(p, token, {
      timeoutMs: 10000, onReadError: (e) => { heard = e; told++; }, onReadRetry: () => { retried++; },
    });
    if (why === null) {
      await send;
      assert.equal(heard, null, `${what}: a read that ends after the answer isn't a failure`);
    } else {
      await assert.rejects(send, (e) => {
        assert.equal(e, heard, what);
        assert.equal(e.message, `Couldn't read the port (${why}). Unplug the gadget, plug it back in and try again.`, what);
        return true;
      });
      assert.equal(told, 1, what);
    }
    assert.ok(Date.now() - started < 5000, `${what}: after ${Date.now() - started} ms`);
    assert.equal(retried, retries, what);
    if (why === null) assert.equal(p.taken, 0, `${what}: no fresh stream is taken`);
    assert.equal(p.writes.length, 1, `${what}: nothing more is written`);
    assert.equal(p.closes, 1, what);
  }));
});

test("a recoverable read error is heard and the send reads on to the gadget's answer on a fresh stream", async () => {
  await Promise.all(["FramingError", "ParityError", "BufferOverrunError", "BreakError"].map(async (name) => {
    const error = new DOMException(`${name}.`, name);
    let controller;
    let stream = new ReadableStream({ start(c) { controller = c; } });
    const p = {
      writes: [], closes: 0,
      get readable() { return stream; },
      writable: new WritableStream({
        write(bytes) {
          if (isFlush(bytes)) return undefined;
          p.writes.push(new TextDecoder().decode(bytes));
          if (p.writes.length > 1) return;
          // The line garbles as the token goes out; the browser's next stream carries the gadget's answer.
          controller.error(error);
          stream = new ReadableStream({ start: (c) => c.enqueue(new TextEncoder().encode("@sdk_token ok\n")) });
        },
      }),
      async open() {},
      async setSignals() {},
      async close() { this.closes++; },
    };
    const retried = [];
    let heard = null;
    await sendSdkToken(p, token, { onReadError: (e) => { heard = e; }, onReadRetry: (e) => retried.push(e) });
    assert.deepEqual(retried, [error], name);
    assert.equal(heard, null, name);
    assert.equal(p.writes.length, 1, name);
    assert.equal(p.closes, 1, name);
  }));
});

test("recoverable read errors until the deadline end in no answer, not a read failure", async () => {
  // Every stream the port hands out breaks 20 ms after it's made.
  let current = null;
  const p = {
    writes: [], closes: 0, streams: 0,
    get readable() {
      if (!current) {
        p.streams++;
        current = new ReadableStream({
          start: (c) => {
            setTimeout(() => {
              current = null;
              c.error(new DOMException("Break received.", "BreakError"));
            }, 20);
          },
        });
      }
      return current;
    },
    writable: new WritableStream({ write(bytes) { if (isFlush(bytes)) return undefined; p.writes.push(new TextDecoder().decode(bytes)); } }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  let heard = null;
  let retried = 0;
  const started = Date.now();
  await assert.rejects(
    sendSdkToken(p, token, { timeoutMs: 1600, retryMs: 200, onReadError: (e) => { heard = e; }, onReadRetry: () => { retried++; } }),
    (error) => error.i18n?.key === "token.noAnswer",
  );
  assert.ok(Date.now() - started >= 1600, `${Date.now() - started} ms`);
  assert.equal(heard, null);
  assert.ok(retried >= 5, `read on ${retried} times`);
  assert.ok(p.streams > retried - 1, `${p.streams} streams`);
  assert.ok(p.writes.length >= 2, `${p.writes.length} writes`);
  assert.equal(p.closes, 1);
});

// A port whose stream fails with a FramingError right after sending `before` as the token goes out; the browser's
// next stream sends `after`, and every stream after that is silent.
function splitPort(before, after) {
  const encode = (text) => new TextEncoder().encode(text);
  let controller;
  let stream = new ReadableStream({ start(c) { controller = c; } });
  const p = {
    writes: [], closes: 0,
    get readable() { return stream; },
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        if (p.writes.length > 1) return;
        controller.enqueue(encode(before));
        controller.error(framingError());
        stream = new ReadableStream({ start: (c) => c.enqueue(encode(after)) });
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  return p;
}

test("a line cut by a recoverable error is no answer: a split ok isn't taken, and a split error doesn't mask a clean ok", async () => {
  const [split, masked] = [splitPort("@sdk_token o", "k\n"), splitPort("@sdk_token error ", "@sdk_token ok\n")];
  const [noAnswer, stored] = await Promise.allSettled([
    sendSdkToken(split, token, { timeoutMs: 1500, retryMs: 200 }),
    sendSdkToken(masked, token, { timeoutMs: 1500, retryMs: 200 }),
  ]);
  assert.equal(noAnswer.reason?.i18n?.key, "token.noAnswer", "half an ok before the gap and the rest after it");
  assert.ok(split.writes.length >= 2, "so the send keeps asking");
  assert.equal(stored.status, "fulfilled", `half an error, then a clean ok: ${stored.reason?.message}`);
  assert.equal(masked.writes.length, 1);
  assert.equal(split.closes + masked.closes, 2);
});

test("streams that fail as they're made still let the send write, and it ends in no answer at its deadline", async () => {
  const p = {
    writes: [], closes: 0, streams: 0,
    // Each stream the port hands out is already broken.
    get readable() {
      p.streams++;
      return new ReadableStream({ start: (c) => c.error(new DOMException("Break received.", "BreakError")) });
    },
    writable: new WritableStream({ write(bytes) { if (isFlush(bytes)) return undefined; p.writes.push(new TextDecoder().decode(bytes)); } }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  let heard = null;
  let retried = 0;
  const started = Date.now();
  await assert.rejects(
    sendSdkToken(p, token, { timeoutMs: 1500, retryMs: 200, onReadError: (e) => { heard = e; }, onReadRetry: () => { retried++; } }),
    (error) => error.i18n?.key === "token.noAnswer",
  );
  const took = Date.now() - started;
  assert.ok(took >= 1500 && took < 3500, `${took} ms`);
  assert.ok(p.writes.length >= 2, `${p.writes.length} writes`);
  assert.ok(retried >= 2, `read on ${retried} times`);
  assert.equal(heard, null);
  assert.equal(p.closes, 1);
});

test("an answer is told at once and stands: a write failing after it changes nothing, and one still out at the deadline gets the stalled-port notice", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  // A retry write that fails just after the gadget's answer to the first (the gadget restarting).
  let replies;
  const failing = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        failing.writes.push(new TextDecoder().decode(bytes));
        if (failing.writes.length < 2) return undefined;
        replies.enqueue(encode("@sdk_token ok\n"));
        return new Promise((resolve, reject) => setTimeout(() => reject(lost()), 20));
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  // A first write still out at the deadline, with the answer arriving while it is.
  let answer;
  let finishWrite;
  const stuck = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { answer = () => c.enqueue(encode("@sdk_token ok\n")); } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        stuck.writes.push(new TextDecoder().decode(bytes));
        setTimeout(answer, 50);
        return new Promise((resolve) => { finishWrite = resolve; });
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  const heard = { failing: [], stuck: [] };
  const listen = (log) => ({
    onAnswered: (e) => log.push(e === null ? "stored" : e.i18n.key),
    onWriteTimeout: (e) => log.push(e),
    onReadError: (e) => log.push(e),
  });
  let stuckSettled = false;
  const sending = [
    sendSdkToken(failing, token, { retryMs: 200, ...listen(heard.failing) }),
    sendSdkToken(stuck, token, { timeoutMs: 1450, ...listen(heard.stuck) }),
  ];
  sending[1].finally(() => { stuckSettled = true; });
  await sleep(1300);   // the answer is in; the deadline is still to come
  assert.deepEqual(heard.stuck, ["stored"], "the answer is told at once");
  assert.equal(stuckSettled, false, "while the write keeps the port");
  await sleep(350);   // past the deadline
  assert.equal(heard.stuck.length, 2);
  const notice = heard.stuck[1];
  assert.equal(notice.message, "The gadget stored your token, but the serial port is stuck. Unplug the gadget to release it, then plug it back in and set it up in the Muse app.");
  ja(() => assert.equal(notice.message, "実機にトークンは保存されましたが、シリアルポートが止まっています。実機のUSBを抜いてポートを解放し、挿し直してからMuseアプリでセットアップしてください。"));
  assert.equal(stuckSettled, false);
  assert.equal(stuck.closes, 0, "the stuck write keeps the port");
  finishWrite();
  const results = await Promise.allSettled(sending);
  assert.deepEqual(results.map((r) => r.status), ["fulfilled", "fulfilled"], results.map((r) => r.reason?.message).join(" / "));
  assert.deepEqual(heard.failing, ["stored"], "a write failing after the answer is no failure");
  assert.equal(failing.writes.length, 2);
  assert.equal(failing.closes, 1);
  assert.equal(stuck.closes, 1);
});

test("the gadget's first reply stands: a later one doesn't overwrite it", async () => {
  await Promise.all([
    ["@sdk_token ok\n", "@sdk_token error storage\n", null],
    ["@sdk_token error invalid\n", "@sdk_token ok\n", "token.rejected"],
  ].map(async ([first, second, key]) => {
    const encode = (text) => new TextEncoder().encode(text);
    let replies;
    let finishWrite;
    const p = {
      writes: [], closes: 0,
      readable: new ReadableStream({ start(c) { replies = c; } }),
      writable: new WritableStream({
        // The replies come in separate chunks while the write is still out.
        write(bytes) {
          if (isFlush(bytes)) return undefined;
          p.writes.push(new TextDecoder().decode(bytes));
          setTimeout(() => replies.enqueue(encode(first)), 10);
          setTimeout(() => replies.enqueue(encode(second)), 30);
          setTimeout(() => finishWrite(), 60);
          return new Promise((resolve) => { finishWrite = resolve; });
        },
      }),
      async open() {},
      async setSignals() {},
      async close() { this.closes++; },
    };
    const answers = [];
    const send = sendSdkToken(p, token, { onAnswered: (e) => answers.push(e) });
    if (key === null) {
      await send;
      assert.deepEqual(answers, [null], first);
    } else {
      await assert.rejects(send, (e) => {
        assert.equal(e.i18n.key, key, first);
        assert.deepEqual(answers, [e], `${first}: the same error is told at once`);
        return true;
      });
    }
    assert.equal(p.writes.length, 1, first);
    assert.equal(p.closes, 1, first);
  }));
});

test("a refusal followed by an ok ends stored when a retry was out: the retry was stored after a cut first command", async () => {
  // The gadget, still booting when the first command came, refused what it caught of it, then stored the
  // retry: both replies come together, in one read or two.
  await Promise.all([
    ["@sdk_token error invalid\n@sdk_token ok\n"],
    ["@sdk_token error invalid\n", "@sdk_token ok\n"],
  ].map(async (chunks) => {
    const encode = (text) => new TextEncoder().encode(text);
    let replies;
    const p = {
      writes: [], closes: 0,
      readable: new ReadableStream({ start(c) { replies = c; } }),
      writable: new WritableStream({
        write(bytes) {
          if (isFlush(bytes)) return undefined;
          p.writes.push(new TextDecoder().decode(bytes));
          if (p.writes.length === 2) setTimeout(() => chunks.forEach((chunk) => replies.enqueue(encode(chunk))), 10);
        },
      }),
      async open() {},
      async setSignals() {},
      async close() { this.closes++; },
    };
    const answers = [];
    await sendSdkToken(p, token, { retryMs: 100, timeoutMs: 5000, onAnswered: (e) => answers.push(e) });
    assert.deepEqual(answers, [null], chunks.join("|"));
    assert.equal(p.writes.length, 2, chunks.join("|"));
    assert.equal(p.closes, 1, chunks.join("|"));
  }));
});

test("a refusal with a retry out that never answers is told once the retry has had its time, with no more writes", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        if (p.writes.length === 2) setTimeout(() => replies.enqueue(encode("@sdk_token error invalid\n")), 10);
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  const answers = [];
  const began = Date.now();
  await assert.rejects(sendSdkToken(p, token, { retryMs: 300, timeoutMs: 20000, onAnswered: (e) => answers.push(e) }),
    (e) => e.i18n?.key === "token.rejected");
  const after = Date.now() - began;
  assert.ok(after < 1000 + 300 + 300 + 500, `told after ${after} ms`);
  assert.equal(answers.length, 1);
  assert.equal(answers[0].i18n.key, "token.rejected");
  assert.equal(p.writes.length, 2, "no write after the refusal");
  assert.equal(p.closes, 1);
});

test("a reply before the send's first command is an earlier command's, not this one's answer", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; setTimeout(() => c.enqueue(encode("@sdk_token ok\n")), 100); } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        setTimeout(() => replies.enqueue(encode("@sdk_token error storage\n")), 10);
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  await assert.rejects(sendSdkToken(p, token, { retryMs: 300, timeoutMs: 5000 }),
    (e) => e.i18n?.key === "token.storeFailed");
  assert.equal(p.writes.length, 1, "the command was sent");
});

test("a refusal with a retry still being written waits for the retry's own answer once it's out", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        if (p.writes.length !== 2) return undefined;
        // The first command's refusal comes while the retry is still going out, slower than a retry's time.
        setTimeout(() => replies.enqueue(encode("@sdk_token error invalid\n")), 20);
        return new Promise((resolve) => setTimeout(() => {
          resolve();
          setTimeout(() => replies.enqueue(encode("@sdk_token ok\n")), 50);
        }, 700));
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  const answers = [];
  await sendSdkToken(p, token, { retryMs: 200, timeoutMs: 10000, onAnswered: (e) => answers.push(e) });
  assert.deepEqual(answers, [null]);
  assert.equal(p.writes.length, 2);
  assert.equal(p.closes, 1);
});

test("a read that fails while a retry is unanswered after a refusal is told as a read failure, not a refusal", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        if (p.writes.length !== 2) return;
        setTimeout(() => replies.enqueue(encode("@sdk_token error invalid\n")), 10);
        setTimeout(() => replies.error(new DOMException("The device has been lost.", "NetworkError")), 60);
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  await assert.rejects(sendSdkToken(p, token, { retryMs: 300, timeoutMs: 5000 }),
    (e) => e.i18n?.key === "token.readFailed");
  assert.equal(p.writes.length, 2);
  assert.equal(p.closes, 1);
});

test("a command an interrupted send left half-written on the gadget is refused before this send's own, which decides", async () => {
  // The gadget as its console reads lines: a line starting ">sdk_token=" gets ok for a valid token, else a refusal.
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  let line = ">sdk_token=mgst_AAAA";   // what the interrupted send got out
  const said = [];
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; } }),
    writable: new WritableStream({
      write(bytes) {
        p.writes.push(new TextDecoder().decode(bytes));
        for (const ch of new TextDecoder().decode(bytes)) {
          if (ch !== "\n") { line += ch; continue; }
          if (line.startsWith(">sdk_token=")) {
            const reply = line === `>sdk_token=${token}` ? "@sdk_token ok" : "@sdk_token error invalid";
            said.push(reply);
            setTimeout(() => replies.enqueue(encode(`${reply}\n`)), 2);
          }
          line = "";
        }
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  const answers = [];
  await sendSdkToken(p, token, { retryMs: 300, timeoutMs: 5000, onAnswered: (e) => answers.push(e) });
  assert.deepEqual(said, ["@sdk_token error invalid", "@sdk_token ok"], "the old command was refused, ours stored");
  assert.deepEqual(answers, [null]);
  assert.equal(p.closes, 1);
});

test("a late refusal of the half-written command, read with this send's ok, leaves the ok deciding", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;   // the gadget's refusal of the old line comes late, with our ok
        p.writes.push(new TextDecoder().decode(bytes));
        setTimeout(() => replies.enqueue(encode("@sdk_token error invalid\n@sdk_token ok\n")), 5);
        return undefined;
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  const answers = [];
  await sendSdkToken(p, token, { retryMs: 300, timeoutMs: 5000, onAnswered: (e) => answers.push(e) });
  assert.deepEqual(answers, [null]);
  assert.equal(p.writes.length, 1);
});

test("a deadline that passes while the gadget boots sends nothing, not even the newline", async () => {
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream(),
    writable: new WritableStream({ write(bytes) { p.writes.push(new TextDecoder().decode(bytes)); } }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  await assert.rejects(sendSdkToken(p, token, { timeoutMs: 500 }), (e) => e.i18n?.key === "token.noAnswer");
  assert.deepEqual(p.writes, []);
  assert.equal(p.closes, 1);
});

test("a reply line begun before this send's command is an earlier one's, even when it ends after the command", async () => {
  const encode = (text) => new TextEncoder().encode(text);
  let replies;
  const p = {
    writes: [], closes: 0,
    readable: new ReadableStream({ start(c) { replies = c; setTimeout(() => c.enqueue(encode("@sdk_token ok\r")), 100); } }),
    writable: new WritableStream({
      write(bytes) {
        if (isFlush(bytes)) return undefined;
        p.writes.push(new TextDecoder().decode(bytes));
        setTimeout(() => replies.enqueue(encode("\n@sdk_token error storage\n")), 10);
        return undefined;
      },
    }),
    async open() {},
    async setSignals() {},
    async close() { this.closes++; },
  };
  await assert.rejects(sendSdkToken(p, token, { retryMs: 300, timeoutMs: 5000 }),
    (e) => e.i18n?.key === "token.storeFailed");
  assert.equal(p.writes.length, 1);
});

test("an answer that comes while a write stuck past the deadline is still out is told, then that the port is still stuck, with a refusal kept in view", async () => {
  await Promise.all([
    ["@sdk_token ok\n", ["token.writeTimeout", "stored", "token.storedStalled"], null],
    ["@sdk_token error invalid\n", ["token.writeTimeout", "token.rejected", "token.refusedStalled"], "token.rejected"],
  ].map(async ([reply, expected, key]) => {
    let answer;
    let finishWrite;
    const p = {
      writes: [], closes: 0,
      readable: new ReadableStream({ start(c) { answer = () => c.enqueue(new TextEncoder().encode(reply)); } }),
      writable: new WritableStream({
        write(bytes) {
          if (isFlush(bytes)) return undefined;
          p.writes.push(new TextDecoder().decode(bytes));
          return new Promise((resolve) => { finishWrite = resolve; });
        },
      }),
      async open() {},
      async setSignals() {},
      async close() { this.closes++; },
    };
    const told = [];
    const notices = [];
    const send = sendSdkToken(p, token, {
      timeoutMs: 1250,
      onWriteTimeout: (e) => { told.push(e.i18n.key); notices.push(e); },
      onAnswered: (e) => told.push(e === null ? "stored" : e.i18n.key),
    });
    send.catch(() => {});
    await sleep(1450);   // past the deadline, the write still out
    assert.deepEqual(told, ["token.writeTimeout"], reply);
    answer();
    await sleep(50);
    assert.deepEqual(told, expected, `${reply}: the answer, then that the port is still stuck`);
    if (key) {
      const refused = notices.at(-1);
      assert.equal(refused.message, "The gadget says that isn't an SDK token. The serial port is stuck too: unplug the gadget to release it, then plug it back in and try again.");
      ja(() => assert.equal(refused.message, "実機により、有効なSDKトークンではないと判定されました。シリアルポートも止まっています。実機のUSBを抜いてポートを解放し、挿し直してからもう一度お試しください。"));
    }
    finishWrite();
    if (key === null) await send;
    else await assert.rejects(send, (e) => e.i18n.key === key);
    assert.equal(p.closes, 1, reply);
  }));
});

test("a read that fails while a write is stuck is told at once, not as a write timeout, and the send keeps the port until the write settles", async () => {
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
  let heard = null;
  let timedOut = false;
  let settled = false;
  const send = sendSdkToken(p, token, { timeoutMs: 1300, onReadError: (e) => { heard = e; }, onWriteTimeout: () => { timedOut = true; } });
  send.catch(() => {}).finally(() => { settled = true; });
  await writing;   // after the first second's boot wait
  failRead();
  await sleep(600);   // past the deadline, with the write still out
  assert.equal(heard?.message, "Couldn't read the port (The device has been lost). Unplug the gadget, plug it back in and try again.");
  assert.equal(timedOut, false, "no write timeout");
  assert.equal(settled, false, "the send waits for the write");
  assert.equal(p.closes, 0, "and keeps the port");
  finishWrite();
  await assert.rejects(send, (error) => {
    assert.equal(error, heard);
    return true;
  });
  assert.equal(p.closes, 1);
});

test("does not wait for an already open port owned by another send", async () => {
  const p = port();
  await p.open();
  p.open = async () => {
    p.calls++;
    throw new DOMException("The port is already open.", "InvalidStateError");
  };
  await assert.rejects(sendSdkToken(p, token), (error) => error.i18n?.key === "token.openFailed");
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
  await assert.rejects(sendSdkToken(p, token, { openTimeoutMs: 30, openRetryMs: 5 }), (error) => error.i18n?.key === "token.openFailed");
  assert.ok(p.calls > 1);
  assert.ok(Date.now() - started >= 30);
  assert.ok(Date.now() - started < 1000);
  assert.equal(p.closes, 0);
  assert.equal(p.writes.length, 0);
});

test("rejects an invalid token before opening the port", async () => {
  const p = port();
  await assert.rejects(sendSdkToken(p, "invalid"), (error) => error.i18n?.key === "token.invalid");
  assert.equal(p.calls, 0);
});
