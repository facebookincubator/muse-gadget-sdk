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

// Reads a Muse board's settings over its USB console and changes the ones
// below, for the "Device settings" card. It speaks the console's existing
// commands (esp32/components/muse/muse_input.c, muse_ble.c): ">status"
// answers "@status {json}", ">key=value" logs "cmd key=value -> ok", and
// ">wake.on" / ">wake.off" answer "@wake {json}". Boards with the full Muse
// UI have that console; the screenless voice boards with a wake word answer
// ">status" and the wake words only (esp32/main/wake_word.c).
//
// It sends nothing but ">status" and the settings below, each checked here
// first: never Wi-Fi, pairing or token commands (the SDK token goes through
// sdk-token.js).

import { SECRET_KEY_PATTERN } from "./flasher-core.js";
import { LocalizedError, hasString, t } from "./i18n.js";

// `code` says what went wrong; the message is "error.<code>" in i18n.js.
export class DeviceSettingsError extends LocalizedError {
  constructor(code, params = {}) {
    super(`error.${code}`, params);
    this.code = code;
  }
}

// The firmware's own ranges (muse_ble.c run_command(); MUSE_MIC_GAIN_MAX).
// A board shows the settings its status reports: the full UI's five in
// "device", and "wake_word" beside it where the board has a wake word
// (changed with its own console words, not "key=value").
export const SETTINGS = Object.freeze({
  brightness: Object.freeze({ min: 10, max: 100 }),
  sleep: Object.freeze({ min: 0, max: 3600 }),
  volume: Object.freeze({ min: 0, max: 100 }),
  speaker: Object.freeze({ boolean: true }),
  mic_gain: Object.freeze({ min: 0, max: 36 }),
  wake_word: Object.freeze({ boolean: true, top: true, on: "wake.on", off: "wake.off" }),
});

// The setting's value in a status, or undefined when the board doesn't have it.
export function settingValue(status, key) {
  if (!Object.hasOwn(SETTINGS, key)) return undefined;
  const from = SETTINGS[key].top ? status : status?.device;
  return from && Object.hasOwn(from, key) ? from[key] : undefined;
}

// The lowest brightness the gadget takes: its own floor when its status
// reports one (brightness_min, 1-100: CONFIG_MUSE_BRIGHTNESS_FLOOR), else 10.
export function brightnessMin(status) {
  const min = status?.device?.brightness_min;
  return Number.isInteger(min) && min >= 1 && min <= SETTINGS.brightness.max ? min : SETTINGS.brightness.min;
}

// Returns the value as the console takes it, or throws. `status`: the
// gadget's, for its own brightness floor.
export function validateSetting(key, value, status = null) {
  const rule = Object.hasOwn(SETTINGS, key) ? SETTINGS[key] : null;
  if (!rule) throw new DeviceSettingsError("KEY");
  const min = key === "brightness" ? brightnessMin(status) : rule.min;
  const ok = rule.boolean
    ? typeof value === "boolean"
    : Number.isInteger(value) && value >= min && value <= rule.max;
  if (!ok) throw new DeviceSettingsError("VALUE");
  return rule.boolean ? Number(value) : value;
}

// One console line -> the status object, or null for any other line.
export function parseStatus(line) {
  const at = line.indexOf("@status ");
  if (at < 0) return null;
  let status;
  try {
    status = JSON.parse(line.slice(at + 8));
  } catch {
    status = null;
  }
  if (typeof status?.board !== "string" || !status.device || typeof status.device !== "object") {
    throw new DeviceSettingsError("STATUS");
  }
  let settings = 0;
  for (const key of Object.keys(SETTINGS)) {
    const value = settingValue(status, key);
    if (value === undefined) continue;
    try {
      validateSetting(key, value, status);
    } catch {
      throw new DeviceSettingsError("STATUS");
    }
    settings++;
  }
  if (!settings) throw new DeviceSettingsError("STATUS");
  return status;
}

// Status JSON -> [{ path, value }] for every leaf, false, 0, null and empty
// containers included, so nothing the gadget reports is hidden. Anything
// nested deeper than the firmware's three levels shows as "…".
const MAX_DEPTH = 6;
export function flattenStatus(value, path = "", depth = 0) {
  if (value !== null && typeof value === "object" && Object.keys(value).length) {
    if (depth >= MAX_DEPTH) return [{ path, value: "…" }];
    return Object.entries(value).flatMap(([key, child]) =>
      flattenStatus(child, Array.isArray(value) ? `${path}[${key}]` : path ? `${path}.${key}` : key, depth + 1),
    );
  }
  return [{ path, value }];
}

const present = (v) => Boolean(v) && (typeof v !== "object" || Object.keys(v).length > 0);

// Labels for the status fields the firmware sends today are
// "status.<path>" in i18n.js. The "hatch" key is the firmware's
// compatibility name for the Muse connection.

