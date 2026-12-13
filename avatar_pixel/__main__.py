# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""python -m avatar_pixel: explicit private local conversion."""

import argparse
import json
import os
from pathlib import Path
import stat
import sys

from .compiler import AvatarError, MAX_IMAGE_BYTES, compile_image


def _json_bytes(value):
    return json.dumps(
        value, sort_keys=True, separators=(",", ":"), allow_nan=False
    ).encode("utf-8")


def _read_private(path):
    # No URL loader, FIFOs, devices, unbounded read, or implicit directory walk.
    fd = os.open(path, os.O_RDONLY | getattr(os, "O_NONBLOCK", 0))
    with os.fdopen(fd, "rb") as source:
        info = os.fstat(source.fileno())
        if not stat.S_ISREG(info.st_mode):
            raise AvatarError("input_not_regular_file")
        if info.st_size > MAX_IMAGE_BYTES:
            raise AvatarError("image_bytes_exceeded")
        return source.read(MAX_IMAGE_BYTES + 1)


def _write_private(outputs):
    # New files only, mode 0600 irrespective of umask. Never follow an output
    # symlink or truncate existing work. Roll back only files created here.
    names = [str(Path(path).absolute()) for path, _ in outputs]
    if len(set(names)) != len(names):
        raise AvatarError("duplicate_output_path")
    opened = []
    try:
        for path, data in outputs:
            fd = os.open(
                path,
                os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0),
                0o600,
            )
            opened.append((path, fd, os.fstat(fd)))
            with os.fdopen(os.dup(fd), "wb") as target:
                target.write(data)
                target.flush()
                os.fsync(target.fileno())
    except BaseException:  # Ctrl-C too: never leave part of the outputs behind
        for path, fd, info in opened:
            os.close(fd)  # Windows can't remove a file that is still open
            try:
                current = os.lstat(path)
                if current.st_dev == info.st_dev and current.st_ino == info.st_ino:
                    os.unlink(path)
            except OSError:
                pass
        opened = []
        raise
    finally:
        for _path, fd, _info in opened:
            os.close(fd)


def main(argv=None):
    parser = argparse.ArgumentParser(description="Image-only pixel avatar converter")
    commands = parser.add_subparsers(dest="command", required=True)
    compile_parser = commands.add_parser(
        "compile", help="write NEW private local pack/optional PNG and JSON"
    )
    compile_parser.add_argument("--input", required=True)
    compile_parser.add_argument("--output", required=True)
    compile_parser.add_argument("--profile", type=int, choices=(64, 96), default=64)
    compile_parser.add_argument("--colors", type=int, default=24)
    compile_parser.add_argument("--dither", action="store_true")
    compile_parser.add_argument(
        "--remove-white-background",
        action="store_true",
        help="opt-in conservative border-connected uniform-white matte",
    )
    compile_parser.add_argument(
        "--source-key", help="opaque 64-hex generation digest (not a credential)"
    )
    compile_parser.add_argument(
        "--preview", help="optional new private nearest-scaled PNG path"
    )
    compile_parser.add_argument(
        "--manifest", help="optional new private bounded JSON path"
    )
    args = parser.parse_args(argv)
    try:
        result = compile_image(
            _read_private(args.input),
            profile=args.profile,
            colors=args.colors,
            dither=args.dither,
            source_key=args.source_key,
            remove_white_background=args.remove_white_background,
        )
        outputs = [(args.output, result.pack)]
        if args.preview:
            outputs.append((args.preview, result.preview_png))
        if args.manifest:
            outputs.append((args.manifest, _json_bytes(result.manifest) + b"\n"))
        _write_private(outputs)
        print("compiled")
        return 0
    except AvatarError as error:
        print(error.code, file=sys.stderr)
        return 2
    except OSError:
        # Do not echo local paths, filenames, credentials or image errors.
        print("local_io_failed", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
