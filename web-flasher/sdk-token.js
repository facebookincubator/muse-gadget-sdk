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

import { LocalizedError, message } from "./i18n.js";

// The same check as esp32/cmake/validate_config.cmake: "mgst_", then base64url
// of 32 bytes, whose last character carries only four bits.
export const isSdkToken = (token) => /^mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]$/.test(token);

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
const tidy = (text) => String(text ?? "").trim().replace(/\.$/, "");
// The browser's reason goes in brackets mid-sentence, so without its own full stop.
const reason = (e) => tidy(e?.message) || tidy(e?.name) || tidy(e) || message("token.unknownError");
// After one of these Web Serial hands out a fresh readable, so the send reads on (onReadRetry hears each);
// the gadget resetting as the port opens can cause them.
const RECOVERABLE = new Set(["FramingError", "ParityError", "BufferOverrunError", "BreakError"]);

// Resolves once the gadget has stored the token, else rejects with why; opening can restart it, so the command repeats
// until it answers or `timeoutMs` passes. onAnswered(null or the error), onReadError(error) and onWriteTimeout(error)
// hear the answer, an unreadable port or a write still out at the deadline at once; the call waits for the port.
export async function sendSdkToken(
  port,
  token,
  {
    timeoutMs = 25000, retryMs = 3000, openTimeoutMs = 3000, openRetryMs = 100,
    onAnswered = () => {}, onWriteTimeout = () => {}, onReadError = () => {}, onReadRetry = () => {},
  } = {},
) {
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
      if (e?.name === "InvalidStateError" && !port.readable && !port.writable && remaining > 0) {
        await sleep(Math.min(openRetryMs, remaining));
        continue;
      }
      const error = reason(e);
      throw e?.name === "SecurityError"
        ? new LocalizedError("token.openDenied", { error })
        : new LocalizedError("token.openFailed", { error });
    }
  }
  // Leave EN and BOOT alone on boards whose bridge drives them.
  await port.setSignals({ dataTerminalReady: false, requestToSend: false }).catch(() => {});

  let stream;
  let reader;
  let failed = null;
  try {
    stream = port.readable;
    reader = stream?.getReader();
  } catch (e) {
    failed = new LocalizedError("token.readFailed", { error: reason(e) });
  }
  if (!reader) {
    // A gadget unplugged just after the open leaves no stream to read.
    failed ??= new LocalizedError("token.disconnected");
    onReadError(failed);
    // Web Serial won't close a port whose stream another reader holds; it stays open, and unplugging frees it.
    await port.close().catch(() => {});
    throw failed;
  }

  const deadline = Date.now() + timeoutMs;
  const verdict = (reply) => (reply === "ok" ? null
    : reply === "error invalid" ? new LocalizedError("token.rejected")
    : new LocalizedError("token.storeFailed", { answer: reply }));
  let answer = null;
  let answerError = null;
  let stuck = false;
  // A write still out at the deadline once the gadget has answered: its answer stays in what the user is told.
  const stuckAfterAnswer = () => (answerError
    ? new LocalizedError("token.refusedStalled", { error: answerError })
    : new LocalizedError("token.storedStalled"));
  let answered;
  const answerHeard = new Promise((resolve) => { answered = resolve; });
  let readError = null;
  let ending = false;
  let readFailed;
  const readFailure = new Promise((resolve) => { readFailed = resolve; });
  const reading = (async () => {
    let decoder = new TextDecoder();
    let text = "";
    for (;;) {
      let chunk;
      try {
        chunk = await reader.read();
      } catch (e) {
        if (ending || !RECOVERABLE.has(e?.name)) throw e;
        onReadRetry(e);
        reader.releaseLock();
        if (Date.now() >= deadline) return;
        const fresh = port.readable;
        if (!fresh || fresh === stream) throw e;
        stream = fresh;
        reader = fresh.getReader();
        // Bytes around the gap may be lost, so a line it cut is no answer.
        decoder = new TextDecoder();
        text = "";
        // A stream that fails at once mustn't starve the timers; a send ending meanwhile cancels this reader.
        await sleep(0);
        if (ending) return;
        continue;
      }
      const { value, done } = chunk;
      if (done) return;
      text += decoder.decode(value, { stream: true });
      let nl;
      while ((nl = text.indexOf("\n")) >= 0) {
        const line = text.slice(0, nl).replace(/\r$/, "");
        text = text.slice(nl + 1);
        const m = line.match(/@sdk_token (ok|error \S+)/);
        // The first reply decides, but an ok read with it wins: a retry stored after a refused first command.
        if (m && (!answer || m[1] === "ok")) answer = m[1];
      }
      if (answer) {
        // The gadget restarts after it, and anything later isn't its answer.
        answerError = verdict(answer);
        answered();
        onAnswered(answerError);
        if (stuck) onWriteTimeout(stuckAfterAnswer());
        return;
      }
    }
  })().catch((e) => {
    // A send already ending has its reason, and nothing after the answer is a read failure.
    if (answer || ending) return;
    readError = new LocalizedError("token.readFailed", { error: reason(e) });
    onReadError(readError);
    readFailed();
  });

  try {
    await Promise.race([sleep(1000), readFailure]);   // a gadget restarted by the port opening boots first
    while (!answer && !readError && Date.now() < deadline) {
      const writer = port.writable.getWriter();
      let timer;
      let write;
      try {
        write = writer.write(new TextEncoder().encode(`\n>sdk_token=${token}\n`));
        const stalled = new Promise((resolve) => {
          timer = setTimeout(resolve, Math.max(0, deadline - Date.now()));
        });
        const finished = await Promise.race([
          write.then(() => true),
          readFailure.then(() => true),
          answerHeard.then(() => true),
          stalled.then(() => false),
        ]);
        if (!finished) {
          ending = true;
          stuck = true;
          const error = new LocalizedError("token.writeTimeout");
          onWriteTimeout(error);
          throw error;
        }
        // Answered with this write still out: it keeps the port until it settles, and still being out at the deadline is told.
        if (answer) stalled.then(() => onWriteTimeout(stuckAfterAnswer()));
      } finally {
        // A paced write can still hold the underlying serial writer. Keep
        // the send pending until it settles so the page keeps the port reserved.
        await write?.catch(() => {});
        stuck = false;
        clearTimeout(timer);
        writer.releaseLock();
      }
      const wait = Math.min(deadline, Date.now() + retryMs);
      while (!answer && !readError && Date.now() < wait) await sleep(Math.min(100, wait - Date.now()));
    }
  } catch (e) {
    // An answer stands whatever a write does after it, and a write failing after a read failure is the same trouble.
    if (!answer && (!readError || e instanceof LocalizedError)) throw e;
  } finally {
    ending = true;
    await reader.cancel().catch(() => {});
    await reading;
    reader.releaseLock();
    await port.close().catch(() => {});
  }

  if (answer) {
    if (answerError) throw answerError;
    return;
  }
  if (readError) throw readError;
  throw new LocalizedError("token.noAnswer");
}
