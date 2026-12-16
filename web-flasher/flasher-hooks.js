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

// Hooks into ESP Web Tools (pinned in index.html, since these rely on how
// version 10.4.0 works):
//
// - Its port picker shows only the selected board's USB devices: it calls
//   navigator.serial.requestPort() without filters, so this adds them.
// - Before erasing or writing, the board's flash must hold the build's
//   partitions: it publishes its esptool-js loader as window.esploader, so
//   this checks in front of loader.eraseFlash() and loader.writeFlash(). It
//   shows what writeFlash() throws as the error, but doesn't catch errors from
//   eraseFlash(), so a board that fails the check, or whose check can't be
//   made, skips the erase and the write throws (a board whose erase was asked
//   for is never written without it). The minimum is min_flash_bytes of the manifest the dialog
//   installs (its _manifest), or before the dialog has one the page's
//   (getSelection().minFlashBytes); without one, nothing is erased or
//   written. A check is kept only for the minimum it was made against.
// - A board whose flash holds its maker's own data (boards.json "erase":
//   false) is never erased: its eraseFlash() returns without erasing, and the
//   dialog (below) neither asks about an erase nor asks the installer for one.
//   The manifests keep new_install_prompt_erase true: false makes ESP Web
//   Tools erase without asking.
// - onInstalled(port) runs when a write finishes, with the port it used;
//   onErase() and onWrite() just before the erase and the write start, so the
//   page knows whether a stop left the gadget untouched, erased or partly
//   written.
// - The install dialog (ewt-install-dialog, a Lit element whose method and
//   state names survive the build) is patched on its prototype (dialog
//   below; each patch is skipped, and logged, if its method isn't there):
//   onConnected(dialog) once it has opened the port (no Improv probe: the
//   manifests set new_install_improv_wait_time 0), _startInstall(erase) and
//   its "ASK_ERASE" state without the erase for a board that is never erased
//   (getSelection().erase false), beforeInstall(dialog) awaited
//   before the install takes the port (false: no install), onClosing(dialog)
//   when the dialog starts to close, onDialogState(dialog, state) for each of
//   its screens (its _state), onState(state) for each install state,
//   transferLines() added under its progress during the install, and its
//   "Installation complete!" replaced by "Checking the version" and the
//   dialog closed, so the page reads the version back before it says Done.
//   The dialog's own text stays English (it has no language setting); the
//   lines the page adds follow the page's language. Where there are no custom
//   elements (Node's tests), the dialog isn't patched.

import { LocalizedError, render, t } from "./i18n.js";

// "303a:1001" -> { usbVendorId, usbProductId }
const usbFilter = (id) => {
  const [vid, pid] = id.split(":").map((h) => parseInt(h, 16));
  return { usbVendorId: vid, usbProductId: pid };
};

const MB = 1024 * 1024;

// A manifest's min_flash_bytes if it is one (a positive whole number), else null.
export const flashMinimum = (bytes) => (Number.isSafeInteger(bytes) && bytes > 0 ? bytes : null);
// What the check finds with no minimum to check against.
const NO_MINIMUM = Object.freeze({ noMinimum: true });

// getSelection() returns { usb: ["vid:pid", ...] or null, minFlashBytes (the
// page's manifest's, or null before it is in), erase }; erase false: the board
// is never erased.
export function installFlasherHooks({ getSelection, onInstalled, onErase, onWrite, dialog = {}, log = () => {} }) {
  let installing = null;   // the dialog that started the last install
  patchInstallDialog(dialog, log, () => getSelection().erase !== false, (d) => (installing = d));

  let lastPort = null;

  const requestPort = navigator.serial.requestPort.bind(navigator.serial);
  navigator.serial.requestPort = async (options = {}) => {
    const { usb } = getSelection();
    const filters = options.filters ?? (usb ? usb.map(usbFilter) : undefined);
    lastPort = await requestPort(filters ? { ...options, filters } : options);
    return lastPort;
  };

  let loader;
  Object.defineProperty(window, "esploader", {
    configurable: true,
    get: () => loader,
    set(value) {
      loader = value;
      let checked = null;   // { minimum, problem }: null, or the sizes in MB
      let eraseSkipped = false;   // an erase the dialog asked for didn't happen
      // null if the flash holds the build, else what is wrong.
      const checkFlash = async () => {
        // Once the dialog has its manifest, only that manifest's minimum counts.
        const minimum = flashMinimum(installing?._manifest ? installing._manifest.min_flash_bytes
          : getSelection().minFlashBytes);
        if (!minimum) return NO_MINIMUM;
        if (checked?.minimum === minimum) return checked.problem;
        const id = await value.readFlashId();
        const size = value.flashSizeBytes(value.DETECTED_FLASH_SIZES[(id >> 16) & 0xff] ?? "");
        let problem = null;
        // An unknown flash chip reports no size; let it through.
        if (size > 0 && size < minimum) {
          let needed = MB;
          while (needed < minimum) needed *= 2;
          problem = { needed: needed / MB, size: size / MB };
        }
        checked = { minimum, problem };
        return problem;
      };
      const eraseFlash = value.eraseFlash.bind(value);
      value.eraseFlash = async (...args) => {
        if (getSelection().erase === false) {
          log("installer: this board is never erased; erase skipped");
          return;
        }
        // The dialog doesn't catch what eraseFlash() throws (it would stay on
        // "Erasing"): a check that fails or can't be made skips the erase, and
        // writeFlash() then throws inside the dialog's handling, so a board
        // whose erase was asked for is never written unerased.
        const problem = await checkFlash().catch((error) => {
          log(`installer: flash size check failed before the erase (${error?.message ?? error}); erase skipped`);
          return error;
        });
        if (problem) {
          eraseSkipped = true;
          return;
        }
        onErase?.();
        return eraseFlash(...args);
      };
      const writeFlash = value.writeFlash.bind(value);
      value.writeFlash = async (options) => {
        const problem = await checkFlash();
        if (problem === NO_MINIMUM) throw new LocalizedError("flash.noMinimum");
        if (problem) throw new LocalizedError("flash.tooSmall", problem);
        if (eraseSkipped) throw new LocalizedError("flash.notErased");
        onWrite?.();
        await writeFlash(options);
        onInstalled?.(lastPort);
      };
    },
  });
}

