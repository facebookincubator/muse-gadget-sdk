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

// The browser modules, as they are (Node 22 loads them as ES modules).
const load = (name) => import(new URL(`../${name}`, import.meta.url));
const { DeviceSettingsSession, SETTINGS, brightnessMin, flattenStatus, parseStatus, settingValue, statusRows, validateSetting } =
  await load("device-settings.js");
const { installPacedSerial } = await load("paced-serial.js");
const html = await readFile(new URL("../index.html", import.meta.url), "utf8");
const page = await readFile(new URL("../page.js", import.meta.url), "utf8");

const initial = () => ({
  board: "M5Stack StickS3",
  chat: true,
  device: { name: "MuseGadget-test", fw: "test", sleep: 0, brightness: 80, volume: 70, mic_gain: 30, speaker: true },
});

// A gadget's console: answers ">status" and ">key=value" the way the firmware does.
class Port {
  constructor() {
    this.state = initial();
    this.commands = [];
    this.chunks = [];
    this.pending = "";
    this._readable = new ReadableStream({ start: (c) => { this.controller = c; } });
    this._writable = new WritableStream({
      write: (bytes) => {
        this.chunks.push(bytes.length);
        this.pending += new TextDecoder().decode(bytes);
        let nl;
        let result;
        while ((nl = this.pending.indexOf("\n")) >= 0) {
          const command = this.pending.slice(0, nl).trim();
          this.pending = this.pending.slice(nl + 1);
          if (command) result = this.command(command);
        }
        return result;
      },
    });
  }
  get readable() { return this._readable; }
  get writable() { return this._writable; }
  command(command) {
    this.commands.push(command);
    if (this.onWrite) return this.onWrite(command);
    if (command === ">status") return this.status();
    if ((command === ">wake.on" || command === ">wake.off") && "wake_word" in this.state) {
      // The wake word's words (esp32/main/wake_word.c, muse_input.c): its state, as JSON.
      this.state.wake_word = command === ">wake.on" && !this.wakeBroken;
      return this.emit(`@wake {"enabled":${this.state.wake_word},"listening":false,"runner":"executorch","wakes":0,"cancels":0,"submits":0,"drops":0}\r\n`);
    }
    const [key, raw] = command.slice(1).split("=");
    this.state.device[key] = key === "speaker" ? raw === "1" : Number(raw);
    this.emit(`\x1b[0;32mI (12) muse_ble: cmd ${key}=${raw} -> ok\x1b[0m\r\n`);
  }
  async open(options) { this.options = options; }
  async setSignals(signals) { this.signals = signals; }
  async close() {
    // Web Serial refuses to close a port whose streams are locked.
    if (this._readable.locked || this._writable.locked) throw new TypeError("locked stream");
    this.closed = true;
  }
  emit(text) {
    // One byte at a time, splitting UTF-8 and the "@status" prefix.
    for (const byte of new TextEncoder().encode(text)) this.controller.enqueue(Uint8Array.of(byte));
  }
  status() { this.emit(`I (5) other: log line\n@status ${JSON.stringify(this.state)}\r\n`); }
}

async function connect(port = new Port(), options = {}) {
  const session = new DeviceSettingsSession(port, { timeout: 50, ...options });
  await session.connect({ readyTimeout: 100 });
  return { port, session };
}

test("connecting reads the status and changes nothing", async (t) => {
  const port = new Port();
  port.state.board = "日本語のMuse";
  const { session } = await connect(port);
  t.after(() => session.close());
  assert.equal((await session.query()).board, "日本語のMuse");
  assert.deepEqual(port.commands, [">status", ">status"]);
  assert.equal(port.options.baudRate, 115200);
  assert.deepEqual(port.signals, { dataTerminalReady: false, requestToSend: false });
});

test("a change waits for the gadget's ok, then reads it back, zero and false included", async (t) => {
  const { port, session } = await connect();
  t.after(() => session.close());
  assert.equal((await session.set("sleep", 0)).device.sleep, 0);
  assert.equal((await session.set("speaker", false)).device.speaker, false);
  assert.deepEqual(port.commands, [">status", ">sleep=0", ">status", ">speaker=0", ">status"]);
});

