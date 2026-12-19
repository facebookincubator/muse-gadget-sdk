#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Build a Muse gadget app (WebAssembly, apps API 1.x) from C, and check it as the gadget will.

    python3 build.py APP_FOLDER                       its .c files -> APP_FOLDER/app.wasm
    python3 build.py app.c [more.c ...] [-o app.wasm]

Uses wasi-sdk if it finds one ($WASI_SDK, ~/wasi-sdk, /opt/wasi-sdk), else Zig's
clang from the ziglang package of the Python that runs this script, ziglang 0.17.1
exactly: the same source then makes the same app byte for byte (the SDK's zig.txt
pins it with its wheels' hashes):

    python3 -m venv ~/gadget-sdk/venv && ~/gadget-sdk/venv/bin/pip install ziglang==0.17.1
    ~/gadget-sdk/venv/bin/python build.py ~/workspace/gadgets/apps/hello

gadget.h is next to this script. The app can use libc's pure functions (memcpy,
strlen, sinf, malloc) but nothing that reaches WASI, which gadgets don't offer:
stdio (printf, even snprintf) and the clock (time) do. It's compiled for what the
gadget's interpreter takes: the wasm MVP plus bulk memory, sign extension, mutable
globals and non-trapping float-to-int, as a WASI reactor (its _initialize, if
any, runs before on_start).

Then it checks the module as the gadget will, and deletes it if the gadget would
refuse it: an import from any module but "gadget", or one the API doesn't have or
with another signature; no on_start export, or a callback (on_start, on_frame,
on_event, on_stop, _initialize) with another signature; a start function,
__post_instantiate or __wasm_call_ctors; a manifest (GADGET_MANIFEST) that
isn't JSON or has a wrong api or name; more than 256 KB. It warns when there's no
manifest (the app then gets no permissions and no devices) and when the app calls
something whose permission the manifest doesn't ask for.

The API's functions come from api.capabilities.json: --capabilities FILE, else api.capabilities.json
beside this script or in api/ under it, else gadget.h's declarations. app.api
serves the gadget's own, in parts: joined, they're api.capabilities.json.

