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

// Sends the maker's SDK token to a flashed gadget over Web Serial. The web
// flasher's builds have no token of their own, and a gadget needs one to pair.
// The gadget stores it in NVS and restarts with it (esp32/main/sdk_token_console.h).

import { LocalizedError } from "./i18n.js";

// The same check as esp32/cmake/validate_config.cmake: "mgst_", then base64url
// of 32 bytes, whose last character carries only four bits.
export const isSdkToken = (token) => /^mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]$/.test(token);

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// Resolves when the gadget has stored the token; rejects with the reason
// otherwise. Opening the port can restart the gadget, so the command is sent
// again until it answers, for up to `timeoutMs`.
export async function sendSdkToken(port, token, { timeoutMs = 25000, retryMs = 3000, openTimeoutMs = 3000, openRetryMs = 100, onWriteTimeout = () => {} } = {}) {
  if (!isSdkToken(token)) throw new LocalizedError("token.invalid");
  // ESP Web Tools starts an asynchronous close when its dialog closes. Web
  // Serial can clear both streams before that close finishes, so open may
  // still report InvalidStateError. Never close a port owned by another send.
  const openingDeadline = Date.now() + openTimeoutMs;
  for (;;) {
    try {
      await port.open({ baudRate: 115200 });
      break;
    } catch (e) {
      const remaining = openingDeadline - Date.now();
      if (e.name === "InvalidStateError" && !port.readable && !port.writable && remaining > 0) {
        await sleep(Math.min(openRetryMs, remaining));
        continue;
      }
      throw new LocalizedError("token.openFailed", { error: e.message });
    }
  }
  // Leave EN and BOOT alone on boards whose bridge drives them.
  await port.setSignals({ dataTerminalReady: false, requestToSend: false }).catch(() => {});

  const reader = port.readable.getReader();
  let answer = null;
  const reading = (async () => {
    const decoder = new TextDecoder();
    let text = "";
    for (;;) {
      const { value, done } = await reader.read();
      if (done) return;
      text += decoder.decode(value, { stream: true });
      let nl;
      while ((nl = text.indexOf("\n")) >= 0) {
        const line = text.slice(0, nl).replace(/\r$/, "");
        text = text.slice(nl + 1);
        const m = line.match(/@sdk_token (ok|error \S+)/);
        if (m) answer = m[1];
      }
    }
  })().catch(() => {});

  try {
    const deadline = Date.now() + timeoutMs;
    await sleep(1000);   // a gadget restarted by the port opening boots first
    while (!answer && Date.now() < deadline) {
      const writer = port.writable.getWriter();
      let timer;
      let write;
      try {
        write = writer.write(new TextEncoder().encode(`\n>sdk_token=${token}\n`));
        const finished = await Promise.race([
          write.then(() => true),
          new Promise((resolve) => {
            timer = setTimeout(() => resolve(false), Math.max(0, deadline - Date.now()));
          }),
        ]);
        if (!finished) {
          const error = new LocalizedError("token.writeTimeout");
          onWriteTimeout(error);
          throw error;
        }
      } finally {
        clearTimeout(timer);
        // A paced write can still hold the underlying serial writer. Keep
        // the send pending until it settles so the page keeps the port reserved.
        await write?.catch(() => {});
        writer.releaseLock();
      }
      const wait = Math.min(deadline, Date.now() + retryMs);
      while (!answer && Date.now() < wait) await sleep(Math.min(100, wait - Date.now()));
    }
  } finally {
    await reader.cancel().catch(() => {});
    await reading;
    reader.releaseLock();
    await port.close().catch(() => {});
  }

  if (answer === "ok") return;
  if (answer === "error invalid") throw new LocalizedError("token.rejected");
  if (answer) throw new LocalizedError("token.storeFailed", { answer });
  throw new LocalizedError("token.noAnswer");
}

// Sends the token over `port`, then over each of `alternates` while the
// gadget stays silent: a multi-channel USB bridge (the SenseCAP Watcher's
// CH342) shows ports with the same VID:PID, and only one is the console.
export async function sendSdkTokenAcrossPorts(port, alternates, token, { onSilent = () => {}, ...options } = {}) {
  const candidates = [port, ...(alternates ?? [])];
  let lastError;
  for (let i = 0; i < candidates.length; i++) {
    const candidate = candidates[i];
    try {
      await sendSdkToken(candidate, token, options);
      return candidate;
    } catch (e) {
      if (e?.i18n?.key !== "token.noAnswer") throw e;
      lastError = e;
      if (i + 1 < candidates.length) onSilent(candidate);
    }
  }
  throw lastError;
}
