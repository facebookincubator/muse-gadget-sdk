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

// The web flasher page's own script (index.html), kept in a file of its own:
// the page's Content-Security-Policy runs only scripts from this site.

import {
  createSessionLog, fingerprint, logFileName, stopMessage, transferLines, versionsMatch,
} from "./flasher-core.js";
import { flashMinimum, installFlasherHooks } from "./flasher-hooks.js";
import { installPacedSerial } from "./paced-serial.js";
import { isSdkToken, sendSdkToken } from "./sdk-token.js";
import { createTokenMemory } from "./token-memory.js";
import { readGadgetVersion } from "./version-read.js";
import { DeviceSettingsSession, SETTINGS, brightnessMin, settingValue, statusRows } from "./device-settings.js";
import {
  LocalizedError, hasString, initLanguage, language, message, render, renderRich, setLanguage, t, translatePage,
} from "./i18n.js";

// The whole session's log, for the Save log button: ESP Web Tools'
// and esptool-js's console output, the install's states, the version
// reads and the token step, every line masked as esp32/tools/redact.py
// masks secrets. Status lines go in as shown, in the page's language.
const log = createSessionLog();
log.teeConsole();
log.add("page", `Muse Gadget Web Flasher, ${navigator.userAgent}`);

const $ = (id) => document.getElementById(id);

// This browser's local storage, or null where it's blocked: then the
// page keeps nothing (no language choice, no token).
let storage = null;
try {
  storage = window.localStorage;
} catch {
  // Storage blocked.
}

// The page's language: the visitor's choice, kept in this browser, else
// the browser's own until they choose. Switching redraws every text,
// the status lines included, so they keep what they show as messages.
const statuses = new Map();   // status element -> [message, kind]
const redraws = [];
initLanguage({ storage, languages: navigator.languages ?? [navigator.language] });
const redraw = () => {
  translatePage(document);
  for (const [el, [text]] of statuses) el.textContent = render(text);
  for (const fn of redraws) fn();
};
for (const button of document.querySelectorAll("[data-lang]")) {
  button.addEventListener("click", () => {
    setLanguage(button.dataset.lang, { storage });
    log.add("page", `language ${language()}`);
    redraw();
  });
}
redraw();
log.add("page", `language ${language()}`);

const select = $("board");
const button = $("install");
const tokenInput = $("token");
const allPorts = $("all-ports");
const pacing = "SerialPort" in window ? installPacedSerial(SerialPort) : null;
// Without Web Serial the token and settings buttons stay off: these notes say why.
for (const id of ["token-unsupported", "settings-unsupported"]) {
  const note = $(id);   // absent from an older cached index.html
  if (!note || pacing) continue;
  note.dataset.i18n = window.isSecureContext === false ? "install.notAllowed" : "install.unsupported";
  note.textContent = t(note.dataset.i18n);
  note.hidden = false;
}
// text: a message(), an Error, text from elsewhere (shown as it is), or a
// list of them. A new status also goes to the session log.
const showStatus = (el, text, kind = "") => {
  statuses.set(el, [text, kind]);
  const shown = render(text);
  // Each text write to a live region can be announced again, so unchanged text is left alone.
  if (el.textContent !== shown) {
    el.textContent = shown;
    if (shown) log.add("status", shown);
  }
  el.className = kind ? `status ${kind}` : "status";
};
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

// A board list or build commit that hasn't come in by then fails like a missing one.
const STARTUP_WAIT_MS = 20000;
const errorText = (e) => e?.message || e?.name || String(e);

// build.json only names the footer's commit, so startup doesn't wait for it.
let buildState = "loading";   // then "loaded" or "unknown"
const showUnknownBuild = () => {
  if (buildState === "unknown") $("commit").textContent = t("footer.built.unknown");
};
redraws.push(showUnknownBuild);
const loadBuild = async () => {
  const r = await fetch("build.json", { cache: "no-cache", signal: AbortSignal.timeout(STARTUP_WAIT_MS) });
  if (!r.ok) throw new Error(`HTTP ${r.status}`);
  const commit = (await r.json())?.commit;
  if (typeof commit !== "string" || !/^[0-9a-f]{7,40}$/i.test(commit)) throw new Error("no commit id");
  return commit;
};
loadBuild().then(
  (commit) => {
    buildState = "loaded";
    log.add("page", `built from ${commit}`);
    const link = $("commit");
    link.href += `/commit/${commit}`;
    link.textContent = commit.slice(0, 7);
  },
  (e) => {
    buildState = "unknown";
    log.add("page", `built from an unknown commit (build.json: ${errorText(e)})`);
    showUnknownBuild();
  },
);