LVGL: an app that includes "lvgl.h" can also call LVGL's own functions, the
ones the gadget serves from its "lvgl" module (lvgl.capabilities.json, beside
this script or in api/; app.api gives the gadget's own). It's compiled against
the headers of the LVGL release the gadget runs, with lv_conf.h, gadget_lvgl.c
and gadget_lvgl_support.c from lvgl_app/ here (or the gadget's copy): --lvgl
DIR names an LVGL checkout at that release, else $GADGET_LVGL, else build.py
fetches that release's public headers from GitHub once (checking each one's
SHA-256 against lvgl.capabilities.json) into ~/.cache/muse-gadget-sdk/.
"""
import argparse
import atexit
import concurrent.futures
import glob
import hashlib
import importlib.util
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
FEATURES = ["-mcpu=mvp", "-mbulk-memory", "-msign-ext", "-mmutable-globals", "-mnontrapping-fptoint"]
APP_NAME = re.compile(r"^[a-z0-9][a-z0-9-]{0,30}$")
LIST_MAX, ENTRY_MAX = 16, 31   # a manifest's requires or uses: entries, characters each
VALTYPES = {0x7F: "i", 0x7E: "I", 0x7D: "f", 0x7C: "F"}
# The callbacks the gadget calls, as it checks them before running an app (muse_apps.c's callback_is):
# i32 parameters, no results. _initialize is a reactor's, run before on_start.
CALLBACKS = {"_initialize": "", "on_start": "", "on_frame": "i", "on_event": "iii", "on_stop": "i"}
# What WAMR would run itself while instantiating, before the gadget's instruction limit applies
# (muse_apps.c's runs_itself): the gadget refuses an app with one.
RUNS_ITSELF = ("__post_instantiate", "__wasm_call_ctors")
LVGL_URL = "https://raw.githubusercontent.com/lvgl/lvgl/v%s/%s"   # a release's file


# ---- The module ----

def leb(b, i):
    result = shift = 0
    while True:
        byte = b[i]
        i += 1
        result |= (byte & 0x7F) << shift
        shift += 7
        if not byte & 0x80:
            return result, i


def name_at(b, i):
    n, i = leb(b, i)
    return b[i:i + n].decode("utf-8", "replace"), i + n


def limits_at(b, i):
    flags, i = leb(b, i)
    _, i = leb(b, i)
    if flags & 1:
        _, i = leb(b, i)
    return i


def read_module(data):
    """Imports as (module, name, kind, params, results); exports as {name: (params, results)}, None for
    one that isn't a function; custom sections; whether it has a start function."""
    if data[:8] != b"\0asm\x01\0\0\0":
        raise ValueError("not a WebAssembly module")
    types, imports, exports, customs = [], [], {}, {}
    funcs, start = [], False   # each function's type, imported ones first, as export indices count them
    i = 8
    while i < len(data):
        sid = data[i]
        size, j = leb(data, i + 1)
        end = j + size
        if sid == 0:
            name, k = name_at(data, j)
            customs[name] = data[k:end]
        elif sid == 1:
            count, k = leb(data, j)
            for _ in range(count):
                k += 1                                   # 0x60: a function type
                n, k = leb(data, k)
                params = "".join(VALTYPES.get(data[k + x], "?") for x in range(n))
                k += n
                n, k = leb(data, k)
                results = "".join(VALTYPES.get(data[k + x], "?") for x in range(n))
                types.append((params, results))
                k += n
        elif sid == 2:
            count, k = leb(data, j)
            for _ in range(count):
                mod, k = name_at(data, k)
                name, k = name_at(data, k)
                kind = data[k]
                k += 1
                params = results = ""
                if kind == 0:                            # function: its type
                    t, k = leb(data, k)
                    params, results = types[t]
                    funcs.append(types[t])
                elif kind == 1:                          # table: element type, limits
                    k = limits_at(data, k + 1)
                elif kind == 2:                          # memory: limits
                    k = limits_at(data, k)
                else:                                    # global: type, mutability
                    k += 2
                imports.append((mod, name, kind, params, results))
        elif sid == 3:
            count, k = leb(data, j)
            for _ in range(count):
                t, k = leb(data, k)
                funcs.append(types[t])
        elif sid == 7:
            count, k = leb(data, j)
            for _ in range(count):
                name, k = name_at(data, k)
                kind = data[k]
                index, k = leb(data, k + 1)
                exports[name] = funcs[index] if kind == 0 else None
        elif sid == 8:
            start = True
        i = end
    return imports, exports, customs, start


# ---- The API ----

def wamr_to_wasm(sig):
    """A WAMR signature, "(ii$*~)i", as wasm types: ("iiiii", "i")."""
    params, result = sig[1:].split(")")
    return params.replace("*~", "ii").replace("$", "i").replace("*", "i"), result


def check_lvgl(path, lvgl):
    """lvgl.capabilities.json can come from the gadget: its release, header paths and names become
    cache paths, URLs and C, so each must be what an LVGL release has."""
    bad = None if re.fullmatch(r"\d+\.\d+\.\d+", str(lvgl.get("lvgl"))) else "LVGL release %r" % lvgl.get("lvgl")
    for name, sig in lvgl.get("functions", {}).items():
        if not (re.fullmatch(r"(lv|gadget)_\w+", name) and re.fullmatch(r"\([iIfF*~$]*\)[iIfF]?", str(sig))):
            bad = bad or "function %r" % name
    for header, digest in lvgl.get("headers", {}).items():
        if not (re.fullmatch(r"[\w.-]+(/[\w.-]+)*", header) and ".." not in header.split("/")
                and re.fullmatch(r"[0-9a-f]{16,64}", str(digest))):
            bad = bad or "header %r" % header
    if bad:
        sys.exit("%s names a %s that isn't LVGL's: fetch it from the gadget again" % (path, bad))


class Api:
    def __init__(self, capabilities_file=None):
        self.version, self.functions, self.perms, self.module_bytes = None, {}, {}, 256 * 1024
        self.source = None
        self.lvgl, self.lvgl_version, self.lvgl_headers, self.lvgl_files = {}, None, {}, {}
        for path in (os.path.join(HERE, "lvgl.capabilities.json"), os.path.join(HERE, "api", "lvgl.capabilities.json")):
            if os.path.exists(path):
                lvgl = json.load(open(path, encoding="utf-8"))
                self.lvgl_version, self.lvgl_headers = lvgl["lvgl"], lvgl.get("headers", {})
                self.lvgl = {n: wamr_to_wasm(sig) for n, sig in lvgl["functions"].items()}
                self.lvgl_files = lvgl.get("files", {})   # the gadget's copy (app.api) carries the app's side
                check_lvgl(path, lvgl)
                break
        header = os.path.join(HERE, "gadget.h")
        text = open(header, encoding="utf-8").read() if os.path.exists(header) else ""
        # Which calls need which permission: gadget.h's comments say.
        for comment, name in re.findall(r"/\*((?:(?!\*/).)*)\*/\s*GADGET_IMPORT\((\w+)\)", text, re.S):
            m = re.search(r"Needs the (\S+) permission", " ".join(comment.replace("*", " ").split()))
            if m:
                self.perms[name] = m.group(1)
        found = [capabilities_file] if capabilities_file else [os.path.join(HERE, "api.capabilities.json"),
                                               os.path.join(HERE, "api", "api.capabilities.json")]
        for path in found:
            if path and os.path.exists(path):
                capabilities = json.load(open(path, encoding="utf-8"))
                self.version = capabilities["api"]
                self.functions = {n: wamr_to_wasm(s) for n, s in capabilities["functions"].items()}
                self.module_bytes = capabilities.get("limits", {}).get("module_bytes", self.module_bytes)
                rel = os.path.relpath(path)
                self.source = os.path.abspath(path) if rel.startswith("..") else rel
                return
            if capabilities_file:
                sys.exit("No %s" % capabilities_file)
        if not text:
            sys.exit("No gadget.h next to build.py, and no api.capabilities.json: save gadget.h there.")
        major = re.search(r"#define GADGET_API_MAJOR (\d+)", text)
        minor = re.search(r"#define GADGET_API_MINOR (\d+)", text)
        if not (major and minor):
            sys.exit("gadget.h next to build.py isn't an apps API 1.x header")
        self.version = "%s.%s" % (major.group(1), minor.group(1))
        for ret, name, params in re.findall(r"GADGET_IMPORT\(\w+\)\s+(\w+)\s+(\w+)\(([^)]*)\);", text):
            args = [] if params.strip() == "void" else params.split(",")
            wasm = "".join("I" if a.split()[0] in ("int64_t", "uint64_t") else
                           "f" if a.split()[0] == "float" else "i" for a in args)
            self.functions[name] = (wasm, "" if ret == "void" else "I" if ret == "int64_t" else "i")
        self.source = "gadget.h"


# ---- LVGL ----

def uses_lvgl(sources, cc=None):
    """Whether the app includes lvgl.h: from its sources, or the app's own headers they include. With a
    compiler, as its preprocessor sees them (an include under #if 0 isn't one); else by reading them."""
    if cc:
        # As the build compiles it, with an lvgl.h there to find (__has_include, say).
        stub = tempfile.mkdtemp(prefix="gadget-lvgl-probe-")
        atexit.register(shutil.rmtree, stub, True)
        os.makedirs(os.path.join(stub, "lvgl"))
        for name in ("lvgl.h", os.path.join("lvgl", "lvgl.h")):
            open(os.path.join(stub, name), "w").close()
        found = False
        for src in sources:
            deps = subprocess.run([*cc, "-O2", *FEATURES, "-DLV_CONF_INCLUDE_SIMPLE", "-I", HERE, "-I", stub, "-M", "-MG",
                                   src], capture_output=True, text=True)
            if deps.returncode:
                return uses_lvgl(sources)   # the compiler says why when it builds
            found |= "lvgl.h" in (os.path.basename(d) for d in deps.stdout.replace("\\\n", " ").split())
        return found
    seen, todo = set(), [os.path.abspath(src) for src in sources]
    while todo:
        path = todo.pop()
        if path in seen or not os.path.isfile(path):
            continue
        seen.add(path)
        with open(path, encoding="utf-8", errors="replace") as f:
            text = f.read()
        if re.search(r'#\s*include\s*[<"]lvgl\.h[>"]', text):
            return True
        todo += [os.path.join(os.path.dirname(path), name) for name in re.findall(r'#\s*include\s*"([^"]+)"', text)]
    return False


def lvgl_headers(api, given):
    """A folder holding lvgl/, an LVGL tree at the gadget's release (its lvgl.h and include/)."""
    if given:
        given = os.path.abspath(given)
        if not os.path.exists(os.path.join(given, "lvgl.h")):
            sys.exit("%s isn't an LVGL checkout (no lvgl.h)" % given)
        if os.path.basename(given) == "lvgl":
            return os.path.dirname(given)
        link = tempfile.mkdtemp(prefix="gadget-lvgl-")   # the app includes "lvgl/lvgl.h"
        os.symlink(given, os.path.join(link, "lvgl"))
        atexit.register(shutil.rmtree, link, True)
        return link
    version = api.lvgl_version
    if not api.lvgl_headers:
        sys.exit("lvgl.capabilities.json lists no LVGL headers: fetch it from the gadget again, or pass --lvgl DIR")
    # Published whole, by one rename, under the headers' own digest: one that is there is complete and
    # these headers (an older build.py's "lvgl-<version>" might be neither, and isn't used).
    digest = hashlib.sha256(json.dumps(api.lvgl_headers, sort_keys=True).encode()).hexdigest()[:16]
    cache = os.path.join(os.path.expanduser("~"), ".cache", "muse-gadget-sdk", "lvgl-headers-%s-%s" % (version, digest))
    if os.path.isdir(cache):
        return cache
    # Just the public headers (about 1.3 MB), each checked against lvgl.capabilities.json.
    print("Fetching LVGL %s's headers (once) ..." % version, file=sys.stderr)

    def fetch(item):
        path, want = item   # the whole SHA-256, or (from the gadget) its first 16 digits
        data = urllib.request.urlopen(LVGL_URL % (version, path), timeout=60).read()
        if not hashlib.sha256(data).hexdigest().startswith(want):
            raise OSError("%s isn't LVGL %s's" % (path, version))
        return path, data

    # Each build fetches into its own folder and publishes it whole, so builds at once never
    # see (or delete) each other's half.
    os.makedirs(os.path.dirname(cache), exist_ok=True)
    staging = tempfile.mkdtemp(prefix="lvgl-%s." % version, suffix=".part", dir=os.path.dirname(cache))
    atexit.register(shutil.rmtree, staging, True)   # gone however the build ends, published or not
    try:
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            for path, data in pool.map(fetch, sorted(api.lvgl_headers.items())):
                dest = os.path.join(staging, "lvgl", *path.split("/"))
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                with open(dest, "wb") as f:
                    f.write(data)
    except OSError as e:
        sys.exit("Couldn't fetch LVGL %s's headers (%s): pass --lvgl DIR, an LVGL checkout at v%s"
                 % (version, e, version))
    try:
        os.rename(staging, cache)
    except OSError:   # another build published it first
        shutil.rmtree(staging, ignore_errors=True)
        if not os.path.isdir(cache):
            sys.exit("Couldn't publish LVGL %s's headers in %s" % (version, cache))
    return cache


def lvgl_app(api):
    """The app's side of LVGL: lv_conf.h, lvgl.h, gadget_lvgl.c and gadget_lvgl_support.c (the SDK's
    lvgl_app/, or the copy lvgl.capabilities.json carries when it came from the gadget), and
    gadget_lvgl_imports.h, which declares the functions the gadget serves again as imports."""
    folder = os.path.join(HERE, "lvgl_app")
    if not os.path.exists(os.path.join(folder, "lv_conf.h")):
        if not api.lvgl_files:
            sys.exit("No lvgl_app/ beside build.py, and lvgl.capabilities.json has no files: fetch it from the "
                     "gadget again (app.api with \"file\": \"lvgl.capabilities.json\")")
        for name in api.lvgl_files:
            if os.path.basename(name) != name or name in ("", ".", ".."):
                sys.exit("lvgl.capabilities.json names a file outside its folder: %s" % name)
        blob = json.dumps(api.lvgl_files, sort_keys=True).encode()
        # Written in a folder of this build's own and published whole, as LVGL's headers are (an older
        # build.py's "lvgl-app-<digest>" might be half-written, and isn't used).
        folder = os.path.join(os.path.expanduser("~"), ".cache", "muse-gadget-sdk",
                              "lvgl-kit-" + hashlib.sha256(blob).hexdigest()[:16])
        if not os.path.isdir(folder):
            os.makedirs(os.path.dirname(folder), exist_ok=True)
            staging = tempfile.mkdtemp(prefix=os.path.basename(folder) + ".", suffix=".part",
                                       dir=os.path.dirname(folder))
            atexit.register(shutil.rmtree, staging, True)
            for name, text in api.lvgl_files.items():
                with open(os.path.join(staging, name), "w", encoding="utf-8") as f:
                    f.write(text)
            try:
                os.rename(staging, folder)
            except OSError:   # another build published it first
                shutil.rmtree(staging, ignore_errors=True)
                if not os.path.isdir(folder):
                    sys.exit("Couldn't publish LVGL's app files in %s" % folder)
    imports = tempfile.mkdtemp(prefix="gadget-lvgl-imports-")
    atexit.register(shutil.rmtree, imports, True)
    lines = ["/* Generated by build.py: the LVGL %s functions the gadget serves, declared again as imports" %
             api.lvgl_version, " * from its \"lvgl\" module. */",
             "#define GADGET_LVGL_IMPORT(name) __attribute__((import_module(\"lvgl\"), import_name(#name)))"]
    lines += ["GADGET_LVGL_IMPORT(%s) __typeof__(%s) %s;" % (n, n, n) for n in sorted(api.lvgl) if n.startswith("lv_")]
    with open(os.path.join(imports, "gadget_lvgl_imports.h"), "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    return folder, imports


def lvgl_hint(stderr, api):
    """What a missing lvgl.h, or the linker's undefined LVGL symbols, mean."""
    if re.search(r"lvgl\.h['\"]? file not found|lvgl\.h: No such file", stderr) and not api.lvgl:
        print("  The app includes lvgl.h, but there's no lvgl.capabilities.json beside build.py: fetch it from "
              "the gadget (app.api with \"file\": \"lvgl.capabilities.json\")", file=sys.stderr)
    missing = sorted(set(re.findall(r"undefined symbol: (lv_\w+)", stderr)))
    if missing:
        print("  %s: not among the LVGL %s functions this gadget serves (LVGL.md says what's served)."
              % (", ".join(missing), api.lvgl_version), file=sys.stderr)


# ---- Building ----

def compiler():
    """The command that compiles for wasm32-wasi, and its name."""
    for d in (os.environ.get("WASI_SDK"), os.path.expanduser("~/wasi-sdk"), "/opt/wasi-sdk"):
        if d and os.path.exists(os.path.join(d, "bin", "clang")):
            return [os.path.join(d, "bin", "clang"), "--target=wasm32-wasip1",
                    "--sysroot=" + os.path.join(d, "share", "wasi-sysroot")], "wasi-sdk"
    if importlib.util.find_spec("ziglang"):
        return [sys.executable, "-m", "ziglang", "cc", "-target", "wasm32-wasi"], "zig"
    sys.exit("No compiler: pip install ziglang==0.17.1 (into the Python that runs this script; with the SDK's\n"
             "zig.txt: pip install --require-hashes -r zig.txt), or unpack wasi-sdk\n"
             "(https://github.com/WebAssembly/wasi-sdk/releases) and set WASI_SDK to it.")


def check(path, api):
    """What the gadget would refuse (errors) and what's likely a mistake (warnings)."""
    data = open(path, "rb").read()
    errors, warnings = [], []
    try:
        imports, exports, customs, start = read_module(data)
    except (ValueError, IndexError) as e:
        return ["%s isn't a module the gadget can read: %s" % (path, e)], []
    if len(data) > api.module_bytes:
        errors.append("%d bytes: the gadget takes up to %d" % (len(data), api.module_bytes))
    foreign = ["%s.%s" % (m, n) for m, n, _, _, _ in imports if m not in ("gadget", "lvgl")]
    if foreign:
        errors.append("imports %s, which gadgets don't offer: printf, snprintf, time and other libc calls that\n"
                      "  need WASI pull these in. Use only gadget.h, lvgl.h and pure libc functions." % ", ".join(foreign))
    for mod, name, kind, params, results in imports:
        if mod != "lvgl":
            continue
        if kind != 0 or name not in api.lvgl:
            errors.append("imports lvgl.%s, which the gadget's LVGL %s doesn't serve" % (name, api.lvgl_version))
        elif (params, results) != api.lvgl[name]:
            errors.append("calls %s as (%s)%s, but the gadget's is (%s)%s: include lvgl.h from this SDK"
                          % (name, params, results, *api.lvgl[name]))
    called = []
    for mod, name, kind, params, results in imports:
        if mod != "gadget":
            continue
        if kind != 0:
            errors.append("imports gadget.%s, which isn't a function" % name)
        elif name not in api.functions:
            errors.append("calls %s, which API %s doesn't have (%s)" % (name, api.version, api.source))
        elif (params, results) != api.functions[name]:
            want = api.functions[name]
            errors.append("calls %s as (%s)%s, but the API's is (%s)%s: declare it as gadget.h does"
                          % (name, params, results, want[0], want[1]))
        else:
            called.append(name)
    if exports.get("on_start") is None:
        errors.append("exports no on_start: GADGET_EXPORT(on_start) void on_start(void) { ... }")
    for name, want in CALLBACKS.items():
        got = exports.get(name)
        if got is not None and got != (want, ""):
            errors.append("exports %s as (%s)%s, but the gadget calls it as void %s(%s): declare it as gadget.h does"
                          % (name, got[0], got[1], name, ", ".join(["int32_t"] * len(want)) or "void"))
    itself = (["a start function"] if start else []) + [n for n in RUNS_ITSELF if n in exports]
    if itself:
        errors.append("has %s, which would run before the gadget's instruction limit: build it as a reactor, "
                      "as build.py does" % " and ".join(itself))

    raw = customs.get("gadget.manifest")
    if raw is None:
        warnings.append('no manifest, so the app gets no permissions and no devices: add\n'
                        '  GADGET_MANIFEST("{\\"api\\":\\"%s\\",\\"name\\":\\"my-app\\"}");' % api.version)
        return errors, warnings
    try:
        manifest = json.loads(raw.rstrip(b"\0").decode("utf-8"))
    except (UnicodeDecodeError, ValueError) as e:
        return errors + ["the manifest isn't JSON (%s): %r" % (e, raw[:80])], warnings
    if not isinstance(manifest, dict):
        return errors + ["the manifest isn't a JSON object"], warnings
    m = re.match(r"^(\d+)\.(\d+)$", str(manifest.get("api", "")))
    major, minor = (int(x) for x in api.version.split("."))
    if not isinstance(manifest.get("api"), str) or not m:
        errors.append('the manifest\'s api must be a version string: "%s"' % api.version)
    elif int(m.group(1)) != major or int(m.group(2)) > minor:
        errors.append("the manifest asks for API %s; this is %s" % (manifest["api"], api.version))
    name = manifest.get("name")
    if not isinstance(name, str) or not APP_NAME.match(name):
        errors.append("the manifest's name must be the app's folder name: a-z, 0-9 and '-', up to 31 characters")
    if "title" in manifest and not isinstance(manifest["title"], str):
        errors.append("the manifest's title must be a string")
    lists = {}
    for key in ("requires", "uses"):
        items = manifest.get(key, [])
        if not (isinstance(items, list) and len(items) <= LIST_MAX and
                all(isinstance(x, str) and 0 < len(x) <= ENTRY_MAX for x in items)):
            errors.append("the manifest's %s must be a list of up to %d names of up to %d characters"
                          % (key, LIST_MAX, ENTRY_MAX))
            items = []
        lists[key] = items
    for fn in called:
        perm = api.perms.get(fn)
        if perm and perm not in lists["uses"]:
            warnings.append('calls %s, which needs %s: add "%s" to the manifest\'s uses, or the gadget answers '
                            "ERR_DENIED" % (fn, perm, perm))
    folder = os.path.basename(os.path.dirname(os.path.abspath(path)))
    if os.path.basename(path) == "app.wasm" and isinstance(name, str) and folder != name:
        warnings.append("the manifest's name is %s, but the app's folder is %s: make them the same" % (name, folder))
    return errors, warnings


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("sources", nargs="+", help="an app's folder, or its .c files")
    ap.add_argument("-o", "--output", help="default: app.wasm in the app's folder, else NAME.wasm here")
    ap.add_argument("--stack", type=int, default=8192, help="the app's own stack in its memory, bytes")
    ap.add_argument("--capabilities", help="the API to check against: api.capabilities.json, from app.api or the gadget SDK")
    ap.add_argument("--lvgl", help="an LVGL checkout at the release the gadget runs (default: $GADGET_LVGL, or fetched); "
                                   "builds the app with LVGL even if build.py doesn't see it include lvgl.h")
    args = ap.parse_args()
    sources, out = args.sources, args.output
    if len(sources) == 1 and os.path.isdir(sources[0]):
        folder = sources[0]
        sources = sorted(glob.glob(os.path.join(folder, "*.c")))
        if not sources:
            sys.exit("No .c files in %s" % folder)
        out = out or os.path.join(folder, "app.wasm")
    out = out or os.path.splitext(os.path.basename(sources[0]))[0] + ".wasm"
    api = Api(args.capabilities)
    cc, name = compiler()
    lvgl = []
    given = args.lvgl or os.environ.get("GADGET_LVGL")
    wants = args.lvgl or uses_lvgl(sources, cc)   # --lvgl: the app uses LVGL, however it includes it
    if wants and not api.lvgl:
        if args.lvgl:
            sys.exit("--lvgl, but there's no lvgl.capabilities.json beside build.py")
        wants = False   # seen where the preprocessor may drop it: the compiler says if it's needed
    if wants:
        root = lvgl_headers(api, given)
        app_side, imports = lvgl_app(api)
        # LVGL's own idiom, (lv_anim_exec_xcb_t)lv_obj_set_style_opa, works on the gadget: LVGL's
        # functions as an exec_cb run there, the missing selector 0.
        lvgl = ["-DLV_CONF_INCLUDE_SIMPLE", "-I", imports, "-I", app_side, "-isystem", root,
                "-Wno-unknown-warning-option", "-Wno-cast-function-type-mismatch", "-Wno-cast-function-type"]
        sources = [*sources, os.path.join(app_side, "gadget_lvgl.c"), os.path.join(app_side, "gadget_lvgl_support.c")]
    cmd = [*cc, "-mexec-model=reactor", "-O2", *FEATURES, "-I", HERE, "-Wall", "-Wextra", *lvgl,
           "-Wl,--no-entry", "-Wl,--gc-sections", "-Wl,--strip-debug", "-Wl,-z,stack-size=%d" % args.stack,
           *sources, "-o", out]
    built = subprocess.run(cmd, stderr=subprocess.PIPE, text=True)
    sys.stderr.write(built.stderr)
    if built.returncode:
        lvgl_hint(built.stderr, api)
        return 1
    errors, warnings = check(out, api)
    for w in warnings:
        print("%s: warning: %s" % (out, w), file=sys.stderr)
    if errors:
        os.remove(out)
        for e in errors:
            print("%s: %s" % (out, e), file=sys.stderr)
        print("%s: removed: the gadget would refuse it" % out, file=sys.stderr)
        return 1
    with open(out, "rb") as f:
        digest = hashlib.sha256(f.read()).hexdigest()  # app.install's sha256, if you want the gadget to check it
    lvgl_note = "; LVGL %s" % api.lvgl_version if lvgl else ""
    print("%s: %d bytes (%s; API %s from %s%s), sha256 %s" % (out, os.path.getsize(out), name, api.version, api.source,
                                                             lvgl_note, digest))
    return 0


if __name__ == "__main__":
    sys.exit(main())