test("changes made together go one at a time", async (t) => {
  const { port, session } = await connect();
  t.after(() => session.close());
  await Promise.all([session.set("brightness", 55), session.set("volume", 42)]);
  assert.deepEqual(port.commands.slice(1), [">brightness=55", ">status", ">volume=42", ">status"]);
});

test("only the five settings, in range, ever reach the gadget", async (t) => {
  const { port, session } = await connect();
  t.after(() => session.close());
  const bad = [
    ["sleep", -1], ["sleep", 3601], ["sleep", NaN], ["sleep", 1.5], ["sleep", "10"], ["brightness", 9],
    ["volume", 101], ["mic_gain", 37], ["speaker", 1], ["wifi.forget", 1], ["wifi.pass", "x"],
    ["hatch.token", "x"], ["sdk_token", "x"], ["__proto__", 0], ["constructor", 0], ["toString", 0],
  ];
  for (const [key, value] of bad) assert.throws(() => session.set(key, value), `${key}=${value}`);
  assert.deepEqual(port.commands, [">status"]);
  assert.equal(validateSetting("speaker", true), 1);
});

test("a gadget with its own brightness floor is read and set down to it; others keep 10", async (t) => {
  const port = new Port();
  port.state.device.brightness = 3;
  port.state.device.brightness_min = 1;
  const { session } = await connect(port);
  t.after(() => session.close());
  assert.equal((await session.set("brightness", 2)).device.brightness, 2);
  assert.throws(() => session.set("brightness", 0), { code: "VALUE" });
  assert.deepEqual(port.commands, [">status", ">brightness=2", ">status"]);
  const status = (extra) =>
    `@status {"board":"x","device":{"sleep":0,"brightness":3${extra},"volume":0,"mic_gain":0,"speaker":true}}`;
  assert.equal(parseStatus(status(',"brightness_min":1')).device.brightness, 3);
  for (const extra of ["", ',"brightness_min":0', ',"brightness_min":"1"', ',"brightness_min":5']) {
    assert.throws(() => parseStatus(status(extra)), { code: "STATUS" }, extra);
  }
  assert.equal(brightnessMin(null), 10);
  assert.match(page, /field\("brightness"\)\.min = brightnessMin\(status\)/);
});

test("a refused value isn't reported as saved", async (t) => {
  const { port, session } = await connect();
  t.after(() => session.close());
  port.onWrite = () => port.emit("I (9) muse_ble: cmd volume=20 -> error: unknown command or bad value\n");
  await assert.rejects(session.set("volume", 20), { code: "REJECTED" });
});

test("an ok whose readback differs is an error", async (t) => {
  const { port, session } = await connect();
  t.after(() => session.close());
  port.onWrite = (c) => (c === ">status" ? port.status() : port.emit("muse_ble: cmd volume=20 -> ok\n"));
  await assert.rejects(session.set("volume", 20), { code: "READBACK" });
});

test("another setting's ok doesn't count, and a timeout leaves no listener", async (t) => {
  const { port, session } = await connect();
  t.after(() => session.close());
  port.onWrite = () => port.emit("muse_ble: cmd sleep=0 -> ok\n");
  await assert.rejects(session.set("volume", 20), { code: "TIMEOUT" });
  assert.equal(session.waiters.size, 0);
});

test("a stalled write times out, and the port closes while it's still stalled", async () => {
  const { port, session } = await connect();
  let finish;
  port.onWrite = () => new Promise((resolve) => { finish = resolve; });
  await assert.rejects(session.query(15), { code: "TIMEOUT" });
  await session.close();   // Port.close() refuses locked streams
  assert.ok(port.closed);
  finish();
});

test("closing while the port is still opening gives it back and writes nothing", async () => {
  const port = new Port();
  let opened;
  port.open = () => new Promise((resolve) => { opened = resolve; });
  const session = new DeviceSettingsSession(port, { timeout: 50 });
  const connecting = session.connect({ readyTimeout: 100 });
  const closing = session.close();
  opened();
  await assert.rejects(connecting, { code: "CLOSED" });
  await closing;
  assert.ok(port.closed);
  assert.deepEqual(port.commands, []);
  assert.equal(session.online, false);
});