// Without a board list the page can't install, but the token step, Check
// version and Device settings still run: with no port filter and no
// board-specific write pacing.
const loadBoards = async () => {
  const r = await fetch("boards.json", { cache: "no-cache", signal: AbortSignal.timeout(STARTUP_WAIT_MS) });
  if (!r.ok) throw new Error(`HTTP ${r.status}`);
  const list = await r.json();
  const named = (value) => typeof value === "string" && value !== "";
  if (!Array.isArray(list) || !list.length || !list.every((b) => named(b?.board) && named(b.name))) {
    throw new Error("not a list of boards");
  }
  return list;
};
const boards = await loadBoards().catch((e) => {
  log.add("page", `boards.json failed to load (${errorText(e)})`);
  return [];
});
for (const { board, name } of boards) {
  select.add(new Option(name, board));
}

// The selected board and its build's manifest: the version it installs
// and how much flash it needs.
let board;
let manifest = null;
// The manifest's min_flash_bytes; null until a manifest that has one is in.
// Until then the installer stays off and ESP Web Tools has no manifest to
// install, so the flash check never runs without the build's minimum.
let minFlashBytes = null;
let manifestRequest = 0;
let manifestFailed = false;
// A manifest that hasn't come in by then fails like a missing one.
const MANIFEST_WAIT_MS = 20000;
// Redraws the page's buttons once they are set up (renderSettings, below).
let renderControls = () => {};
// Resolves to whether this was still the newest selection when its
// manifest came in; false at once when no board matches the selection.
const update = async () => {
  const request = ++manifestRequest;
  board = boards.find((b) => b.board === select.value);
  button.removeAttribute("manifest");
  manifest = null;
  minFlashBytes = null;
  renderControls();
  // Boards whose USB bridge drops bytes get their writes paced.
  pacing?.set(board?.pacing ?? null);
  showBoardNote();
  // Wrist-worn products (boards.json "worn"): a wake can stall the update.
  $("worn-note").hidden = !board?.worn;
  $("all-ports-row").hidden = !board?.usb;
  if (!board) {
    manifestFailed = true;
    showStatus($("install-status"), message("install.noBoards"), "error");
    return false;
  }
  const manifestPath = `firmware/${board.board}/manifest.json`;
  const loaded = await fetch(manifestPath, { cache: "no-cache", signal: AbortSignal.timeout(MANIFEST_WAIT_MS) })
    .then((r) => r.json()).catch(() => null);
  // The selection may have changed while this request was pending.
  if (request !== manifestRequest) return false;
  manifest = loaded;
  minFlashBytes = flashMinimum(loaded?.min_flash_bytes);
  if (minFlashBytes) {
    button.setAttribute("manifest", manifestPath);
    if (manifestFailed) showStatus($("install-status"), "");
  } else {
    showStatus($("install-status"), message("install.noManifest"), "error");
  }
  manifestFailed = !minFlashBytes;
  renderControls();
  return true;
};
// A board's note is "note.<board>" in i18n.js, if it has one.
const showBoardNote = () => {
  const key = board ? `note.${board.board}` : null;
  renderRich($("board-note"), key && hasString(key) ? t(key) : "");
};
redraws.push(() => board && showBoardNote());
const selectBoard = async () => {
  if (await update()) log.add("page", `board ${board.board}: this page installs ${manifest?.version ?? "(no manifest)"}`);
};
select.addEventListener("change", selectBoard);
await selectBoard();

// The token: kept in this page only, unless the user ticks "Remember
// this token on this computer" (token-memory.js). Once
// entered, step 1 folds to its first 12 characters (the hint
// gadgets.muse.ai shows; this page only, never a log) and step 2 takes
// the focus.
const memory = createTokenMemory(storage, isSdkToken);
const token = () => memory.token();
const remember = $("token-remember");
const showRemember = () => {
  remember.checked = memory.remember();
  $("token-forget").hidden = !memory.saved();
};
const showToken = (entering = false) => {
  const saved = token();
  const done = Boolean(saved) && !entering;
  $("step-token").className = `card step ${done ? "done" : "active"}`;
  $("step-install").className = `card step ${done ? "active" : "waiting"}`;
  $("token-badge").textContent = done ? "✓" : "1";
  $("token-saved").hidden = !done;
  $("token-entry").hidden = done;
  $("token-hint").textContent = saved ? `${saved.slice(0, 12)}…` : "";
  $("token-warning").hidden = Boolean(saved);
  showRemember();
};
if (token()) log.add("token", `remembered on this computer (${fingerprint(token())})`);
tokenInput.addEventListener("input", () => {
  const value = tokenInput.value.trim();
  if (memory.enter(value)) {
    tokenInput.value = "";
    showStatus($("token-check"), "");
    log.add("token", `entered (${fingerprint(value)})`);
    showToken();
    select.focus();
  } else {
    showStatus($("token-check"), value ? message("token.invalid") : "", value ? "error" : "");
  }
});
tokenInput.addEventListener("blur", () => {
  if (!tokenInput.value.trim()) showToken();   // changed their mind
});
$("change-token").addEventListener("click", (e) => {
  e.preventDefault();
  showToken(true);
  tokenInput.focus();
});
$("clear-token").addEventListener("click", (e) => {
  e.preventDefault();
  memory.clear();
  log.add("token", "cleared (and any saved copy deleted)");
  showToken();
  tokenInput.focus();
});
remember.addEventListener("change", () => {
  memory.setRemember(remember.checked);
  log.add("token", remember.checked ? `remember on (${memory.saved() ? "saved" : "saved once it reaches a gadget"})` : "remember off (saved copy deleted)");
  showRemember();
});
$("token-forget").addEventListener("click", () => {
  memory.forget();
  log.add("token", "saved copy forgotten");
  showRemember();
});
showToken();
if (token()) select.focus();

