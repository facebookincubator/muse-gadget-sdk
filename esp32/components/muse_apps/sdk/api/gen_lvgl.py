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

"""LVGL's own API for apps: the functions the gadget serves from its "lvgl" module.

From esp32/:

    python3 components/muse_apps/sdk/api/gen_lvgl.py [--lvgl DIR] [--check] [--why NAME]

It reads LVGL's public headers (DIR: an LVGL checkout at the release the
firmware pins; default $GADGET_LVGL, else a configured Muse build's
managed_components/lvgl__lvgl) through Zig's or wasi-sdk's clang, as an app
sees them with sdk/lvgl_app/lv_conf.h. Of the functions sdk/api/lvgl.allow.txt
allows, it takes those it can marshal and generates:

- muse_apps_lvgl_table.h: the firmware's table (one generic import, see
  muse_apps_lvgl.c): each function's address, how to convert its arguments
  and result, and the widget class it needs; converters for the structures
  apps pass in their memory; and the public headers, for app.api.
- sdk/lvgl_app/gadget_lvgl.c: stand-ins for the gadget's fonts and the text
  getters, built into apps.
- sdk/api/lvgl.capabilities.json: the functions and their WAMR signatures,
  from which build.py declares an app's imports and checks them, and the
  public headers (with their SHA-256) it fetches to compile apps. The gadget
  serves the same through app.api, with lvgl_app/'s files.

--check fails if any of them is stale. --why NAME says why a function is or
isn't served.
"""
import argparse
import fnmatch
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SDK = os.path.dirname(HERE)
APPS = os.path.dirname(SDK)
PIN = os.path.join(os.path.dirname(APPS), "muse", "idf_component.yml")
ESP32 = os.path.dirname(os.path.dirname(APPS))
ALLOW = os.path.join(HERE, "lvgl.allow.txt")
OUT_TABLE = os.path.join(APPS, "muse_apps_lvgl_table.h")
OUT_FONTS = os.path.join(SDK, "lvgl_app", "gadget_lvgl.c")
OUT_CAPS = os.path.join(HERE, "lvgl.capabilities.json")
LICENSE = """Copyright (c) Meta Platforms, Inc. and affiliates.

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License."""

# __builtin_classify_type's classes.
CLASS_NAMES = {1: "int", 2: "int", 3: "enum", 4: "bool", 5: "pointer", 8: "float", 12: "struct", 13: "union"}


# ---- extract ----

def wasm_cc():
    sys.path.insert(0, SDK)
    import build                                           # noqa: E402  (the SDK's own: its compiler search)
    return build.compiler()[0]


def lvgl_version(lvgl):
    path = os.path.join(lvgl, "include", "lvgl", "lv_version.h")   # 9.6's public headers
    text = open(path if os.path.exists(path) else os.path.join(lvgl, "lv_version.h"), encoding="utf-8").read()
    parts = [re.search(r"#define LVGL_VERSION_%s (\d+)" % k, text).group(1) for k in ("MAJOR", "MINOR", "PATCH")]
    return ".".join(parts)


def compile_probe(cc, include, source, flags=()):
    """Compiles source for wasm32 with the app's LVGL setup; its assembly."""
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "probe.c")
        open(src, "w", encoding="utf-8").write(source)
        out = os.path.join(d, "probe.s")
        r = subprocess.run([*cc, "-S", "-O0", "-DLV_CONF_INCLUDE_SIMPLE", *include, *flags, src, "-o", out],
                           capture_output=True, text=True)
        if r.returncode:
            sys.exit("probe didn't compile:\n" + r.stderr[-4000:])
        return open(out, encoding="utf-8").read()


def probe_values(asm, label):
    """The .int32 values after label: in compile_probe's assembly."""
    m = re.search(r"^%s:\n((?:\s+\.int32\s+-?\d+[^\n]*\n)+)" % re.escape(label), asm, re.M)
    if not m:
        sys.exit("no %s in the probe's assembly" % label)
    return [int(x) for x in re.findall(r"\.int32\s+(-?\d+)", m.group(1))]