test("closing while the port's signals are being set takes no streams and writes nothing", async () => {
  const port = new Port();
  let signalled;
  port.setSignals = () => new Promise((resolve) => { signalled = resolve; });
  const session = new DeviceSettingsSession(port, { timeout: 50 });
  const connecting = session.connect({ readyTimeout: 100 });
  await new Promise((resolve) => setTimeout(resolve, 5));
  assert.ok(signalled, "connect() is waiting on setSignals()");
  const closing = session.close();
  await new Promise((resolve) => setTimeout(resolve, 5));
  signalled();
  await assert.rejects(connecting, { code: "CLOSED" });
  await closing;
  assert.ok(port.closed);
  assert.ok(!port.readable.locked && !port.writable.locked);
  assert.deepEqual(port.commands, []);
  assert.equal(session.online, false);
});

test("a port that won't close is reported, not hidden", async () => {
  const { port, session } = await connect();
  port.close = async () => { throw new Error("busy"); };
  await assert.rejects(session.close(), { code: "CLOSE" });
});

test("unplugging fails the request in flight and releases the port", async () => {
  let disconnected = false;
  const { port, session } = await connect(new Port(), { onDisconnect: () => { disconnected = true; } });
  port.onWrite = () => port.controller.close();
  await assert.rejects(session.query(), { code: "DISCONNECTED" });
  await session.close();
  assert.ok(disconnected);
  assert.ok(port.closed);
});

// A screenless voice board with the wake word (esp32/main/wake_word.c): its
// status has only that setting.
const voiceBoard = () => {
  const port = new Port();
  port.state = { board: "Seeed reSpeaker XVF3800 with XIAO ESP32-S3", device: { fw: "test" }, wake_word: false };
  return port;
};

test("the wake word is turned on and off with its own words, then read back", async (t) => {
  const { port, session } = await connect(voiceBoard());
  t.after(() => session.close());
  assert.equal(settingValue(await session.query(), "wake_word"), false);
  assert.equal((await session.set("wake_word", true)).wake_word, true);
  assert.equal((await session.set("wake_word", false)).wake_word, false);
  assert.deepEqual(port.commands, [">status", ">status", ">wake.on", ">status", ">wake.off", ">status"]);
});

test("a wake word that didn't turn on isn't reported as saved", async (t) => {
  const port = voiceBoard();
  port.wakeBroken = true;   // no working detector: the board keeps it off
  const { session } = await connect(port);
  t.after(() => session.close());
  await assert.rejects(session.set("wake_word", true), { code: "REJECTED" });
});

test("a wake word change the board couldn't save isn't reported as saved", async (t) => {
  const port = voiceBoard();
  port.state.wake_word = true;
  const { session } = await connect(port);
  t.after(() => session.close());
  port.onWrite = (c) => (c === ">status" ? port.status() : port.emit("@wake error: the setting couldn't be saved\r\n"));
  await assert.rejects(session.set("wake_word", false), { code: "REJECTED" });
});

test("a board shows only the settings its status reports", () => {
  const voice = parseStatus(`@status ${JSON.stringify(voiceBoard().state)}`);
  assert.deepEqual(Object.keys(SETTINGS).filter((key) => settingValue(voice, key) !== undefined), ["wake_word"]);
  const ui = parseStatus(`@status ${JSON.stringify(initial())}`);
  assert.deepEqual(Object.keys(SETTINGS).filter((key) => settingValue(ui, key) !== undefined),
    ["brightness", "sleep", "volume", "speaker", "mic_gain"]);
  // A full-UI board with the wake word compiled in has both.
  const both = parseStatus(`@status ${JSON.stringify({ ...initial(), wake_word: true })}`);
  assert.equal(settingValue(both, "wake_word"), true);
  // A status that isn't a boolean for it, or one with no setting at all, is refused.
  assert.throws(() => parseStatus('@status {"board":"x","device":{},"wake_word":1}'), { code: "STATUS" });
  assert.throws(() => parseStatus('@status {"board":"x","device":{"fw":"t"}}'), { code: "STATUS" });
  // Only its own key counts: a "wake_word" inside "device" isn't the setting.
  assert.equal(settingValue({ device: { wake_word: true } }, "wake_word"), undefined);
});