// A key named for a secret, at any depth, by the rule the log's masking uses
// (redact.py's SECRET_KEY_PATTERN, the whole key, or any dot-separated part of
// one, as the table's paths read): the Muse token ("hatch.token") and any other
// a gadget reports, such as a device_key. Its value, nested ones included, is
// never shown; token_type and key stay.
const SECRET_KEY = new RegExp(`^(?:${SECRET_KEY_PATTERN})$`, "i");
const isSecretKey = (key) => key.split(".").some((part) => SECRET_KEY.test(part));
const SECRET = Symbol("secret");   // a masked value: no keys of its own, so one row

function maskSecrets(value, depth = 0) {
  if (value === null || typeof value !== "object" || depth >= MAX_DEPTH) return value;
  if (Array.isArray(value)) return value.map((child) => maskSecrets(child, depth + 1));
  // fromEntries keeps a "__proto__" key as a key of its own.
  return Object.fromEntries(Object.entries(value).map(([key, child]) =>
    [key, isSecretKey(key) ? { [SECRET]: present(child) } : maskSecrets(child, depth + 1)]));
}

// Rows for the status table, as plain strings (the page sets them as text).
// A secret shows only whether there is one.
export function statusRows(status) {
  return flattenStatus(maskSecrets(status)).map(({ path, value }) => [
    hasString(`status.${path}`) ? t(`status.${path}`) : path,
    value !== null && typeof value === "object" && SECRET in value
      ? t(value[SECRET] ? "settings.credentialSet" : "settings.credentialNotSet")
      : typeof value === "string" ? value : JSON.stringify(value),
  ]);
}