// While the token goes out, Device settings can't take a port.
let tokenSending = false;
// Sends the token over `port`, the one picked for this send and no other,
// saying how it goes in statusEl. `says` gives what to say while sending,
// once the gadget stored it and on a failure (the install step names the
// version it checked). `hintOtherPort`: a silent port gets the hint to
// pick the board's other port (a CH342 bridge shows two, #556).
const send = async (port, statusEl, says = {}, { hintOtherPort = false } = {}) => {
  if (tokenSending) return;
  const value = token();
  showStatus(statusEl, says.sending ?? message("token.sending"));
  log.add("token", `sending the SDK token (${fingerprint(value)})`);
  tokenSending = true;
  renderSettings();
  const failed = (e) => showStatus(statusEl, says.failed?.(e) ?? e, "error");
  let stored = false;
  const storedIt = () => {
    if (!stored) {
      stored = true;
      memory.sent(value);
      log.add("token", `the gadget stored it and restarts with it${memory.saved() ? "; saved on this computer" : ""}`);
      showRemember();
    }
    showStatus(statusEl, says.sent ?? message("token.sent"), "ok");
  };
  let retries = 0;
  try {
    await sendSdkToken(port, value, {
      // Said at once; the port controls stay off until the send ends.
      onAnswered: (error) => (error ? failed(error) : storedIt()),
      onWriteTimeout: (error) => (stored ? showStatus(statusEl, error, "error") : failed(error)),
      onReadError: failed,
      onReadRetry: (e) => {
        if (++retries <= 3) log.add("token", `read error, reading on: ${e?.name}${e?.message ? ` (${e.message})` : ""}`);
      },
    });
    storedIt();
  } catch (e) {
    log.add("token", `failed: ${e.message}`);
    const shown = hintOtherPort && e?.i18n?.key === "token.noAnswer"
      ? message("token.noAnswerTryOther")
      : e;
    showStatus(statusEl, says.failed?.(e) ?? shown, "error");
  } finally {
    const more = retries - 3;
    if (more > 0) log.add("token", `${more} more read error${more === 1 ? "" : "s"}, read on the same way`);
    tokenSending = false;
    renderSettings();
  }
};

// Reads the gadget's version; resolves to { version, source } or null, and
// onFailed(error) hears why this read failed, if it did (a failed read at once,
// though a stuck write may keep the port a while longer).
// A read that opens the port holds it: the installer, the token step and
// Device settings wait for it.
let versionReading = false;
const readVersion = async (port, what, { onFailed, ...options } = {}) => {
  const holds = options.open !== false;
  if (holds) {
    versionReading = true;
    renderSettings();
  }
  try {
    const found = await readGadgetVersion(port, { ...options, onReadError: onFailed, onLine: (line) => log.add("gadget", line) });
    log.add("version", found ? `${what}: ${found.version} (${found.source === "answer" ? "asked" : "boot log"})` : `${what}: the gadget didn't say`);
    return found;
  } catch (e) {
    log.add("version", `${what}: ${e.message}`);
    onFailed?.(e);
    return null;
  } finally {
    if (holds) {
      versionReading = false;
      renderSettings();
    }
  }
};
const portName = (port) => {
  const { usbVendorId: v, usbProductId: p } = port?.getInfo?.() ?? {};
  return v === undefined ? "a serial port" : `USB ${v.toString(16).padStart(4, "0")}:${p.toString(16).padStart(4, "0")}`;
};