test("a board without the console times out, closes the port and changes nothing", async () => {
  const port = new Port();
  port.onWrite = () => {};
  const session = new DeviceSettingsSession(port);
  await assert.rejects(session.connect({ readyTimeout: 20 }), { code: "CONNECT_TIMEOUT" });
  assert.ok(port.closed);
  assert.deepEqual(port.commands, [">status"]);
});

// A clock whose timers fire a millisecond before the time they were set for, as a busy runner's can: each timer
// longer than 1 ms moves Date.now() on by its delay less 1 ms (a 1 ms one by 1 ms), then fires on the next turn of
// the event loop.
async function withEarlyTimers(fn) {
  const realNow = Date.now;
  const realSetTimeout = globalThis.setTimeout;
  let now = realNow();
  Date.now = () => now;
  globalThis.setTimeout = (callback, ms = 0, ...args) =>
    realSetTimeout(() => { now += ms > 1 ? ms - 1 : 1; callback(...args); }, 0);
  try {
    return await fn();
  } finally {
    Date.now = realNow;
    globalThis.setTimeout = realSetTimeout;
  }
}

test("a timer that fires early never sends another status query", async () => {
  await withEarlyTimers(async () => {
    const port = new Port();
    port.onWrite = () => {};
    const session = new DeviceSettingsSession(port);
    await assert.rejects(session.connect({ readyTimeout: 20 }), { code: "CONNECT_TIMEOUT" });
    assert.deepEqual(port.commands, [">status"]);
  });
});

test("status goes once per 2.5 s of the wait, and a board that answers a later one connects", async () => {
  await withEarlyTimers(async () => {
    const silent = new Port();
    silent.onWrite = () => {};
    await assert.rejects(new DeviceSettingsSession(silent).connect({ readyTimeout: 6000 }), { code: "CONNECT_TIMEOUT" });
    assert.deepEqual(silent.commands, [">status", ">status", ">status"]);
    // Opening restarted this one: it answers only the second query.
    const restarted = new Port();
    restarted.onWrite = (command) => (restarted.commands.length >= 2 ? restarted.status() : undefined);
    const session = new DeviceSettingsSession(restarted);
    const status = await session.connect({ readyTimeout: 6000 });
    assert.equal(status.board, restarted.state.board);
    assert.deepEqual(restarted.commands, [">status", ">status"]);
    await session.close();
  });
});

test("a wait that isn't a positive number sends one query and gives up", { timeout: 5000 }, async () => {
  for (const readyTimeout of [NaN, 0, -1]) {
    const port = new Port();
    port.onWrite = () => {};
    const session = new DeviceSettingsSession(port);
    await assert.rejects(session.connect({ readyTimeout }), { code: "CONNECT_TIMEOUT" });
    assert.deepEqual(port.commands, [">status"], String(readyTimeout));
  }
});

test("bad status lines are rejected", () => {
  assert.equal(parseStatus("some log"), null);
  assert.throws(() => parseStatus("@status {bad}"), { code: "STATUS" });
  assert.throws(() => parseStatus('@status {"board":"x","device":{}}'), { code: "STATUS" });
  assert.throws(() => parseStatus('@status {"board":"x","device":{"sleep":0,"brightness":5,"volume":0,"mic_gain":0,"speaker":true}}'), { code: "STATUS" });
});

test("writes go through the page's paced serial for bridges like the Watcher's", async (t) => {
  // paced-serial.js wraps the class's own writable getter and open(), as on
  // the browser's SerialPort.
  class PacedPort extends Port {
    get writable() { return this._writable; }
    async open(options) { return super.open(options); }
  }
  const pacing = installPacedSerial(PacedPort);
  pacing.set({ chunk: 4, factor: 0 });
  const port = new PacedPort();
  const { session } = await connect(port);
  t.after(() => session.close());
  await session.set("volume", 42);
  assert.deepEqual(port.commands, [">status", ">volume=42", ">status"]);
  assert.ok(port.chunks.length > 3 && port.chunks.every((n) => n <= 4), String(port.chunks));
});