const ESCAPES = /\x1b\[[0-?]*[ -/]*[@-~]/g;   // the log's colors
const MAX_LINE = 65536;

// One open console. Requests run one at a time; every write waits for its
// answer, or fails after `timeout` ms.
export class DeviceSettingsSession {
  constructor(port, { timeout = 4000, onDisconnect = () => {}, onCloseStuck = () => {} } = {}) {
    this.port = port;
    this.timeout = timeout;
    this.onDisconnect = onDisconnect;
    this.onCloseStuck = onCloseStuck;
    this.online = false;
    this.waiters = new Set();
    this.queue = Promise.resolve();
    this.buffer = "";
    this.decoder = new TextDecoder();
    this.closing = false;
    this.opening = null;   // port.open() while it runs
    this.writing = Promise.resolve();   // the last write
    this.status = null;   // the gadget's last status: its brightness floor
  }

  // Opens the port and reads the status. Opening can restart the gadget, so
  // ">status" goes again until it answers, for up to `readyTimeout` ms: once
  // for each 2.5 s of it, the last taking what's left. How many is fixed up
  // front, not by what the clock reads when a timer fires (one can fire a
  // little early, which would send another query in the last millisecond).
  async connect({ readyTimeout = 18000 } = {}) {
    try {
      this.opening = this.port.open({ baudRate: 115200 });
      try {
        await this.opening;
      } catch (e) {
        this.opening = null;
        throw new DeviceSettingsError("OPEN", { error: e.message });
      }
      // Closed while opening (the board changed, an install started): give
      // the port back rather than keep a session nobody holds.
      if (this.closing) throw new DeviceSettingsError("CLOSED");
      // Leave EN and BOOT alone on boards whose bridge drives them, as sdk-token.js does.
      await this.port.setSignals?.({ dataTerminalReady: false, requestToSend: false }).catch(() => {});
      // Closed meanwhile: close() has gone past the streams, so don't take
      // them. From here to readLoop() nothing waits, so close() sees them.
      if (this.closing) throw new DeviceSettingsError("CLOSED");
      this.reader = this.port.readable.getReader();
      this.writer = this.port.writable.getWriter();
      this.online = true;
      this.reading = this.readLoop();
      const deadline = Date.now() + readyTimeout;
      // (one query for a wait that isn't a positive number)
      const queries = readyTimeout > 0 && Number.isFinite(readyTimeout) ? Math.ceil(readyTimeout / 2500) : 1;
      for (let n = 1; n <= queries; n++) {
        try {
          return await this.query(Math.min(2500, Math.max(1, deadline - Date.now() || 1)));
        } catch (error) {
          if (error.code !== "TIMEOUT" || !this.online) throw error;
        }
        if (Date.now() >= deadline) break;   // (a late clock ends the wait sooner; nothing makes it send more)
      }
      throw new DeviceSettingsError("CONNECT_TIMEOUT");
    } catch (error) {
      await this.close().catch(() => {});
      throw error;
    }
  }

  async readLoop() {
    try {
      while (this.online) {
        const { value, done } = await this.reader.read();
        if (done) break;
        this.feed(value);
      }
      if (this.online) this.fail(new DeviceSettingsError("DISCONNECTED"));
    } catch (error) {
      if (this.online) this.fail(error);
    } finally {
      this.reader.releaseLock();
    }
  }

  feed(bytes) {
    this.buffer += this.decoder.decode(bytes, { stream: true });
    let nl;
    while ((nl = this.buffer.indexOf("\n")) >= 0) {
      const line = this.buffer.slice(0, nl).replace(ESCAPES, "").replace(/\r$/, "");
      this.buffer = this.buffer.slice(nl + 1);
      for (const waiter of [...this.waiters]) {
        try {
          const answer = waiter.match(line);
          if (answer !== null) waiter.resolve(answer);
        } catch (error) {
          waiter.reject(error);
        }
      }
    }
    // Keep only a bounded partial line of boot or log output.
    if (this.buffer.length > MAX_LINE) this.buffer = "";
  }

  fail(error) {
    this.online = false;
    for (const waiter of [...this.waiters]) waiter.reject(error);
    this.onDisconnect(error);
  }

  enqueue(action) {
    const task = this.queue.then(() => {
      if (!this.online) throw new DeviceSettingsError("NOT_CONNECTED");
      return action();
    });
    this.queue = task.catch(() => {});
    return task;
  }

  // Writes ">command" and resolves with the first line `match` accepts. The
  // timeout covers the write too: a stalled port mustn't leave the page busy.
  request(command, match, timeout = this.timeout) {
    let waiter;
    const response = new Promise((resolve, reject) => {
      const finish = (fn, result) => {
        clearTimeout(waiter.timer);
        this.waiters.delete(waiter);
        fn(result);
      };
      waiter = { match, resolve: (v) => finish(resolve, v), reject: (e) => finish(reject, e) };
      waiter.timer = setTimeout(
        () => waiter.reject(new DeviceSettingsError("TIMEOUT")),
        timeout,
      );
      this.waiters.add(waiter);
    });
    // Listen before writing, so an immediate answer isn't missed.
    const write = this.writer.write(new TextEncoder().encode(`\n>${command}\n`));
    write.catch((e) => waiter.reject(e));
    this.writing = write.catch(() => {});
    return response;
  }

  query(timeout) {
    return this.enqueue(async () => (this.status = await this.request("status", parseStatus, timeout)));
  }

  // Changes one setting, then reads the status back to check it took.
  set(key, value) {
    const wire = validateSetting(key, value, this.status);
    const rule = SETTINGS[key];
    return this.enqueue(async () => {
      if (rule.on) {
        // The wake word's own words, answered with its state.
        await this.request(value ? rule.on : rule.off, (line) => {
          const at = line.indexOf("@wake ");
          if (at < 0) return null;
          let wake;
          try {
            wake = JSON.parse(line.slice(at + 6));
          } catch {
            wake = null;
          }
          if (wake?.enabled !== value) throw new DeviceSettingsError("REJECTED");
          return true;
        });
      } else {
        const command = `${key}=${wire}`;
        const prefix = `cmd ${command} -> `;
        // The console answers a setting only in its INFO log line; a quieter log
        // level times out here, never reports a false success.
        await this.request(command, (line) => {
          const at = line.indexOf(prefix);
          if (at < 0) return null;
          if (line.slice(at + prefix.length).trim() !== "ok") {
            throw new DeviceSettingsError("REJECTED");
          }
          return true;
        });
      }
      const status = (this.status = await this.request("status", parseStatus));
      if (settingValue(status, key) !== value) {
        throw new DeviceSettingsError("READBACK");
      }
      return status;
    });
  }

  // Gives the port back. A write still under way can keep it open: then
  // onCloseStuck(error) says so and the port closes once that write ends
  // (unplugging ends it). Throws if it stays open, so the page can say so.
  async close() {
    if (this.closed) return this.closed;
    this.closing = true;
    this.online = false;
    for (const waiter of [...this.waiters]) {
      waiter.reject(new DeviceSettingsError("CLOSED"));
    }
    this.closed = (async () => {
      // A port still opening is closed once it has opened.
      const opened = await this.opening?.then(() => true, () => false);
      if (!opened) return;
      await this.reader?.cancel().catch(() => {});
      if (this.reading) {
        await this.reading;
      } else {
        // Writer acquisition can fail before readLoop() takes over cleanup.
        this.reader?.releaseLock();
      }
      // Let the last write finish: paced-serial.js holds the port's own
      // writer through each write, and the port can't close while it's held.
      let timer;
      await Promise.race([this.writing, new Promise((resolve) => { timer = setTimeout(resolve, this.timeout); })]);
      clearTimeout(timer);
      this.writer?.releaseLock();
      try {
        await this.port.close();
        return;
      } catch (e) {
        this.onCloseStuck(new DeviceSettingsError("CLOSE", { error: e.message }));
      }
      // paced-serial.js still holds the port's own writer: try again once
      // the write has ended, rather than leave the port open.
      await this.writing;
      try {
        await this.port.close();
      } catch (e) {
        throw new DeviceSettingsError("CLOSE", { error: e.message });
      }
    })();
    return this.closed;
  }
}