// One run of the installer, from the dialog opening its port to it closing.
let installRun = null;
// What keeps the board put for the installer, whose port filter, manifest, erase
// policy and pacing come from it: each { port } from its picker (null while it's
// open) until the page is done with the dialog that used the port.
const portHolds = new Set();
const takeHold = () => {
  const hold = { port: null };
  portHolds.add(hold);
  renderControls();
  return hold;
};
const releaseHold = (hold) => {
  portHolds.delete(hold);
  renderControls();
};
const releasePort = (port) => {
  for (const hold of portHolds) if (hold.port === port) portHolds.delete(hold);
  renderControls();
};
// The hold of a pick whose port hasn't been asked to open yet: only that next open is the
// pick's, so only its failure (which gets no dialog) gives the hold back.
const awaitingOpen = new WeakMap();
// Each picked port's last close() as { closing, pending }: it can still be settling after Web
// Serial has cleared both streams, and a second close() meanwhile fails at once.
const lastClose = new WeakMap();
// What `promise` resolves to, or undefined once `ms` have passed.
const within = (promise, ms) => {
  let timer;
  return Promise.race([promise, new Promise((resolve) => { timer = setTimeout(resolve, ms); })])
    .finally(() => clearTimeout(timer));
};
// Ports whose aborted version read got stuck on a write the gadget didn't take, each to its
// quarantine: no picker hands them out until a close of the port succeeds or it's unplugged.
const stuckPorts = new WeakMap();
const quarantine = (port, readDone) => {
  const q = {};
  stuckPorts.set(port, q);
  log.add("install", `the version read is stuck writing to ${portName(port)}; that port stays out of use until it closes or is unplugged`);
  // An unplugged port can come back as the same object, opened by something else: from then on
  // this quarantine neither closes nor frees it.
  const live = () => stuckPorts.get(port) === q;
  const release = () => {
    if (!live()) return;
    stuckPorts.delete(port);
    port.removeEventListener?.("disconnect", release);
    log.add("install", `${portName(port)} is free again`);
  };
  port.addEventListener?.("disconnect", release);
  readDone.then(() => live() && portClosed(port, live)).then(async (closed) => {
    const last = lastClose.get(port);
    if (!closed && live() && last?.pending) closed = await last.closing.then(() => live() && !(port.readable || port.writable), () => false);
    if (closed) release();
  }).catch(() => {});
};
// Each port's unplugs, counted from when an install run first connects to it: a run keeps its port out
// of use only while the connection it had is still there, since an unplugged port can come back as the
// same object, opened by something else.
const unplugs = new WeakMap();
const pickedAt = new WeakMap();   // a port's unplugs when the installer last picked it
const unplugsOf = (port) => {
  if (!unplugs.has(port)) {
    unplugs.set(port, 0);
    port.addEventListener?.("disconnect", () => unplugs.set(port, unplugs.get(port) + 1));
  }
  return unplugs.get(port);
};
// Stops the version read the dialog's connection started. A write the gadget doesn't take outlives
// the abort, so the read gets 2 s, then its port is kept out of use, if the wait is still `wanted()`
// and the port hasn't been unplugged since the run connected; resolves to whether the read ended.
const oldReadStopped = async (s, wanted = () => true) => {
  if (!s.oldRead) return true;
  s.oldRead.abort.abort();
  if (!stuckPorts.has(s.port) && await within(s.oldRead.done.then(() => true), 2000)) return true;
  if (!stuckPorts.has(s.port) && wanted() && unplugsOf(s.port) === s.unplugs) quarantine(s.port, s.oldRead.done);
  return false;
};
// Dialogs the user or the page has started closing: nothing installs from them.
const closingDialogs = new WeakSet();
// The run's pending Install click, if any: a newer screen in its dialog (Back) drops it.
const dropAttempt = (dialog) => {
  if (installRun?.dialog === dialog) installRun.attempt = null;
};
// While the gadget mustn't be touched, leaving the page asks first.
let busy = false;
window.addEventListener("beforeunload", (e) => {
  if (busy) e.preventDefault();
});

// The installer dialog's module didn't load: Connect & install stays off, and a note says why.
let dialogFailed = false;

// The page's own pickers skip the installer's hold below: Send token and Check
// version hold the board with their own flags, and Device settings closes its
// port when the board changes.
let pickPort = () => navigator.serial.requestPort();