test("closing mid-way through a paced write waits for it, then closes the port", async () => {
  class PacedPort extends Port {
    get writable() { return this._writable; }
    async open(options) { return super.open(options); }
  }
  // One byte at a time, about 2 ms each: a command takes ~25 ms on the wire,
  // during which paced-serial.js holds the port's own writer.
  installPacedSerial(PacedPort).set({ chunk: 1, factor: 20 });
  const port = new PacedPort();
  const { session } = await connect(port);
  const before = port.chunks.length;
  const saving = session.set("volume", 42).catch((e) => e);
  await new Promise((resolve) => setTimeout(resolve, 8));
  const sent = port.chunks.length - before;
  assert.ok(sent > 0 && sent < "\n>volume=42\n".length, `the write is under way (${sent} bytes sent)`);
  await session.close();   // Port.close() refuses locked streams
  assert.ok(port.closed);
  assert.equal((await saving).code, "CLOSED");
});

test("a paced write stalled past the close deadline keeps the port until it ends, then closes it", async () => {
  class PacedPort extends Port {
    get writable() { return this._writable; }
    async open(options) { return super.open(options); }
  }
  installPacedSerial(PacedPort).set({ chunk: 64, factor: 0 });
  const port = new PacedPort();
  let stuck = null;
  const { session } = await connect(port, { onCloseStuck: (e) => { stuck = e; } });
  // The bridge stops taking bytes: paced-serial.js holds the port's own
  // writer for longer than close() waits (50 ms here).
  let finish;
  port.onWrite = () => new Promise((resolve) => { finish = resolve; });
  const querying = session.query(1000).catch((e) => e);
  await new Promise((resolve) => setTimeout(resolve, 10));
  assert.ok(finish, "the write is under way");
  let closed = false;
  const closing = session.close().then(() => { closed = true; });
  await new Promise((resolve) => setTimeout(resolve, 120));
  assert.equal(stuck?.code, "CLOSE", "the page is told why the port is still open");
  assert.ok(!port.closed && !closed, "the session still owns the open port");
  finish();   // the write ends (or the gadget is unplugged)
  await closing;
  assert.ok(port.closed);
  assert.equal((await querying).code, "CLOSED");
});

test("every status field is shown, with Muse names for the firmware's keys", () => {
  const status = {
    board: "StickS3", chat: false,
    device: {
      name: "Muse", fw: "test", battery: -1,
      wifi: { on: true, state: "connected", ssid: "日本語SSID", ip: "192.0.2.1", rssi: -54 },
      hatch: { host: "example.test", vm: "", token: true, state: "Connected" },
      link: { paired: true, state: "ready" },
      volume: 0, speaker: false, mic_gain: 30, brightness: 100, sleep: 0, last: "ready", future: { list: [] },
    },
  };
  const rows = statusRows(status);
  assert.equal(rows.length, flattenStatus(status).length);
  const shown = Object.fromEntries(rows);
  assert.equal(shown["Has a Muse credential"], "Yes");
  assert.equal(shown["Muse VM"], "");
  assert.equal(shown["Speaker on"], "false");
  assert.equal(shown["Wi-Fi network"], "日本語SSID");
  assert.equal(shown["device.future.list"], "[]");
  for (const [label] of rows.slice(0, -1)) assert.doesNotMatch(label, /hatch/i);
  // A gadget's own keys never pick up inherited names, and deep nesting stops.
  assert.deepEqual(statusRows({ constructor: 1, toString: 2 }), [["constructor", "1"], ["toString", "2"]]);
  let deep = {};
  for (let i = 0; i < 5000; i++) deep = { d: deep };
  assert.equal(statusRows(deep).length, 1);
});