// Patches ESP Web Tools 10.4.0's install dialog (see the top of this file).
function patchInstallDialog({ onConnected, beforeInstall, onClosing, onDialogState, onState, transferLines, onFinished }, log, mayErase, onStart) {
  const registry = globalThis.customElements;
  if (!registry) return;
  registry.whenDefined("ewt-install-dialog").then(() => {
    const proto = registry.get("ewt-install-dialog").prototype;
    const missing = (name) => {
      const ok = name in proto;
      if (!ok) log(`installer: no ${name} to patch; the page's own checks still run`);
      return !ok;
    };

    if (!missing("_initialize")) {
      const initialize = proto._initialize;
      proto._initialize = async function (justInstalled = false, ...rest) {
        await initialize.call(this, justInstalled, ...rest);
        if (!justInstalled && this._state !== "ERROR") onConnected?.(this);
      };
    }

    if (!missing("_startInstall")) {
      const startInstall = proto._startInstall;
      proto._startInstall = function (erase, ...rest) {
        onStart(this);
        return startInstall.call(this, erase && mayErase(), ...rest);
      };
    }

    // Before a first install the dialog asks whether to erase ("ASK_ERASE");
    // a board that is never erased goes straight to the install.
    const stateDesc = Object.getOwnPropertyDescriptor(proto, "_state");
    if (stateDesc?.set && stateDesc?.get) {
      Object.defineProperty(proto, "_state", {
        configurable: true,
        get: stateDesc.get,
        set(value) {
          if (value === "ASK_ERASE" && !mayErase()) return this._startInstall(false);
          stateDesc.set.call(this, value);
          onDialogState?.(this, value);
        },
      });
    } else {
      log("installer: no _state accessor; the dialog may still ask about an erase it won't do, and its Back doesn't cancel a pending Install");
    }

    if (!missing("_confirmInstall")) {
      const confirmInstall = proto._confirmInstall;
      proto._confirmInstall = async function (...args) {
        if ((await beforeInstall?.(this)) === false) return;
        return confirmInstall.apply(this, args);
      };
    }

    if (!missing("_closeDialog")) {
      const closeDialog = proto._closeDialog;
      proto._closeDialog = function (...args) {
        onClosing?.(this);
        return closeDialog.apply(this, args);
      };
    }

    // Lit keeps a reactive state's accessor on the prototype.
    const desc = Object.getOwnPropertyDescriptor(proto, "_installState");
    if (desc?.set && desc?.get) {
      Object.defineProperty(proto, "_installState", {
        configurable: true,
        get: desc.get,
        set(value) {
          desc.set.call(this, value);
          if (value) onState?.(value);
        },
      });
    } else {
      log("installer: no _installState accessor; install states aren't logged");
    }

    if (!missing("_renderProgress")) {
      const renderProgress = proto._renderProgress;
      proto._renderProgress = function (label, progress) {
        if (this._state !== "INSTALL" || !this._installConfirmed) return renderProgress.call(this, label, progress);
        const extra = document.createElement("span");
        for (const line of transferLines?.() ?? []) {
          const strong = document.createElement("strong");
          strong.textContent = render(line);
          extra.append(document.createElement("br"), document.createElement("br"), strong);
        }
        return renderProgress.call(this, [label, extra], progress);
      };
    }

    if (!missing("_renderInstall")) {
      const renderInstall = proto._renderInstall;
      const closing = new WeakSet();
      proto._renderInstall = function (...args) {
        // ESP Web Tools shows "Installation complete!" once its Improv check
        // is over (_client no longer undefined) and the port is open again.
        if (this._installState?.state !== "finished" || this._client === undefined) {
          return renderInstall.apply(this, args);
        }
        if (!closing.has(this)) {
          closing.add(this);
          setTimeout(() => {
            onFinished?.(this);
            this._closeDialog?.();
          }, 0);
        }
        // "Installing" is the dialog's own heading for this state.
        return ["Installing", this._renderProgress(t("install.written")), false];
      };
    }
  });
}