if (pacing) {
  let lastLogged = "";
  // The install dialog's module, loaded with the page: an open page never needs it from
  // the site again (a later deploy or rollback may have removed it), and the button opens
  // the port before it loads the dialog, which is what closes the port.
  import("./vendor/esp-web-tools/install-dialog-im156JnI.js").catch((e) => {
    log.add("install", `installer dialog failed to load (${e?.message ?? e})`);
    dialogFailed = true;
    renderControls();
  });
  customElements.whenDefined("ewt-install-dialog").then(() => renderControls());
  installFlasherHooks({
    getSelection: () => ({ usb: allPorts.checked ? null : board?.usb ?? null, minFlashBytes, erase: board?.erase ?? true }),
    onErase: () => {
      if (installRun) installRun.erased = true;
      log.add("install", "erasing the flash");
    },
    onWrite: () => {
      if (installRun) installRun.writeStarted = true;
      log.add("install", "writing the firmware");
    },
    onInstalled: (port) => {
      if (installRun) installRun.installed = true;
      log.add("install", `written over ${portName(port)}`);
    },
    log: (text) => log.add("page", text),
    dialog: {
      // The dialog has the port open: read the version the gadget runs
      // now, so a stop can say what it still runs.
      // The dialog also starts over after a failed install (its Back):
      // the same run, keeping what the gadget went through.
      onConnected: (dialog) => {
        if (installRun?.dialog === dialog) {
          if (installRun.erased || installRun.writeStarted) return;
        } else {
          installRun = {
            dialog, board, manifest, port: dialog.port, started: false, erased: false, writeStarted: false,
            installed: false, oldVersion: null, unplugs: pickedAt.get(dialog.port) ?? unplugsOf(dialog.port),
          };
          log.add("install", `connected to ${portName(dialog.port)} for ${board.name}; this page installs ${manifest?.version ?? "?"}`);
          showStatus($("install-status"), "");
          renderControls();
        }
        const s = installRun;
        if (s.oldRead) return;
        const abort = new AbortController();
        s.oldRead = {
          abort,
          done: readVersion(s.port, "before", { open: false, timeoutMs: 4500, askEveryMs: 1500, signal: abort.signal })
            .then((found) => (s.oldVersion = found?.version ?? null)),
        };
      },
      // The install takes the port: stop the read first, then install only if this Install click is
      // still the run's one pending click, on the same screen of a dialog that is still up. A read
      // that won't stop means the install couldn't take the port either, and so does an unplug since
      // the dialog connected: close the dialog. A click dropped meanwhile (Back) leaves the dialog as
      // the user left it.
      beforeInstall: async (dialog) => {
        const s = installRun;
        if (!s) return !closingDialogs.has(dialog);
        if (s.dialog !== dialog || s.attempt || closingDialogs.has(dialog)) return false;
        const attempt = (s.attempt = {});
        const stopped = await oldReadStopped(s, () => s.attempt === attempt);
        const current = s.attempt === attempt;
        if (current) s.attempt = null;
        if (!current || installRun !== s) return false;
        if (!stopped || unplugsOf(s.port) !== s.unplugs) {
          if (!closingDialogs.has(dialog)) {
            closingDialogs.add(dialog);
            dialog._closeDialog?.();
          }
          return false;
        }
        if (closingDialogs.has(dialog)) return false;
        s.started = true;
        busy = true;
        log.add("install", "install confirmed");
        return true;
      },
      onDialogState: dropAttempt,
      onClosing: (dialog) => {
        closingDialogs.add(dialog);
        dropAttempt(dialog);
      },
      onState: (state) => {
        // Every install state carries the manifest the dialog installs: the
        // version read back afterwards must be that one, even if the page
        // loaded an older manifest before a new build was published.
        if (installRun && state.manifest) installRun.manifest = state.manifest;
        const pct = state.state === "writing" ? Math.floor((state.details?.percentage ?? 0) / 10) * 10 : null;
        const line = pct === null ? `${state.state}: ${state.message}` : `writing: ${pct}%`;
        if (line !== lastLogged) {
          lastLogged = line;
          log.add("install", line);
          if (state.state === "error") log.add("install", `error ${state.details?.error ?? ""}`, state.details?.details ?? "");
        }
        if (state.state === "erasing" || state.state === "writing") {
          showStatus($("install-status"), transferLines(board));
        }
      },
      // Drawn into the dialog, in the page's language.
      transferLines: () => transferLines(board),
      onFinished: () => log.add("install", "written; closing the installer to check the version"),
    },
  });

  // ESP Web Tools' button, and its Try Again after a cancel, ask for a port here
  // and open it before they make the dialog: a failed open gets no dialog.
  const requestPort = navigator.serial.requestPort.bind(navigator.serial);
  pickPort = requestPort;
  navigator.serial.requestPort = async (...args) => {
    // The "No port selected" dialog loads after the cancel, so its Try Again can come while
    // Connect & install is off: then it gets no port, which the button takes as no pick.
    if ($("install-activate").disabled) {
      log.add("install", "Try Again while Connect & install is off: no port asked for");
      return null;
    }
    const hold = takeHold();
    let port;
    try {
      port = hold.port = await requestPort(...args);
    } catch (e) {
      releaseHold(hold);
      throw e;
    }
    if (stuckPorts.has(port)) {
      releaseHold(hold);
      showStatus($("install-status"), message("port.stuck"), "error");
      return null;
    }
    awaitingOpen.set(port, hold);
    pickedAt.set(port, unplugsOf(port));   // an unplug before the dialog connects counts too
    if (!lastClose.has(port)) {
      lastClose.set(port, null);
      const { open, close } = port;
      port.open = async (...options) => {
        const hold = awaitingOpen.get(port);
        awaitingOpen.delete(port);
        try {
          return await open.apply(port, options);
        } catch (e) {
          if (hold) releaseHold(hold);
          throw e;
        }
      };
      port.close = (...options) => {
        const pending = lastClose.get(port)?.pending;
        const closing = close.apply(port, options);
        if (!pending) {
          const last = { closing, pending: true };
          const settled = () => { last.pending = false; };
          closing.then(settled, settled);
          lastClose.set(port, last);
        }
        return closing;
      };
    }
    return port;
  };
}