test("a hatch token is never shown, only whether one is set", () => {
  const secret = "mgst_" + "x".repeat(42);
  const rows = statusRows({
    board: "StickS3",
    device: {
      name: "Gadget",
      wifi: { ssid: "HomeNet" },
      hatch: { host: "example.test", token: secret },
    },
  });
  assert.ok(!JSON.stringify(rows).includes(secret));
  const shown = Object.fromEntries(rows);
  assert.equal(shown["Has a Muse credential"], "Yes");
  assert.equal(shown["Muse host"], "example.test");
  assert.equal(shown["Wi-Fi network"], "HomeNet");
  assert.equal(shown["Name"], "Gadget");
  // Nested values are masked too, never flattened into rows of their own.
  for (const token of [{ value: secret }, [secret], { a: { b: secret } }]) {
    const nested = statusRows({ device: { hatch: { token } } });
    assert.ok(!JSON.stringify(nested).includes(secret), JSON.stringify(token));
    assert.deepEqual(nested, [["Has a Muse credential", "Yes"]]);
  }
  // A key spelled with the path's dots is that path too.
  for (const status of [{ device: { "hatch.token": secret } }, { "device.hatch.token": secret }]) {
    const dotted = statusRows(status);
    assert.deepEqual(dotted, [["Has a Muse credential", "Yes"]], JSON.stringify(dotted));
  }
  for (const [token, expected] of [[true, "Yes"], [false, "No"], ["", "No"], [null, "No"], [{}, "No"], [[], "No"]]) {
    const loopRows = statusRows({ device: { hatch: { token } } });
    assert.equal(Object.fromEntries(loopRows)["Has a Muse credential"], expected, JSON.stringify(token));
  }
});

test("any key named for a secret, at any depth, shows only whether one is set", () => {
  const secret = "s3cr3t-" + "x".repeat(24);
  const rows = statusRows({
    board: "Gadget",
    sdk_token: secret,
    device: {
      wifi: { ssid: "HomeNet", password: secret },
      extras: [{ name: "a", api_key: secret }, { name: "b", client_secret: { value: secret } }],
      device_key: secret,
      token_type: "device", key: "volume", key_id: "k1",
      access_token: "",
    },
  });
  assert.ok(!JSON.stringify(rows).includes(secret), JSON.stringify(rows));
  const shown = Object.fromEntries(rows);
  for (const path of ["sdk_token", "device.wifi.password", "device.extras[0].api_key",
    "device.extras[1].client_secret", "device.device_key"]) {
    assert.equal(shown[path], "Yes", path);
  }
  assert.equal(shown["device.access_token"], "No");
  // Names that aren't secrets, by the log's rule, stay readable.
  assert.equal(shown["device.token_type"], "device");
  assert.equal(shown["device.key"], "volume");
  assert.equal(shown["device.key_id"], "k1");
  assert.equal(shown["Wi-Fi network"], "HomeNet");
  assert.equal(shown["device.extras[0].name"], "a");
  // A gadget's own "__proto__" key is still a row of its own.
  assert.deepEqual(statusRows(JSON.parse('{"__proto__": {"token": "t"}}')), [["__proto__.token", "Yes"]]);
});

test("the card loads every stored value without rounding, and draws device text as text", () => {
  // A coarser step would snap a stored value (mic_gain 32 on a 3 dB step) into
  // an edit the next save writes back.
  for (const key of Object.keys(SETTINGS).filter((k) => !SETTINGS[k].boolean)) {
    const input = html.match(new RegExp(`<input id="set-${key}"[^>]*>`))?.[0];
    assert.ok(input, key);
    assert.match(input, /\bstep="1"/, key);
    assert.match(input, new RegExp(`\\bmin="${SETTINGS[key].min}"`), key);
    assert.match(input, new RegExp(`\\bmax="${SETTINGS[key].max}"`), key);
  }
  assert.match(html, /<input id="set-speaker" type="checkbox">/);
  assert.match(html, /<input id="set-wake_word" type="checkbox">/);
  const script = page.slice(page.indexOf("// Device settings:"));
  assert.ok(script.length > 1000);
  assert.doesNotMatch(script, /innerHTML|insertAdjacentHTML|outerHTML|eval\(|console\./);
});

test("failed writer acquisition releases the session's reader", async () => {
  const port = new Port();
  const otherWriter = port.writable.getWriter();
  const session = new DeviceSettingsSession(port);
  try {
    await assert.rejects(session.connect(), TypeError);
    assert.equal(port.readable.locked, false, "the session must release its own reader");
    assert.equal(port.writable.locked, true, "the other owner's writer is still held");
  } finally {
    otherWriter.releaseLock();
    // Keep the test fixture tidy even on the unpatched source.
    session.reader?.releaseLock();
  }
  await port.close();
  assert.equal(port.closed, true);
});
