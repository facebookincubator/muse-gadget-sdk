#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates. Apache-2.0.
"""Prepare a separate, patched Arduino Mbed GIGA core 4.6.0 install.

Never edits the source Arduino install. The official core archive is checked
against the pinned package index checksum and extracted with a strict,
self-contained extractor (no tarfile.extractall):

  * exactly one top-level directory, stripped; no absolute, empty, "." or
    ".." components; no backslashes or NUL; no duplicate entries;
  * only directories, regular files, symlinks and hardlinks; devices, FIFOs
    and every other type are refused;
  * a hardlink must name an earlier regular file of the archive; it is
    materialised as a copy of that file inside the destination;
  * a symlink must be relative and resolve (through other archive symlinks,
    with cycle and depth limits) to an existing file or directory of the
    archive, inside the extracted root; symlinks are created last, and no
    archive entry may live underneath a symlink;
  * files are created with O_EXCL|O_NOFOLLOW, mode bits limited to 0755,
    and the entry count and total size are bounded.

The destination must be a new (absent or empty) directory, so a partially
extracted earlier attempt is never reused or overwritten.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import stat
import subprocess
import tarfile

MAX_ENTRIES = 20000
MAX_TOTAL_BYTES = 2 * 1024 * 1024 * 1024
MAX_LINK_DEPTH = 40
CORE_RELATIVE = Path("packages/arduino/hardware/mbed_giga/4.6.0")
PATCH_NAME = "mbed-giga-4.6.0-framebuffer-reserve.patch"


class UnsafeArchive(RuntimeError):
    """The archive holds an entry the extractor refuses."""


def _clean_parts(name, what):
    if not name or "\0" in name or "\\" in name:
        raise UnsafeArchive(f"Unsafe {what}: {name!r}")
    if name.startswith("/"):
        raise UnsafeArchive(f"Absolute {what}: {name!r}")
    parts = [p for p in name.split("/") if p not in ("", ".")]
    if not parts or any(p == ".." for p in parts):
        raise UnsafeArchive(f"Unsafe {what}: {name!r}")
    return tuple(parts)


def _plan(members):
    """Validates every entry; returns (top, ordered plan, kinds by path)."""
    if len(members) > MAX_ENTRIES:
        raise UnsafeArchive("Too many archive entries")
    top = None
    kinds = {}      # relative path tuple -> "dir" | "file" | "sym" | "hard"
    plan = []
    total = 0
    for m in members:
        parts = _clean_parts(m.name, "archive entry")
        if top is None:
            top = parts[0]
        elif parts[0] != top:
            raise UnsafeArchive("More than one top-level directory")
        rel = parts[1:]
        if not rel:
            if not m.isdir():
                raise UnsafeArchive("Top-level entry is not a directory")
            continue
        if rel in kinds:
            raise UnsafeArchive(f"Duplicate archive entry: {m.name!r}")
        if m.isdir():
            kind = "dir"
        elif m.isfile():
            kind = "file"
            total += m.size
            if total > MAX_TOTAL_BYTES:
                raise UnsafeArchive("Archive too large")
        elif m.issym():
            kind = "sym"
        elif m.islnk():
            kind = "hard"
        else:
            raise UnsafeArchive(f"Unsupported entry type for {m.name!r}")
        kinds[rel] = kind
        plan.append((m, rel, kind))
    if top is None:
        raise UnsafeArchive("Empty archive")
    # No entry may live underneath a symlink or a regular file; parents
    # without their own entry are implied directories.
    implied = {}
    for rel in kinds:
        for i in range(1, len(rel)):
            parent = kinds.get(rel[:i])
            if parent in ("sym", "file", "hard"):
                raise UnsafeArchive(f"Entry below a non-directory: {'/'.join(rel)}")
            if parent is None:
                implied[rel[:i]] = "dir"
    kinds.update(implied)
    return top, plan, kinds


def _resolve_symlink(rel, targets, kinds):
    """Resolves an archive symlink inside the root; returns the final kind."""
    seen = set()
    current = rel
    for _ in range(MAX_LINK_DEPTH):
        if current in seen:
            raise UnsafeArchive(f"Symlink cycle at {'/'.join(rel)}")
        seen.add(current)
        link = targets[current]
        if link.startswith("/") or "\0" in link or "\\" in link or not link:
            raise UnsafeArchive(f"Unsafe symlink target for {'/'.join(rel)}: {link!r}")
        stack = list(current[:-1])
        components = [p for p in link.split("/") if p not in ("", ".")]
        for i, part in enumerate(components):
            if part == "..":
                if not stack:
                    raise UnsafeArchive(f"Symlink escapes the core: {'/'.join(rel)} -> {link}")
                stack.pop()
            else:
                stack.append(part)
                # The OS would follow a symlink here before any later "..":
                # only the final component may be a symlink.
                if i + 1 < len(components) and kinds.get(tuple(stack)) in ("sym", "file", "hard"):
                    raise UnsafeArchive(f"Symlink resolves through a non-directory: {'/'.join(rel)}")
        resolved = tuple(stack)
        # Intermediate symlinks inside the resolved path are not allowed: only
        # the final component may be another symlink (followed next round).
        for i in range(1, len(resolved)):
            if kinds.get(resolved[:i]) in ("sym", "file", "hard"):
                raise UnsafeArchive(f"Symlink resolves through a non-directory: {'/'.join(rel)}")
        kind = kinds.get(resolved) if resolved else "dir"
        if kind is None:
            raise UnsafeArchive(f"Dangling symlink: {'/'.join(rel)} -> {link}")
        if kind != "sym":
            return kind
        current = resolved
    raise UnsafeArchive(f"Symlink chain too deep at {'/'.join(rel)}")


def safe_extract(archive, root):
    """Extracts `archive` (one top-level directory, stripped) into the empty
    directory `root`. Returns counts per entry kind."""
    root = Path(root)
    root.mkdir(parents=True, exist_ok=True)
    if any(root.iterdir()):
        raise RuntimeError(f"Extraction root is not empty: {root}")
    root_real = root.resolve()
    with tarfile.open(archive) as tar:
        members = tar.getmembers()
        top, plan, kinds = _plan(members)
        files = {}
        sym_targets = {}
        # Validate links before writing anything.
        for m, rel, kind in plan:
            if kind == "hard":
                target = _clean_parts(m.linkname, "hardlink target")
                if target[0] != top or len(target) < 2:
                    raise UnsafeArchive(f"Hardlink outside the core: {m.name} -> {m.linkname}")
                target = target[1:]
                if files.get(target) is None:
                    raise UnsafeArchive(f"Hardlink to a non-file or later entry: {m.name} -> {m.linkname}")
                files[rel] = files[target]
            elif kind == "file":
                files[rel] = m
            elif kind == "sym":
                sym_targets[rel] = m.linkname
        for rel in sym_targets:
            _resolve_symlink(rel, sym_targets, kinds)

        def path_of(rel):
            p = root.joinpath(*rel)
            if root_real not in p.parent.resolve().parents and p.parent.resolve() != root_real:
                raise UnsafeArchive(f"Path escapes the core: {'/'.join(rel)}")
            return p

        counts = {"dir": 0, "file": 0, "hard": 0, "sym": 0}
        for m, rel, kind in plan:
            if kind == "dir":
                path_of(rel).mkdir(parents=True, exist_ok=True)
                counts["dir"] += 1
        for m, rel, kind in plan:
            if kind not in ("file", "hard"):
                continue
            source = files[rel]
            p = path_of(rel)
            p.parent.mkdir(parents=True, exist_ok=True)
            stream = tar.extractfile(source)
            if stream is None:
                raise UnsafeArchive(f"Missing bytes for {m.name}")
            mode = (source.mode & 0o755) | 0o600
            fd = os.open(p, os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0), mode)
            with os.fdopen(fd, "wb") as out:
                while True:
                    chunk = stream.read(1 << 20)
                    if not chunk:
                        break
                    out.write(chunk)
            os.chmod(p, mode)
            counts[kind] += 1
        for m, rel, kind in plan:
            if kind == "sym":
                p = path_of(rel)
                os.symlink(m.linkname, p)
                counts["sym"] += 1
    return counts


def tree_fingerprint(path):
    """SHA-256 over every entry's relative path, type, mode bits and content
    (symlinks: their target text). Returns (digest, entry count)."""
    path = Path(path)
    h = hashlib.sha256()
    count = 0
    for dirpath, dirnames, filenames in os.walk(path, followlinks=False):
        dirnames.sort()
        base = Path(dirpath)
        names = sorted(dirnames + filenames)
        for name in names:
            p = base / name
            rel = p.relative_to(path).as_posix()
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                h.update(b"L" + rel.encode() + b"\0" + os.readlink(p).encode() + b"\0")
            elif stat.S_ISDIR(st.st_mode):
                h.update(b"D" + rel.encode() + b"\0")
            elif stat.S_ISREG(st.st_mode):
                h.update(b"F" + rel.encode() + b"\0" + str(st.st_mode & 0o111 != 0).encode() + b"\0")
                with open(p, "rb") as f:
                    for chunk in iter(lambda: f.read(1 << 20), b""):
                        h.update(chunk)
                h.update(b"\0")
            else:
                h.update(b"O" + rel.encode() + b"\0")
            count += 1
    return h.hexdigest(), count


def tree_differences(a, b, limit=20):
    """Relative paths whose presence/type/content differ (at most `limit`)."""
    def index(root):
        out = {}
        for dirpath, dirnames, filenames in os.walk(root, followlinks=False):
            for name in dirnames + filenames:
                p = Path(dirpath) / name
                st = os.lstat(p)
                rel = p.relative_to(root).as_posix()
                if stat.S_ISLNK(st.st_mode):
                    out[rel] = ("L", os.readlink(p))
                elif stat.S_ISDIR(st.st_mode):
                    out[rel] = ("D", None)
                else:
                    with open(p, "rb") as f:
                        out[rel] = ("F", hashlib.sha256(f.read()).hexdigest())
        return out
    ia, ib = index(Path(a)), index(Path(b))
    diffs = sorted(k for k in set(ia) | set(ib) if ia.get(k) != ib.get(k))
    return diffs[:limit], len(diffs)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--source-data", type=Path, required=True, help="the existing Arduino data directory (read only)")
    ap.add_argument("--downloads", type=Path, required=True, help="its downloads directory (holds the official archive)")
    ap.add_argument("--sketchbook", type=Path, required=True)
    ap.add_argument("--destination", type=Path, required=True, help="a NEW directory for the isolated install")
    ap.add_argument("--compare-core", type=Path, help="an existing patched core to compare the result with")
    args = ap.parse_args()
    source = args.source_data.resolve()
    dest = args.destination.resolve()
    if source == dest or dest in source.parents or source in dest.parents:
        raise RuntimeError("Source and destination must be separate installs")
    if dest.exists() and any(dest.iterdir()):
        raise RuntimeError(f"Destination exists and is not empty: {dest} (use a new directory)")
    index = json.loads((source / "package_index.json").read_text())
    package = next(p for p in index["packages"] if p["name"] == "arduino")
    platform = next(p for p in package["platforms"] if p["architecture"] == "mbed_giga" and p["version"] == "4.6.0")
    archive = args.downloads.resolve() / "packages" / platform["archiveFileName"]
    algorithm, expected = platform["checksum"].split(":", 1)
    if algorithm.upper() != "SHA-256":
        raise RuntimeError("Unexpected checksum algorithm in the package index")
    digest = hashlib.sha256()
    with open(archive, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            digest.update(chunk)
    if digest.hexdigest() != expected.lower():
        raise RuntimeError("Official core archive checksum mismatch")

    original_core = source / CORE_RELATIVE
    before = tree_fingerprint(original_core) if original_core.exists() else None

    dest.mkdir(parents=True, exist_ok=True)
    data = dest / "arduino-data"
    core = data / CORE_RELATIVE
    counts = safe_extract(archive, core)
    for filename in ("package_index.json", "package_index.json.sig", "library_index.json"):
        original = source / filename
        if original.exists():
            (data / filename).symlink_to(original)
    (data / "packages/builtin").symlink_to(source / "packages/builtin", target_is_directory=True)
    (data / "packages/arduino/tools").symlink_to(source / "packages/arduino/tools", target_is_directory=True)
    patch = Path(__file__).resolve().parents[1] / "patches" / PATCH_NAME
    subprocess.run(["patch", "-p1", "--batch", "--forward", "--no-backup-if-mismatch", "-i", str(patch)],
                   cwd=core, check=True, stdout=subprocess.DEVNULL)
    patched = (core / "libraries/Arduino_H7_Video/src/Arduino_H7_Video.cpp").read_text()
    if "MG_GIGA_FIXED_480_800_FRAMEBUFFERS" not in patched:
        raise RuntimeError("Framebuffer patch did not apply")
    config = {"directories": {"data": str(data), "downloads": str(args.downloads.resolve()), "user": str(args.sketchbook.resolve())},
              "build_cache": {"path": str(dest / "build-cache")}, "metrics": {"enabled": False},
              "updater": {"enable_notification": False}, "network": {"cloud_api": {"skip_board_detection_calls": True}}}
    (dest / "arduino-cli.yaml").write_text(json.dumps(config, indent=2) + "\n")

    after = tree_fingerprint(original_core) if original_core.exists() else None
    result = {"core_version": "4.6.0", "archive_sha256": digest.hexdigest(), "extracted": counts,
              "isolated_configuration": str(dest / "arduino-cli.yaml"),
              "patched_core_sha256": tree_fingerprint(core)[0],
              "original_core_entries": before[1] if before else None,
              "original_install_unchanged": before == after,
              "compact_framebuffers_require_build_flag": True}
    if args.compare_core:
        diffs, total = tree_differences(core, args.compare_core.resolve())
        result["compare_core"] = {"identical": total == 0, "differences": total, "first": diffs}
    print(json.dumps(result, indent=2))
    if before != after:
        raise RuntimeError("The source Arduino install changed during setup")


if __name__ == "__main__":
    main()