// A best-effort wait for the port to close, about 4 s (longer when a throttled tab's timers run late):
// up to 2 s for its streams to go, then it closes the port unless a close is pending, the rest for the
// close; once `live()` is false it leaves the port alone. Resolves to whether a close succeeded.
const portClosed = async (port, live = () => true) => {
  const start = performance.now();
  const open = () => Boolean(port.readable || port.writable);
  while (live() && open() && performance.now() - start < 2000) await sleep(100);
  if (!live()) return false;
  const last = lastClose.get(port);
  const closing = last?.pending || !open() ? last?.closing : port.close();
  if (!closing) return !open();
  const closed = closing.then(() => live() && !open(), () => false);
  return (await within(closed, Math.max(0, start + 4000 - performance.now()))) === true;
};

// After an install the installer closes, and the page reads the version
// back before it sends the token and says Done. A stop before the
// end says what state the gadget is in.
const afterInstall = async (s) => {
  const status = $("install-status");
  const stopped = () => stopMessage({
    erased: s.erased, writeStarted: s.writeStarted, cancelled: !s.started, oldVersion: s.oldVersion,
  });
  if (!(await oldReadStopped(s))) {
    busy = false;
    showStatus(status, [stopped(), message("port.stuck")], "error");
    return;
  }
  const closed = await portClosed(s.port);

  if (!s.installed) {
    busy = false;
    showStatus(status, stopped(), s.started || s.erased ? "error" : "");
    return;
  }
  // The port is still the installer's: the read-back can't open it.
  if (!closed) {
    busy = false;
    showStatus(status, message("install.portNotClosed"), "error");
    return;
  }

  showStatus(status, [message("install.checking"), ...transferLines(s.board)]);
  const expected = s.manifest?.version ?? null;
  let stalled = false;
  let failed = false;
  const found = await readVersion(s.port, "after", {
    onWriteTimeout: (error) => { stalled = true; showStatus(status, error, "error"); },
    onFailed: (error) => {
      failed = true;
      if (!stalled) showStatus(status, message("install.noVersionBecause", { error: error.reason ?? error }), "error");
    },
  });
  busy = false;
  if (!found) {
    if (!stalled && !failed) showStatus(status, message("install.noVersion"), "error");
    return;
  }
  const { version } = found;
  if (!versionsMatch(expected, found.version)) {
    showStatus(
      status,
      expected ? message("install.wrongVersion", { version, expected }) : message("install.wrongVersionUnknown", { version }),
      "error",
    );
    return;
  }
  log.add("version", `matches the manifest's ${expected}`);
  if (!token()) {
    showStatus(status, message("install.needToken", { version }), "error");
    tokenInput.focus();
    return;
  }
  await send(s.port, status, {
    sending: message("install.sendingToken", { version }),
    sent: message("install.done", { version }),
    failed: (error) => message("install.tokenFailed", { version, error }),
  });
};
document.addEventListener("closed", async (e) => {
  if (e.target.localName !== "ewt-install-dialog") return;
  // Only the run on the port this dialog used.
  const port = e.target.port ?? installRun?.port;
  const s = installRun?.port === port ? installRun : null;
  if (s) installRun = null;
  const hold = takeHold();
  try {
    if (s) await afterInstall(s);
    else if (port) await portClosed(port);
  } finally {
    // The board comes back even if the port couldn't be closed.
    if (port) releasePort(port);
    releaseHold(hold);
  }
});

const askForPort = async (statusEl) => {
  try {
    const port = await pickPort();
    if (!stuckPorts.has(port)) return port;
    showStatus(statusEl, message("port.stuck"), "error");
    return null;
  } catch (e) {
    // Cancelling the picker says nothing; any other rejection is shown in statusEl.
    if (e?.name !== "NotFoundError") {
      showStatus(statusEl, message("port.pickFailed", { error: e?.message || e?.name || String(e) }), "error");
    }
    return null;   // no port picked
  }
};

$("send-token").disabled = !pacing;
$("send-token").addEventListener("click", async () => {
  if (!token()) {
    showStatus($("token-status"), message("already.needToken"), "error");
    tokenInput.focus();
    return;
  }
  const port = await askForPort($("token-status"));
  if (port) await send(port, $("token-status"), {}, { hintOtherPort: true });
});