def record_layouts(clang, cc, include, root, structs):
    """wasm32's layout of each structure in structs, field by field: clang's record
    layout dump, then a probe for the leaves' sizes and signedness."""
    with tempfile.TemporaryDirectory() as d:
        src = os.path.join(d, "layouts.c")
        open(src, "w", encoding="utf-8").write('#include "lvgl/lvgl.h"\n' + "".join(
            "struct muse_probe_%s { %s v; } muse_probe_v_%s;\n" % (n, n, n) for n in structs))
        r = subprocess.run([*cc, "-E", "-DLV_CONF_INCLUDE_SIMPLE", *include, src, "-o", os.path.join(d, "layouts.i")],
                           capture_output=True, text=True)
        if r.returncode:
            sys.exit("LVGL's headers didn't compile:\n" + r.stderr[-4000:])
        r = subprocess.run([*clang, "-fsyntax-only", "-Xclang", "-fdump-record-layouts-complete",
                            os.path.join(d, "layouts.i")], capture_output=True, text=True)
        if r.returncode:
            sys.exit("LVGL's headers didn't compile:\n" + r.stderr[-4000:])
        lines = r.stdout.split("\n")
    out = {}
    for name in structs:
        start = next((i for i, l in enumerate(lines) if re.match(r"\s*0 \| struct muse_probe_%s$" % re.escape(name), l)),
                     None)
        if start is None:
            sys.exit("clang dumped no layout for %s" % name)
        rows, size = [], None
        for l in lines[start + 2:]:   # past the probe and its one member
            m = re.match(r"\s*\| \[sizeof=(\d+)", l)
            if m:
                size = int(m.group(1))
                break
            m = re.match(r"\s*(\d+)(?::(\d+)-(\d+))? \| (\s*)(.*\S)\s*$", l)
            if m:
                rows.append((int(m.group(1)), m.group(2) and int(m.group(2)), m.group(3) and int(m.group(3)),
                             len(m.group(4)) // 2 - 2, m.group(5)))
        fields, path, i = [], [], 0
        while i < len(rows):
            off, lo, hi, depth, text = rows[i]
            while path and path[-1][0] >= depth:
                path.pop()
            typ, member = text.rsplit(" ", 1)
            full = ".".join([p for _, p in path] + [member])
            kids = i + 1 < len(rows) and rows[i + 1][3] > depth
            if "*" in typ:
                fields.append({"path": full, "off": off, "kind": "ptr", "type": typ})
            elif typ.startswith("union ") or "[" in typ:   # copied whole: unions and arrays of numbers
                fields.append({"path": full, "off": off, "kind": "blob", "type": typ})
                i += 1
                while i < len(rows) and rows[i][3] > depth:
                    i += 1
                continue
            elif kids:
                path.append((depth, member))
            else:
                fields.append({"path": full, "off": off, "kind": "scalar", "type": typ, "lo": lo, "hi": hi})
            i += 1
        out[name] = {"size": size, "fields": fields}
    # The leaves' sizes (but bitfields') and whether each scalar is signed.
    probe, keys = ['#include "lvgl/lvgl.h"'], []
    for name, rec in out.items():
        for f in rec["fields"]:
            if f["kind"] == "blob" or (f["kind"] == "scalar" and f["lo"] is None):
                keys.append((f, "size"))
                probe.append("const int q%d[] = {1000 + (int)sizeof(((%s *)0)->%s)};" % (len(keys), name, f["path"]))
            if f["kind"] == "scalar":
                keys.append((f, "signed"))
                probe.append("const int q%d[] = {1000 + (((%s)-1) < (%s)0)};" % (len(keys), f["type"], f["type"]))
    asm = compile_probe(cc, include, "\n".join(probe) + "\n", ["-w"])
    for k, (f, what) in enumerate(keys, 1):
        v = probe_values(asm, "q%d" % k)[0] - 1000
        f[what] = bool(v) if what == "signed" else v
    return out


def extract(lvgl, structs=()):
    lvgl = os.path.abspath(lvgl)
    version = lvgl_version(lvgl)
    root = os.path.dirname(lvgl)
    staged = None
    if os.path.basename(lvgl) != "lvgl":
        # The app includes "lvgl/lvgl.h": put the checkout on the path under that name.
        staged = tempfile.mkdtemp()
        os.symlink(lvgl, os.path.join(staged, "lvgl"))
        root = staged
    cc = wasm_cc()
    include = ["-I", os.path.join(SDK, "lvgl_app"), "-I", root]
    with tempfile.TemporaryDirectory() as d:
        # Preprocessed by the app's compiler, then dumped by its clang (zig cc
        # won't run clang without an output).
        src = os.path.join(d, "all.c")
        open(src, "w", encoding="utf-8").write('#include "lvgl/lvgl.h"\n')
        r = subprocess.run([*cc, "-E", "-DLV_CONF_INCLUDE_SIMPLE", *include, src, "-o", os.path.join(d, "all.i")],
                           capture_output=True, text=True)
        if r.returncode:
            sys.exit("LVGL's headers didn't compile:\n" + r.stderr[-4000:])
        clang = ([sys.executable, "-m", "ziglang", "clang", "-target", "wasm32-wasip1"] if "ziglang" in cc
                 else [cc[0], "--target=wasm32-wasip1"])
        r = subprocess.run([*clang, "-fsyntax-only", "-Xclang", "-ast-dump=json", os.path.join(d, "all.i")],
                           capture_output=True)
        if r.returncode:
            sys.exit("LVGL's headers didn't compile:\n" + r.stderr.decode()[-4000:])
        ast = json.loads(r.stdout)
    functions, inline = [], set()
    real = os.path.realpath(lvgl)
    # The dump names a file only where it changes from the last location it
    # printed (a node's loc, then its range, then its children's).
    state = {"file": None}

    def see(loc):
        for part in (loc, loc.get("spellingLoc", {}), loc.get("expansionLoc", {})):
            if "presumedFile" in part:   # line markers: the header the preprocessed code came from
                state["file"] = part["presumedFile"]
            elif "file" in part:
                state["file"] = part["file"]

    def walk(node):
        see(node.get("loc", {}))
        here = state["file"]
        rng = node.get("range", {})
        see(rng.get("begin", {}))
        see(rng.get("end", {}))
        for child in node.get("inner", []):
            walk(child)
        return here

    for node in ast.get("inner", []):
        file = walk(node)
        if node.get("kind") != "FunctionDecl" or not node.get("name", "").startswith("lv_"):
            continue
        path = os.path.realpath(file or "")
        if not path.startswith(real + os.sep):
            continue
        name = node["name"]
        if node.get("storageClass") == "static" or node.get("inline"):
            inline.add(name)
            continue
        params = [[p.get("name", "arg%d" % i), p["type"]["qualType"]]
                  for i, p in enumerate(x for x in node.get("inner", []) if x.get("kind") == "ParmVarDecl")]
        ftype = node["type"]["qualType"]
        ret = ftype[:ftype.index("(")].strip() if "(" in ftype and not ftype.startswith("(") else None
        functions.append({"name": name, "ret": ret, "params": params, "file": os.path.relpath(path, real),
                          "variadic": bool(node.get("variadic"))})
    functions = [f for f in functions if f["name"] not in inline]
    seen = {}
    for f in functions:
        if f["name"] not in seen:
            seen[f["name"]] = f
    functions = sorted(seen.values(), key=lambda f: f["name"])

    # The types they use: size and class, then signedness for the integers,
    # and the size of what each pointer points to.
    def bare(t):
        return re.sub(r"\bconst\b|\bvolatile\b", "", t).strip()

    types = set()
    for f in functions:
        for t in [f["ret"]] + [p[1] for p in f["params"]]:
            if t and t != "void" and "(" not in t:
                types.add(t)
                if t.endswith("*"):
                    types.add(bare(t[:-1]))
    types.discard("void")
    types.discard("")
    names = sorted(t for t in types if not t.endswith("*") and "[" not in t)
    usable = []
    for t in names:   # some (incomplete structs) have no size
        asm = None
        try:
            asm = compile_probe(cc, include, '#include "lvgl/lvgl.h"\nconst unsigned p[] = {sizeof(%s), '
                                '__builtin_classify_type((%s){0})};\n' % (t, t), ["-w"])
        except SystemExit:
            pass
        if asm:
            usable.append(t)
    probe = '#include "lvgl/lvgl.h"\n' + "".join(
        "const int p%d[] = {sizeof(%s), __builtin_classify_type((%s){0})};\n" % (i, t, t) for i, t in enumerate(usable))
    asm = compile_probe(cc, include, probe, ["-w"])
    info = {}
    for i, t in enumerate(usable):
        size, cls = probe_values(asm, "p%d" % i)
        info[t] = {"size": size, "class": CLASS_NAMES.get(cls, "other%d" % cls)}
    ints = [t for t in usable if info[t]["class"] in ("int", "enum", "bool")]
    asm = compile_probe(cc, include, '#include "lvgl/lvgl.h"\n' + "".join(
        "const int s%d[] = {1000 + (((%s)0 - 1) < (%s)0)};\n" % (i, t, t) for i, t in enumerate(ints)), ["-w"])
    for i, t in enumerate(ints):
        info[t]["signed"] = probe_values(asm, "s%d" % i)[0] == 1001   # offset: a zero would be .skip
    for t in names:
        if t not in info:
            info[t] = {"size": None, "class": "incomplete"}

    # The fonts the gadget has: their metrics, so apps' stand-ins measure as they do.
    conf = open(os.path.join(SDK, "lvgl_app", "lv_conf.h"), encoding="utf-8").read()
    fonts = {}
    for px in sorted(int(x) for x in re.findall(r"#define LV_FONT_MONTSERRAT_(\d+) 1", conf)):
        text = open(os.path.join(lvgl, "src", "font", "lv_font_montserrat_%d.c" % px), encoding="utf-8").read()
        metric = {k: int(re.search(r"\.%s = (-?\d+)" % k, text).group(1))
                  for k in ("line_height", "base_line", "underline_position", "underline_thickness")}
        fonts["lv_font_montserrat_%d" % px] = metric

    # The structures the gadget reads in app memory, field by field.
    layout = compile_probe(cc, include, '#include "lvgl/lvgl.h"\n#include <stddef.h>\nconst int l[] = {'
                           'sizeof(lv_font_t), offsetof(lv_font_t, line_height), offsetof(lv_font_t, dsc), '
                           'offsetof(lv_font_t, user_data), sizeof(lv_color_t), sizeof(lv_area_t), '
                           'sizeof(lv_point_t), sizeof(lv_style_t), sizeof(lv_style_value_t)};\n')
    keys = ["sizeof_lv_font_t", "offsetof_lv_font_t_line_height", "offsetof_lv_font_t_dsc",
            "offsetof_lv_font_t_user_data", "sizeof_lv_color_t", "sizeof_lv_area_t", "sizeof_lv_point_t",
            "sizeof_lv_style_t", "sizeof_lv_style_value_t"]
    layout = dict(zip(keys, probe_values(layout, "l")))
    clang = ([sys.executable, "-m", "ziglang", "clang", "-target", "wasm32-wasip1"] if "ziglang" in cc
             else [cc[0], "--target=wasm32-wasip1"])
    records = record_layouts(clang, cc, include, root, structs)
    if staged:
        os.unlink(os.path.join(staged, "lvgl"))
        os.rmdir(staged)
    # The headers an app compiles against, so build.py can fetch just them.
    headers = {}
    for path in ["lvgl.h"] + sorted(os.path.relpath(os.path.join(d, n), lvgl)
                                    for d, _, names in os.walk(os.path.join(lvgl, "include")) for n in names
                                    if n.endswith(".h")):
        headers[path.replace(os.sep, "/")] = hashlib.sha256(open(os.path.join(lvgl, path), "rb").read()).hexdigest()
    return {"lvgl": version, "layout": layout, "fonts": fonts, "headers": headers, "structs": records,
            "types": dict(sorted(info.items())), "functions": functions}


# ---- generate ----

OBJ = {"lv_obj_t *", "const lv_obj_t *"}
STR = {"const char *"}
STYLE = {"lv_style_t *", "const lv_style_t *"}
FONT = {"const lv_font_t *"}
# Plain structures: copied in and out of app memory, or passed by value.
POD = {"lv_area_t", "lv_point_t", "lv_point_precise_t", "lv_color_t", "lv_color32_t", "lv_color16_t", "lv_color_hsv_t"}
KINDS = ["INT", "OBJ", "OBJ_NULL", "STR", "STR_NULL", "STYLE", "STYLE_NULL", "FONT", "IN", "INOUT", "BYVAL", "TIMER",
         "ANIM", "BUF", "SERIES", "SERIES_NULL", "CURSOR", "ARR"]
TIMER = {"lv_timer_t *"}
ANIM = {"lv_anim_t *", "const lv_anim_t *"}
SERIES = {"lv_chart_series_t *", "const lv_chart_series_t *"}
CURSOR = {"lv_chart_cursor_t *"}
RETS = ["VOID", "INT", "OBJ", "FONT", "SRET", "SERIES"]
# Arguments by name, in lv_obj_* calls: positions within 4096 px, sizes 0..4096.
COORD_NAMES = {"x", "y", "x_ofs", "y_ofs", "ofs_x", "ofs_y", "dx", "dy"}
SIZE_NAMES = {"w", "h", "width", "height"}
# A style setter's value, by property: muse_apps_lvgl.c's clamp_value.
CLAMPS = ["NONE", "SHADOW", "OFFSET", "RADIUS", "SPACE", "INT16", "SCALE", "ANGLE", "COORD", "SIZE", "WIDTH"]
PROP_CLAMPS = {
    "SHADOW": ["shadow_width", "shadow_spread", "line_dash_width", "line_dash_gap"],
    "OFFSET": ["shadow_offset_x", "shadow_offset_y"],
    "RADIUS": ["radius"],
    "SPACE": ["text_line_space"],
    "INT16": ["margin_top", "margin_bottom", "margin_left", "margin_right", "margin_all", "margin_hor", "margin_ver",
              "text_letter_space", "length"],
    # Widths and pads LVGL sizes things and allocates from: never negative.
    "WIDTH": ["pad_all", "pad_hor", "pad_ver", "pad_top", "pad_bottom", "pad_left", "pad_right", "pad_row",
              "pad_column", "pad_gap", "pad_radial", "border_width", "outline_width", "outline_pad", "arc_width",
              "line_width"],
    "SCALE": ["transform_scale", "transform_scale_x", "transform_scale_y"],
    "ANGLE": ["transform_rotation", "transform_skew_x", "transform_skew_y"],
    "SIZE": ["width", "height", "min_width", "max_width", "min_height", "max_height", "transform_width",
             "transform_height"],
    "COORD": ["x", "y", "translate_x", "translate_y", "transform_pivot_x", "transform_pivot_y", "translate_radial"],
}
CALL_CLAMPS = {"lv_image_set_scale": "SCALE", "lv_image_set_scale_x": "SCALE", "lv_image_set_scale_y": "SCALE",
               "lv_image_set_rotation": "ANGLE"}


def bare(t):
    return re.sub(r"\s+", " ", re.sub(r"\bconst\b|\*", "", t)).strip()


def read_allow():
    allow = {"headers": {}, "deny": [], "special": {}, "nullable": set(), "range": [], "grow": set(), "notroot": [],
             "text": [], "pseudo": [], "app": set(), "structs": []}
    for n, line in enumerate(open(ALLOW, encoding="utf-8"), 1):
        words = line.split("#")[0].split()
        if not words:
            continue
        what, args = words[0], words[1:]
        if what == "header" and len(args) in (1, 2):
            allow["headers"][args[0]] = args[1] if len(args) == 2 else None
        elif what == "deny" and len(args) == 1:
            allow["deny"].append(args[0])
        elif what == "special" and len(args) == 2:
            allow["special"][args[0]] = args[1]
        elif what == "nullable" and len(args) == 2:
            allow["nullable"].add(tuple(args))
        elif what == "range" and len(args) == 4:
            allow["range"].append((args[0], args[1], int(args[2]), int(args[3])))
        elif what == "grow" and len(args) == 1:
            allow["grow"].add(args[0])
        elif what == "notroot" and len(args) == 1:
            allow["notroot"].append(args[0])
        elif what == "text" and len(args) == 1:
            allow["text"].append(args[0])
        elif what == "pseudo" and len(args) == 3:
            allow["pseudo"].append(tuple(args))
        elif what == "app" and len(args) == 1:
            allow["app"].add(args[0])
        elif what == "struct" and len(args) == 1:
            allow["structs"].append(args[0])
        else:
            sys.exit("%s:%d: can't read %r" % (os.path.relpath(ALLOW), n, line.strip()))
    return allow


def wasm_type(t, types):
    """A C type as WAMR's signature letter: i, I, f, F."""
    if t.endswith("*"):
        return "i"
    info = types.get(t, {})
    if info.get("class") == "float":
        return "f" if info["size"] == 4 else "F"
    if info.get("class") in ("int", "enum", "bool") and info["size"] == 8:
        return "I"
    return "i"   # an integer, or a structure passed by value (a pointer to a copy)


def signature(f, types):
    ret = f["ret"]
    sret = ret not in ("void", None) and not ret.endswith("*") and types.get(ret, {}).get("class") in ("struct", "union")
    params = ("i" if sret else "") + "".join(wasm_type(t, types) for _, t in f["params"])
    result = "" if ret == "void" or sret else wasm_type(ret, types)
    return "(%s)%s" % (params, result)


def arg_kind(f, name, t, types, allow):
    nullable = (f["name"], name) in allow["nullable"]
    if t in OBJ:
        return ("OBJ_NULL" if nullable else "OBJ"), 0
    if t in STR:
        return ("STR_NULL" if nullable else "STR"), 0
    if t in STYLE:
        return ("STYLE_NULL" if nullable else "STYLE"), 0
    if t in FONT:
        return "FONT", 0
    if t in TIMER:
        return "TIMER", 0
    if t in ANIM:
        return "ANIM", 0
    if t in SERIES:
        return ("SERIES_NULL" if nullable else "SERIES"), 0
    if t in CURSOR:
        return "CURSOR", 0
    names = [p for p, _ in f["params"]]
    if t == "const int32_t *":   # an array of numbers LVGL reads at once: its count follows
        count = next((k for k in range(names.index(name) + 1, len(names)) if re.search(r"cnt|count|num", names[k])),
                     None)
        if count is not None:
            return "ARR", count
    if t == "char *" and names.index(name) + 1 < len(names) and re.search(r"size|len", names[names.index(name) + 1]):
        return "BUF", 0   # filled by LVGL, up to the next argument's bytes
    if t.endswith("*"):
        after = names[names.index(name) + 1:]
        if "point" in name and name.endswith("s") or any(re.search(r"cnt|count|num", p) for p in after[:1]):
            return None, "takes an array (%s)" % name   # only one element would be copied
        if bare(t) in POD and types.get(bare(t), {}).get("size"):
            return ("IN" if t.startswith("const ") else "INOUT"), types[bare(t)]["size"]
        return None, "takes %s %s" % (t, name)
    info = types.get(t)
    if not info:
        return None, "takes %s, of no known size" % t
    if info["class"] in ("int", "enum", "bool") and info["size"] <= 4:
        return "INT", info["size"]
    if info["class"] == "struct" and bare(t) in POD:
        return "BYVAL", info["size"]
    return None, "takes %s (%s, %s bytes)" % (t, info["class"], info["size"])


def ret_kind(f, types):
    t = f["ret"]
    if t is None:
        return None, "returns a function"
    if t == "void":
        return "VOID", 0
    if t in OBJ or t == "lv_obj_t *":
        return "OBJ", 0
    if t in SERIES:
        return "SERIES", 0
    if t in FONT:
        return "FONT", 0
    if t.endswith("*"):
        return None, "returns %s" % t
    info = types.get(t, {})
    if info.get("class") in ("int", "enum", "bool") and info["size"] <= 4:
        return "INT", info["size"]
    if info.get("class") == "struct" and bare(t) in POD:
        return "SRET", info["size"]
    return None, "returns %s" % t


def served(decls, allow, widgets):
    """(served functions with what the table needs, {name: why not})."""
    types = decls["types"]
    out, why = [], {}
    names = {f["name"] for f in decls["functions"]}
    for want in list(allow["special"]) + [r[0] for r in allow["range"]] + list(allow["grow"]) + list(allow["app"]):
        if want not in names:
            sys.exit("%s names %s, which LVGL %s doesn't have" % (os.path.relpath(ALLOW), want, decls["lvgl"]))
    for f in decls["functions"]:
        name = f["name"]
        if name in allow["text"]:
            why[name] = "served: the app's gadget_lvgl.c copies the text (gadget_lvgl_text)"
            continue
        if name in allow["app"]:
            why[name] = "served in the app: sdk/lvgl_app/gadget_lvgl_support.c defines it"
            continue
        special = allow["special"].get(name)
        if f["file"] not in allow["headers"] and not special:
            why[name] = "its header, %s, isn't listed" % f["file"]
            continue
        deny = next((g for g in allow["deny"] if fnmatch.fnmatchcase(name, g)), None)
        if deny and not special:
            why[name] = "denied (%s)" % deny
            continue
        entry = {"name": name, "f": f, "sig": signature(f, types), "special": special, "cls": None, "flags": [],
                 "clamp": "NONE", "coords": 0, "sizes": 0, "wtype": 0, "ranges": []}
        if not special:
            if f["variadic"]:
                why[name] = "is variadic"
                continue
            kinds, reason = [], None
            for pname, t in f["params"]:
                k, extra = arg_kind(f, pname, t, types, allow)
                if not k:
                    reason = extra
                    break
                kinds.append((k, extra))
            r, rextra = ret_kind(f, types)
            if reason or not r:
                why[name] = reason or rextra
                continue
            entry["kinds"], entry["ret"] = kinds, (r, rextra)
            m = re.match(r"lv_(\w+)_create$", name)
            if m and len(f["params"]) == 1 and kinds[0][0] == "OBJ":
                if "lv_" + m.group(1) not in widgets:
                    why[name] = "creates a widget apps don't have"
                    continue
                entry["flags"].append("CREATE")
                entry["wtype"] = widgets["lv_" + m.group(1)]
            elif allow["headers"].get(f["file"]) and kinds and kinds[0][0] == "OBJ":
                entry["cls"] = allow["headers"][f["file"]]
            if name.startswith("lv_obj_set_style_") and kinds[-1][0] == "INT":
                entry["flags"].append("LOCAL_STYLE")
            if name == "lv_obj_add_style":
                entry["flags"].append("ADD_STYLE")
            if name in ("lv_obj_add_flag", "lv_obj_set_flag", "lv_obj_remove_flag"):
                entry["flags"].append("FLAGS")
            if name == "lv_obj_set_checkable":
                entry["flags"].append("CHECKABLE")
            if name in allow["grow"]:
                entry["flags"].append("GROW")
            if any(fnmatch.fnmatchcase(name, g) for g in allow["notroot"]):
                entry["flags"].append("NOT_ROOT")
            if entry["cls"] == "lv_canvas_class":   # drawing needs the buffer; pixels within it
                entry["flags"].append("CANVAS")
                if name in ("lv_canvas_set_px", "lv_canvas_get_px"):
                    entry["flags"].append("CANVAS_XY")
            m = re.match(r"lv_(?:obj_set_style|style_set)_(\w+)$", name)
            prop = m.group(1) if m else None
            entry["clamp"] = next((c for c, props in PROP_CLAMPS.items() if prop in props), CALL_CLAMPS.get(name, "NONE"))
            if name.startswith(("lv_obj_", "lv_style_")):
                for i, (pname, t) in enumerate(f["params"]):
                    if kinds[i][0] == "INT" and t == "int32_t" and i < 8:
                        entry["coords"] |= (1 << i) if pname in COORD_NAMES else 0
                        entry["sizes"] |= (1 << i) if pname in SIZE_NAMES else 0
        for rname, param, lo, hi in allow["range"]:
            if rname == name:
                idx = [p for p, _ in f["params"]].index(param)
                entry["ranges"].append((idx, lo, hi))
        why[name] = "served" + (" by hand (LS_%s)" % special if special else "")
        out.append(entry)
    # The widgets LVGL keeps text for are those whose functions take text. Every
    # call on one that can change it (its first argument isn't const, and it
    # neither gets nor selects) is charged what the widget holds after
    # (muse_apps_text.c); a table's calls naming a cell change only that cell.
    holders = {e["cls"] for e in out if e["cls"] and any(k.startswith("STR") for k, _ in e.get("kinds", []))}
    for e in out:
        f = e["f"]
        if e["cls"] in holders and not e["special"] and f["params"][0][1] == "lv_obj_t *" and \
                not re.match(r"lv_[a-z]+_(get|is|has)_|lv_[a-z]+_set_selected", e["name"]):
            e["flags"].append("TEXT")
            why[e["name"]] += "; what it leaves the widget holding is charged to the app's budget"
            if [p for p, _ in f["params"][1:3]] == ["row", "col"]:
                e["flags"].append("CELL")
    for name, sig, special in allow["pseudo"]:
        out.append({"name": name, "f": None, "sig": sig, "special": special, "cls": None, "flags": [],
                    "clamp": "NONE", "coords": 0, "sizes": 0, "wtype": 0, "ranges": []})
        why[name] = "served by hand (LS_%s), for the SDK's own code" % special
    names = {f["name"]: f for f in decls["functions"]}
    for want in allow["text"]:
        if want not in names:
            sys.exit("%s names %s, which LVGL %s doesn't have" % (os.path.relpath(ALLOW), want, decls["lvgl"]))
    return out, why


def c_string(s):
    return '"%s"' % s.replace("\\", "\\\\").replace('"', '\\"')


def emit_table(decls, entries, allow):
    types = decls["types"]
    shapes, shape_of = [], {}
    for e in entries:
        if e["special"]:
            e["shape"] = 0
            continue
        f = e["f"]
        key = (f["ret"], e["ret"], tuple((t, k) for (_, t), k in zip(f["params"], e["kinds"])))
        if key not in shape_of:
            shape_of[key] = len(shapes) + 1
            shapes.append(key)
        e["shape"] = shape_of[key]
    classes = sorted({e["cls"] for e in entries if e["cls"]})
    specials = sorted({e["special"] for e in entries if e["special"]})
    max_args = max(len(e["f"]["params"]) for e in entries if e["f"])
    flags = ["CREATE", "LOCAL_STYLE", "ADD_STYLE", "FLAGS", "CHECKABLE", "GROW", "NOT_ROOT", "CANVAS", "CANVAS_XY",
             "TEXT", "CELL"]
    lay = decls["layout"]
    L = []
    w = L.append
    w("/*\n" + "\n".join((" * " + x).rstrip() for x in LICENSE.split("\n")) + "\n */")
    w("/* Generated by components/muse_apps/sdk/api/gen_lvgl.py from LVGL %s's headers and" % decls["lvgl"])
    w(" * lvgl.allow.txt: don't edit. Only muse_apps_lvgl.c includes it. */")
    w("#pragma once\n")
    w("#include <stddef.h>")
    w("#include <stdint.h>")
    w("#include <string.h>\n")
    w('#include "lvgl.h"\n')
    w("#define MUSE_LVGL_VERSION %s" % c_string(decls["lvgl"]))
    w("#define MUSE_LVGL_COUNT %d" % len(entries))
    w("#define MUSE_LVGL_MAX_ARGS %d\n" % max_args)
    major, minor, patch = decls["lvgl"].split(".")
    w("_Static_assert(LVGL_VERSION_MAJOR == %s && LVGL_VERSION_MINOR == %s && LVGL_VERSION_PATCH == %s," % (major, minor, patch))
    w('               "the firmware\'s LVGL moved: run gen_lvgl.py extract, then gen_lvgl.py");')
    w("/* Where an app's font stand-in (gadget_lvgl.c) keeps its mark and size: wasm32's lv_font_t. */")
    w("#define MUSE_LVGL_APP_FONT_SIZE %d" % lay["sizeof_lv_font_t"])
    w("#define MUSE_LVGL_APP_FONT_DSC %d" % lay["offsetof_lv_font_t_dsc"])
    w("#define MUSE_LVGL_APP_FONT_USER_DATA %d\n" % lay["offsetof_lv_font_t_user_data"])
    w("/* The structures apps pass are the firmware's (sdk/lvgl_app/lv_conf.h matches its configuration);")
    w(" * on a 32-bit gadget, so are the fonts. */")
    w("_Static_assert(sizeof(lv_color_t) == %d && sizeof(lv_area_t) == %d && sizeof(lv_point_t) == %d,"
      % (lay["sizeof_lv_color_t"], lay["sizeof_lv_area_t"], lay["sizeof_lv_point_t"]))
    w('               "sdk/lvgl_app/lv_conf.h no longer matches the firmware\'s LVGL configuration");')
    w("#if UINTPTR_MAX == 0xFFFFFFFFu")
    w("_Static_assert(sizeof(lv_font_t) == MUSE_LVGL_APP_FONT_SIZE && offsetof(lv_font_t, dsc) == MUSE_LVGL_APP_FONT_DSC &&")
    w("                   offsetof(lv_font_t, user_data) == MUSE_LVGL_APP_FONT_USER_DATA,")
    w('               "sdk/lvgl_app/lv_conf.h no longer matches the firmware\'s LVGL configuration");')
    w("#endif\n")
    w("/* Apps call deprecated functions too (LVGL 9.6 keeps them): no warning for serving them. */")
    w("#pragma GCC diagnostic push")
    w('#pragma GCC diagnostic ignored "-Wdeprecated-declarations"\n')
    w("/* How an argument crosses (LK_) and what comes back (LR_). */")
    w("enum { %s };" % ", ".join("LK_%s" % k for k in KINDS))
    w("enum { %s };" % ", ".join("LR_%s" % k for k in RETS))
    w("enum { LF_%s };" % ", LF_".join("%s = 1 << %d" % (fl, i) for i, fl in enumerate(flags)))
    w("enum { %s };" % ", ".join("LC_%s" % c for c in CLAMPS))
    w("enum { LS_NONE, %s };\n" % ", ".join("LS_%s" % s for s in specials))
    w("typedef union {")
    w("    uint32_t u;")
    w("    void *p;")
    w("    uint32_t w[4];   /* a structure passed by value, or returned */")
    w("} muse_lvgl_arg_t;\n")
    w("typedef struct {")
    w("    uint8_t n, ret, ret_size;")
    w("    uint8_t kind[MUSE_LVGL_MAX_ARGS];")
    w("    uint8_t size[MUSE_LVGL_MAX_ARGS];   /* bytes copied; LK_ARR: the argument holding the count */")
    w("} muse_lvgl_shape_t;\n")
    w("typedef struct {")
    w("    const char *name, *sig;")
    w("    void *fn;")
    w("    uint16_t shape;      /* s_lvgl_shapes, muse_lvgl_call(); 0 for a special */")
    w("    uint8_t cls;         /* s_lvgl_classes: what the first argument must be; 0 any object */")
    w("    uint16_t flags;      /* LF_ */")
    w("    uint8_t clamp;       /* LC_: the value (second argument) of a style setter */")
    w("    uint8_t coords;      /* argument bits: positions */")
    w("    uint8_t sizes;       /* argument bits: sizes */")
    w("    uint8_t special;     /* LS_ */")
    w("    uint8_t wtype;       /* LF_CREATE: GADGET_W_ */")
    w("    uint8_t range;       /* 1 + its first s_lvgl_ranges entry, or 0 */")
    w("} muse_lvgl_fn_t;\n")
    w("typedef struct {")
    w("    uint16_t fn;")
    w("    uint8_t arg;")
    w("    int32_t lo, hi;")
    w("} muse_lvgl_range_t;\n")
    w("#define MUSE_LVGL_RANGES %d" % sum(len(e["ranges"]) for e in entries))
    w("#define MUSE_LVGL_TEXTS %d\n" % len(allow["text"]))
    w("/* The data and the calls: muse_apps_lvgl.c's alone (it defines MUSE_LVGL_TABLE_DATA). */")
    w("#ifdef MUSE_LVGL_TABLE_DATA")
    w("static const lv_obj_class_t *const s_lvgl_classes[] = {NULL, %s};"
      % ", ".join("&" + c for c in classes))
    w("static const char *const s_lvgl_class_names[] = {NULL, %s};\n"
      % ", ".join(c_string(c[3:-6]) for c in classes))
    w("static const muse_lvgl_shape_t s_lvgl_shapes[] = {")
    w("    {0},")
    for ret_t, (rk, rs), params in shapes:
        kinds = ", ".join("LK_" + k for _, (k, _) in params) or "0"
        sizes = ", ".join(str(sz) for _, (_, sz) in params) or "0"
        w("    {%d, LR_%s, %d, {%s}, {%s}}," % (len(params), rk, rs, kinds, sizes))
    w("};\n")
    ranges = []
    for i, e in enumerate(entries):
        if e["ranges"]:
            e["range_at"] = len(ranges) + 1
            ranges.extend((i, a, lo, hi) for a, lo, hi in e["ranges"])
    w("static const muse_lvgl_range_t s_lvgl_ranges[] = {")
    w("\n".join("    {%d, %d, %d, %d}," % r for r in ranges) or "    {0},")
    w("};\n")
    w("static const muse_lvgl_fn_t s_lvgl_fns[MUSE_LVGL_COUNT] = {")
    for e in entries:
        fl = " | ".join("LF_" + x for x in e["flags"]) or "0"
        w("    {%s, %s, (void *)%s, %d, %d, %s, LC_%s, 0x%02x, 0x%02x, %s, %d, %d}," % (
            c_string(e["name"]), c_string(e["sig"]), e["name"] if e["f"] else "NULL", e["shape"],
            classes.index(e["cls"]) + 1 if e["cls"] else 0, fl, e["clamp"], e["coords"], e["sizes"],
            "LS_" + e["special"] if e["special"] else "LS_NONE", e["wtype"], e.get("range_at", 0)))
    w("};\n")
    w("/* Calls fn with the arguments as the shape's C types (each case one prototype). */")
    w("static void muse_lvgl_call(uint16_t shape, void *fn, const muse_lvgl_arg_t *a, muse_lvgl_arg_t *r)")
    w("{")
    w("    switch (shape) {")
    for n, (ret_t, (rk, rs), params) in enumerate(shapes, 1):
        proto = ", ".join(t for t, _ in params) or "void"
        args, pre = [], []
        for i, (t, (k, sz)) in enumerate(params):
            if k == "INT":
                args.append("(%s)a[%d].u" % (t, i))
            elif k == "BYVAL":
                pre.append("%s v%d;" % (re.sub(r"^const ", "", t), i))
                pre.append("memcpy(&v%d, a[%d].w, sizeof(v%d));" % (i, i, i))
                args.append("v%d" % i)
            else:
                args.append("(%s)a[%d].p" % (t, i))
        call = "((%s (*)(%s))fn)(%s)" % (ret_t, proto, ", ".join(args))
        w("    case %d: {" % n)
        for x in pre:
            w("        " + x)
        if rk == "VOID":
            w("        %s;" % call)
        elif rk == "INT":
            w("        r->u = (uint32_t)%s;" % call)
        elif rk in ("OBJ", "FONT", "SERIES"):
            w("        r->p = (void *)%s;" % call)
        else:
            w("        %s v = %s;" % (re.sub(r"^const ", "", ret_t), call))
            w("        memcpy(r->w, &v, sizeof(v));")
        w("        break;")
        w("    }")
    w("    default: break;")
    w("    }")
    w("}\n")
    # Text getters: the app's gadget_lvgl.c wrappers ask for a copy (gadget_lvgl_text).
    names = {f["name"]: f for f in decls["functions"]}
    w("/* gadget_lvgl_text's ids: the widget class each needs, and the getter. */")
    tcls = []
    for name in allow["text"]:
        cls = allow["headers"].get(names[name]["file"])
        tcls.append("&" + cls if cls else "NULL")
    w("static const lv_obj_class_t *const s_lvgl_text_classes[] = {%s};" % ", ".join(tcls))
    w("static const char *muse_lvgl_text(int id, lv_obj_t *o, uint32_t a, uint32_t b)")
    w("{")
    w("    (void)a;")
    w("    (void)b;")
    w("    switch (id) {")
    for i, name in enumerate(allow["text"]):
        f = names[name]
        args = ["o"] + ["(%s)%s" % (t, "ab"[k]) for k, (_, t) in enumerate(f["params"][1:3])]
        w("    case %d: return %s(%s);" % (i, name, ", ".join(args)))
    w("    default: return NULL;")
    w("    }")
    w("}")
    # A setter of the text a text getter gives (lv_X_set_Y beside lv_X_get_Y) replaces it.
    w("/* The text an LF_TEXT setter replaces: what its getter gives (lv_X_set_Y, lv_X_get_Y), or NULL. */")
    w("static const char *muse_lvgl_replaced(int fn, lv_obj_t *o)")
    w("{")
    w("    (void)o;")
    w("    switch (fn) {")
    for i, e in enumerate(entries):
        getter = e["name"].replace("_set_", "_get_", 1)
        if "TEXT" in e["flags"] and "_set_" in e["name"] and getter in allow["text"] and \
                len(names[getter]["params"]) == 1 and any(k.startswith("STR") for k, _ in e.get("kinds", [])):
            w("    case %d: return %s(o);" % (i, getter))
    w("    default: return NULL;")
    w("    }")
    w("}")
    w("/* LVGL's public headers, for app.api's lvgl.capabilities.json: each path and the start of its")
    w(" * SHA-256 (build.py fetches and checks them). */")
    w("static const char *const s_lvgl_headers[][2] = {")
    for path, digest in sorted(decls["headers"].items()):
        w("    {%s, \"%s\"}," % (c_string(path), digest[:16]))
    w("};")
    w("#endif /* MUSE_LVGL_TABLE_DATA */\n")
    emit_structs(w, decls)
    w("#pragma GCC diagnostic pop")
    return "\n".join(L) + "\n", len(shapes)


def emit_structs(w, decls):
    """Converters between the app's copy of a structure (wasm32's layout) and the gadget's: numbers
    field by field, pointers left to the caller (their offsets are defined)."""
    if not decls["structs"]:
        return
    w("/* Structures in app memory, field by field (wasm32's layout, from clang's record layout dump):")
    w(" * muse_lvgl_in_T overlays the app's numbers on the gadget's T, muse_lvgl_out_T writes them back.")
    w(" * Pointers are the caller's: MUSE_LVGL_APP_PTR_T_field says where each is. muse_apps_lvgl_draw.c")
    w(" * alone defines MUSE_LVGL_TABLE_STRUCTS. */")
    w("#ifdef MUSE_LVGL_TABLE_STRUCTS")
    w("static inline uint32_t muse_lvgl_get(const uint8_t *p, unsigned n)")
    w("{")
    w("    uint32_t v = 0;")
    w("    for (unsigned i = 0; i < n && i < 4; i++) {")
    w("        v |= (uint32_t)p[i] << (8 * i);")
    w("    }")
    w("    return v;")
    w("}")
    w("static inline void muse_lvgl_put(uint8_t *p, unsigned n, uint32_t v)")
    w("{")
    w("    for (unsigned i = 0; i < n && i < 4; i++) {")
    w("        p[i] = (uint8_t)(v >> (8 * i));")
    w("    }")
    w("}")
    w("static inline int32_t muse_lvgl_sext(uint32_t v, unsigned bits)")
    w("{")
    w("    return bits >= 32 ? (int32_t)v : (int32_t)(v << (32 - bits)) >> (32 - bits);")
    w("}")
    w("static inline uint32_t muse_lvgl_mask(unsigned lo, unsigned hi)")
    w("{")
    w("    return (hi - lo >= 31 ? 0xFFFFFFFFu : (1u << (hi - lo + 1)) - 1) << lo;")
    w("}")
    w("static inline uint32_t muse_lvgl_bits(const uint8_t *p, unsigned lo, unsigned hi)")
    w("{")
    w("    return (muse_lvgl_get(p, hi / 8 + 1) & muse_lvgl_mask(lo, hi)) >> lo;")
    w("}")
    w("static inline void muse_lvgl_set_bits(uint8_t *p, unsigned lo, unsigned hi, uint32_t v)")
    w("{")
    w("    uint32_t m = muse_lvgl_mask(lo, hi);")
    w("    muse_lvgl_put(p, hi / 8 + 1, (muse_lvgl_get(p, hi / 8 + 1) & ~m) | ((v << lo) & m));")
    w("}\n")
    for name, rec in decls["structs"].items():
        cname = name
        w("#define MUSE_LVGL_APP_SIZE_%s %d" % (cname, rec["size"]))
        for f in rec["fields"]:
            if f["kind"] == "ptr":
                w("#define MUSE_LVGL_APP_PTR_%s_%s %d" % (cname, f["path"].replace(".", "_"), f["off"]))
        leaves = [f for f in rec["fields"] if f["kind"] != "ptr"]
        w("static inline void muse_lvgl_in_%s(%s *h, const uint8_t *a)" % (cname, name))
        w("{")
        if not leaves:
            w("    (void)h;")
            w("    (void)a;")
        for f in leaves:
            p, off = f["path"], f["off"]
            if p.split(".")[-1] == "dsc_size":
                continue   # the gadget's own
            if f["kind"] == "blob":
                w('    _Static_assert(sizeof(h->%s) == %d, "%s.%s: not as the app lays it out");' % (p, f["size"], name, p))
                w("    memcpy(&h->%s, a + %d, %d);" % (p, off, f["size"]))
            elif f["lo"] is not None:
                bits = "muse_lvgl_bits(a + %d, %d, %d)" % (off, f["lo"], f["hi"])
                if f["signed"]:
                    bits = "(uint32_t)muse_lvgl_sext(%s, %d)" % (bits, f["hi"] - f["lo"] + 1)
                w("    h->%s = (%s)%s;" % (p, f["type"], bits))
            else:
                v = "muse_lvgl_get(a + %d, %d)" % (off, f["size"])
                if f["signed"] and f["size"] < 4:
                    v = "muse_lvgl_sext(%s, %d)" % (v, 8 * f["size"])
                w("    h->%s = (%s)%s;" % (p, f["type"], v))
        w("}")
        w("static inline void muse_lvgl_out_%s(const %s *h, uint8_t *a)" % (cname, name))
        w("{")
        w("    memset(a, 0, %d);" % rec["size"])
        for f in leaves:
            p, off = f["path"], f["off"]
            if p.split(".")[-1] == "dsc_size":
                w("    muse_lvgl_put(a + %d, %d, %d);   /* the app's size */" % (off, f["size"], rec["size"]))
            elif f["kind"] == "blob":
                w("    memcpy(a + %d, &h->%s, %d);" % (off, p, f["size"]))
            elif f["lo"] is not None:
                w("    muse_lvgl_set_bits(a + %d, %d, %d, (uint32_t)h->%s);" % (off, f["lo"], f["hi"], p))
            else:
                w("    muse_lvgl_put(a + %d, %d, (uint32_t)h->%s);" % (off, f["size"], p))
        w("}\n")
    w("#endif /* MUSE_LVGL_TABLE_STRUCTS */\n")


def emit_fonts(decls, allow):
    L = ["/*", *[(" * " + x).rstrip() for x in LICENSE.split("\n")], " */",
         "/* Generated by components/muse_apps/sdk/api/gen_lvgl.py: don't edit. build.py builds it into",
         " * every app that uses LVGL. */", "",
         "/* Stand-ins for the gadget's fonts, with their metrics: pass one (&lv_font_montserrat_20) and the",
         " * gadget draws with its own. GADGET_LVGL_FONT marks them, and user_data says which. */",
         '#include "lvgl.h"', "",
         "#define GADGET_LVGL_FONT ((const void *)0x544E4647)   /* \"GFNT\" */", ""]
    for name, m in sorted(decls["fonts"].items(), key=lambda kv: int(kv[0].rsplit("_", 1)[1])):
        px = int(name.rsplit("_", 1)[1])
        L.append("const lv_font_t %s = {.dsc = GADGET_LVGL_FONT, .user_data = (void *)%d, .line_height = %d, "
                 ".base_line = %d, .underline_position = %d, .underline_thickness = %d};"
                 % (name, px, m["line_height"], m["base_line"], m["underline_position"], m["underline_thickness"]))
    if allow["text"]:
        names = {f["name"]: f for f in decls["functions"]}
        L += ["", "/* Text getters: LVGL returns its own memory, which the app can't see, so these keep a copy here.",
              " * Each getter has its own buffer, valid until that getter is called again. */",
              '__attribute__((import_module("lvgl"), import_name("gadget_lvgl_text")))',
              "int gadget_lvgl_text(int id, const void *obj, uint32_t a, uint32_t b, char *buf, uint32_t cap);",
              "#define GADGET_LVGL_TEXT_MAX 4097   /* limits.text_bytes, and its end */", ""]
        for i, name in enumerate(allow["text"]):
            f = names[name]
            params = ", ".join(("%s%s" % (t, n) if t.endswith("*") else "%s %s" % (t, n)) for n, t in f["params"])
            extra = [n for n, _ in f["params"][1:3]] + ["0"] * (2 - len(f["params"][1:3]))
            ret = f["ret"]
            L.append("%s%s%s(%s)" % (ret, "" if ret.endswith("*") else " ", name, params))
            L.append("{")
            L.append("    static char buf[GADGET_LVGL_TEXT_MAX];")
            L.append("    return gadget_lvgl_text(%d, %s, %s, %s, buf, sizeof(buf)) < 0 ? NULL : buf;"
                     % (i, f["params"][0][0], extra[0], extra[1]))
            L.append("}")
    return "\n".join(L) + "\n"


def emit_caps(decls, entries):
    caps = {"lvgl": decls["lvgl"], "module": "lvgl", "headers": decls["headers"],
            "functions": {e["name"]: e["sig"] for e in entries}}
    return json.dumps(caps, indent=1, sort_keys=False) + "\n"


def pinned_lvgl(given):
    """The LVGL checkout to read: given, $GADGET_LVGL, or a configured Muse build's managed component."""
    for d in (given, os.environ.get("GADGET_LVGL"), os.path.join(ESP32, "managed_components", "lvgl__lvgl")):
        if d and os.path.exists(os.path.join(d, "lvgl.h")):
            return d
    sys.exit("No LVGL to read: pass --lvgl DIR, an LVGL checkout at the firmware's pin (a configured Muse build\n"
             "has managed_components/lvgl__lvgl)")


def generate(lvgl=None, check=False, why=None):
    lvgl = pinned_lvgl(lvgl)
    pin = re.search(r"lvgl/lvgl:\s*\n\s*version:\s*\"([^\"]+)\"", open(PIN, encoding="utf-8").read()).group(1)
    if lvgl_version(lvgl) != pin:
        sys.exit("%s is LVGL %s; the firmware pins %s" % (lvgl, lvgl_version(lvgl), pin))
    allow = read_allow()
    decls = extract(lvgl, allow["structs"])
    api = json.load(open(os.path.join(HERE, "api.json"), encoding="utf-8"))
    widgets = {w[2]: w[0] for w in api["widgets"]}
    entries, reasons = served(decls, allow, widgets)
    if why:
        print("%s: %s" % (why, reasons.get(why, "isn't a public LVGL %s function" % decls["lvgl"])))
        return 0
    table, n_shapes = emit_table(decls, entries, allow)
    outputs = {OUT_TABLE: table, OUT_FONTS: emit_fonts(decls, allow),
               OUT_CAPS: emit_caps(decls, entries)}
    stale = []
    for path, text in outputs.items():
        old = open(path, encoding="utf-8").read() if os.path.exists(path) else None
        if old != text:
            stale.append(os.path.relpath(path))
            if not check:
                with open(path, "w", encoding="utf-8") as f:
                    f.write(text)
    if check:
        if stale:
            print("stale (run gen_lvgl.py): " + ", ".join(stale), file=sys.stderr)
            return 1
        return 0
    print("LVGL %s: %d functions served, %d call shapes; %s" % (decls["lvgl"], len(entries), n_shapes,
                                                              ", ".join(stale) if stale else "nothing changed"))
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--lvgl", help="an LVGL checkout at the firmware's pin")
    ap.add_argument("--check", action="store_true", help="fail if a generated file is stale")
    ap.add_argument("--why", metavar="NAME", help="say why a function is or isn't served")
    args = ap.parse_args()
    return generate(args.lvgl, check=args.check, why=args.why)


if __name__ == "__main__":
    sys.exit(main())