$("check-version").disabled = !pacing;
$("check-version").addEventListener("click", async () => {
  const port = await askForPort($("token-status"));
  if (!port) return;
  const status = $("token-status");
  showStatus(status, message("version.asking"));
  let stalled = false;
  let failed = false;
  const found = await readVersion(port, "check", {
    onWriteTimeout: (error) => { stalled = true; showStatus(status, error, "error"); },
    onFailed: (error) => {
      failed = true;
      if (!stalled) showStatus(status, error, "error");
    },
  });
  const expected = manifest?.version;
  if (!found) {
    if (!stalled && !failed) showStatus(status, message("version.none"), "error");
    return;
  }
  if (!board) {
    showStatus(status, message("version.noBoards", { version: found.version }));
    return;
  }
  const params = { version: found.version, board: board.name };
  if (versionsMatch(expected, found.version)) {
    showStatus(status, message("version.current", params), "ok");
  } else if (expected) {
    showStatus(status, message("version.other", { ...params, expected }));
  } else {
    showStatus(status, message("version.noBuild", params));
  }
});

$("save-log").addEventListener("click", () => {
  if (buildState === "loading") log.add("page", "build.json still loading, so the commit isn't known yet");
  log.add("page", "log saved");
  const link = document.createElement("a");
  link.href = URL.createObjectURL(new Blob([log.text()], { type: "text/plain" }));
  link.download = logFileName(board?.board, new Date());
  link.click();
  setTimeout(() => URL.revokeObjectURL(link.href), 1000);
});

// Device settings: reads ">status" and changes the settings
// device-settings.js allows that the gadget reports, each confirmed by the
// gadget and read back.
const field = (key) => $(`set-${key}`);
// The settings this page has a control for: an older index.html (cached) has
// no Wake word row.
const SETTING_KEYS = Object.keys(SETTINGS).filter((key) => field(key));
let settings = null;   // the open DeviceSettingsSession
let confirmed = null;  // the gadget's last status
let settingsBusy = false;
let settingsClosing = null;   // close() of the last session, until it finishes
const draft = () =>
  Object.fromEntries(SETTING_KEYS.map((key) => [
    key,
    SETTINGS[key].boolean ? field(key).checked : field(key).value === "" ? NaN : Number(field(key).value),
  ]));
const reported = (key) => settingValue(confirmed, key) !== undefined;
const edits = () => {
  if (!confirmed) return [];
  const values = draft();
  return SETTING_KEYS.filter((key) => reported(key) && values[key] !== settingValue(confirmed, key));
};
const renderSettings = () => {
  const online = Boolean(settings?.online);
  const changed = edits();
  // One install at a time, and no other port action until the page is done with its port (the
  // read-back and token send follow the dialog). installRun also covers a dialog whose port
  // skipped the picker hook.
  const installing = portHolds.size > 0 || Boolean(installRun);
  $("settings-connect").textContent = t(online ? "settings.disconnect" : "settings.connect");
  $("settings-connect").disabled =
    settingsBusy || !pacing || Boolean(settingsClosing) || versionReading || tokenSending || installing;
  // While the card holds a port, or is still giving one back, the
  // installer and the token step can't open it: they stay off until then.
  // (Closing first on their click wouldn't do: the port picker needs the
  // click's user activation, and closing can take a moment.)
  const holding = Boolean(settings || settingsClosing);
  // The board stays put while the installer, a token send or a version read uses a port.
  select.disabled = installing || tokenSending || versionReading;
  // The button opens the port before the dialog that closes it: on only once the dialog is defined.
  const dialogDefined = Boolean(customElements.get("ewt-install-dialog"));
  $("install-activate").disabled = holding || tokenSending || installing || !minFlashBytes || !dialogDefined;
  const dialogNote = $("install-dialog-failed");   // absent from an older cached index.html
  if (dialogNote) dialogNote.hidden = !dialogFailed || dialogDefined;
  $("send-token").disabled = !pacing || holding || tokenSending || installing;
  // Check version opens a port too, and while a version read holds one
  // the installer and the token step wait as well.
  $("check-version").disabled = !pacing || holding || tokenSending || versionReading || installing;
  if (versionReading) $("install-activate").disabled = $("send-token").disabled = true;
  $("settings-holds-port").hidden = $("settings-holds-token").hidden = !holding;
  $("settings-reload").hidden = !online;
  $("settings-reload").disabled = settingsBusy;
  $("settings-form").hidden = !confirmed;
  $("settings-fields").disabled = settingsBusy || !online;
  $("settings-save").disabled =
    settingsBusy || !online || !changed.length || !$("settings-form").checkValidity();
  $("settings-changes").textContent = changed.length ? t("settings.unsaved", { count: changed.length }) : "";
  $("out-brightness").textContent = `${field("brightness").value}%`;
  $("out-volume").textContent = `${field("volume").value}%`;
  $("out-mic_gain").textContent = `${field("mic_gain").value} dB`;
  $("settings-device").hidden = $("settings-all").hidden = !confirmed;
  if (confirmed) {
    const { name, fw, wifi } = confirmed.device;
    const unknown = message("settings.unknown");
    $("settings-device").textContent = t("settings.device", {
      board: confirmed.board, name: name || "Muse Gadget", fw: fw || unknown, wifi: wifi?.state || unknown,
    });
  }
  $("settings-rows").replaceChildren(
    ...(confirmed ? statusRows(confirmed) : []).map((cells) => {
      const tr = document.createElement("tr");
      for (const text of cells) {
        const td = document.createElement("td");
        td.textContent = text;
        tr.append(td);
      }
      return tr;
    }),
  );
};
const showSettings = (status) => {
  confirmed = status;
  if (status) {
    field("brightness").min = brightnessMin(status);   // the gadget's own floor, if it has one
    for (const key of SETTING_KEYS) {
      // Only the settings this board reports: the rest are hidden and left
      // out of the form's checks.
      const shown = reported(key);
      field(key).disabled = !shown;
      for (const el of [$(`control-${key}`), $(`label-${key}`)]) if (el) el.hidden = !shown;   // an older page has neither
      if (!shown) continue;
      if (SETTINGS[key].boolean) field(key).checked = settingValue(status, key);
      else field(key).value = settingValue(status, key);
    }
  }
  renderSettings();
};
const settingsTask = async (fn) => {
  settingsBusy = true;
  renderSettings();
  try {
    await fn();
  } catch (e) {
    showStatus($("settings-status"), e instanceof Error && e.code ? e : message("settings.talkFailed"), "error");
  } finally {
    settingsBusy = false;
    renderSettings();
  }
};
// Gives the port back; the installer and token step wait for it.
const closeSettings = async () => {
  const old = settings;
  settings = null;
  if (!old) return;
  const closing = old.close();
  settingsClosing = closing;
  showSettings(null);
  try {
    await closing;
    showStatus($("settings-status"), message("settings.disconnected"));
  } catch (e) {
    showStatus($("settings-status"), e, "error");
  } finally {
    if (settingsClosing === closing) settingsClosing = null;
    renderSettings();
  }
};
$("settings-connect").addEventListener("click", () =>
  settingsTask(async () => {
    if (settings) return closeSettings();
    const port = await askForPort($("settings-status"));
    if (!port) return;
    const session = new DeviceSettingsSession(port, {
      // The card keeps the port until it has closed; meanwhile it says why.
      onCloseStuck: (e) => showStatus($("settings-status"), e, "error"),
      onDisconnect: (e) => {
        if (settings !== session) return;
        settings = null;
        const closing = session.close().catch(() => {});
        settingsClosing = closing;
        showSettings(null);
        showStatus($("settings-status"), e.message ? e : message("settings.unplugged"), "error");
        closing.then(() => {
          if (settingsClosing === closing) settingsClosing = null;
          renderSettings();
        });
      },
    });
    settings = session;
    renderSettings();   // the installer and token step go off from here
    showStatus($("settings-status"), message("settings.reading"));
    let status;
    try {
      status = await session.connect();
    } catch (e) {
      if (settings !== session) return;   // closed meanwhile; it said so
      settings = null;
      throw e;
    }
    if (settings !== session) return;
    showSettings(status);
    showStatus($("settings-status"), message("settings.current"), "ok");
  }),
);
// Results from a session closed meanwhile (the board changed) are
// dropped: closeSettings() already cleared the card.
$("settings-reload").addEventListener("click", () =>
  settingsTask(async () => {
    const session = settings;
    if (!session) return;
    const status = await session.query();
    if (settings !== session) return;
    showSettings(status);
    showStatus($("settings-status"), message("settings.current"), "ok");
  }),
);
$("settings-form").addEventListener("submit", (e) => {
  e.preventDefault();
  if (settingsBusy || !settings || !$("settings-form").reportValidity()) return;
  void settingsTask(async () => {
    const session = settings;
    const values = draft();
    let status = confirmed;
    let key;
    try {
      for (key of edits()) {
        showStatus($("settings-status"), message("settings.saving"));
        status = await session.set(key, values[key]);
      }
    } catch (e) {
      if (settings !== session) return;
      // Show what the gadget has now; edits not yet saved are dropped.
      try {
        if (session.online) showSettings(await session.query());
      } catch {}
      const setting = message(`setting.${key}`);
      throw Object.assign(
        e.code ? new LocalizedError("settings.saveFailed", { setting, error: e }) : new LocalizedError("settings.notSaved", { setting }),
        { code: "SAVE" },
      );
    }
    if (settings !== session) return;
    showSettings(status);
    showStatus($("settings-status"), message("settings.saved"), "ok");
  });
});
for (const key of SETTING_KEYS) field(key).addEventListener("input", renderSettings);
// The selected board sets the port filter and pacing; changing it closes
// the gadget's port.
select.addEventListener("change", closeSettings);
window.addEventListener("pagehide", () => settings?.close().catch(() => {}));
redraws.push(renderSettings);
renderControls = renderSettings;
renderSettings();
