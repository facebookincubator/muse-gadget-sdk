#!/usr/bin/env python3
# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Compile and install a data-only pixel avatar over the existing USB console.

No token, public image upload, HTTP fetch, avatar generation, firmware rebuild,
or cache formatting. Uses the avatar_pixel library.
"""
import argparse
import base64
import io
import json
import os
from pathlib import Path
import struct
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT))
from avatar_pixel import compile_actions, compile_image, validate_pack  # noqa: E402
from avatar_pixel.compiler import ANIMATION_PROFILES, AvatarError  # noqa: E402
from avatar_pixel.__main__ import _read_private  # noqa: E402
import chat  # noqa: E402


def receive(board, prefix, seconds=10):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        line = board.read_line(end)
        if not line:
            continue
        if '@pixel_export_error ' in line:
            raise RuntimeError(line[line.index('@pixel_export_error '):])
        at = line.find(prefix)
        if at >= 0:
            return line[at + len(prefix):]
    raise TimeoutError('No USB response for ' + prefix)


def generation(board):
    board.write_line('pixel.assets')
    data = json.loads(receive(board, '@pixel_assets '))
    key = data.get('source_key')
    if type(key) is not str or len(key) != 64:
        raise ValueError('Invalid USB generation digest')
    bytes.fromhex(key)
    return key


def read_image(board):
    from PIL import Image
    board.write_line('avatar')
    avatar = json.loads(receive(board, '@avatar '))
    observed_alpha = avatar.get('alpha', False)
    alpha_export = avatar.get('alpha_export')
    if type(observed_alpha) is not bool or (alpha_export is not None and type(alpha_export) is not bool):
        raise ValueError('Invalid avatar alpha capability')
    if alpha_export is False:
        raise RuntimeError('The pixel export feature is not enabled on this gadget')
    # Capability is stable; availability belongs to the actual pinned snapshot.
    # The old alpha observation is used only with transitional/legacy firmware.
    with_alpha = alpha_export is True or observed_alpha
    board.write_line('pixel.image_alpha' if with_alpha else 'pixel.image')
    meta = json.loads(receive(board, '@pixel_image ', 15))
    width, height = meta.get('width'), meta.get('height')
    if type(width) is not int or type(height) is not int or not 1 <= width <= 466 or not 1 <= height <= 466:
        raise ValueError('Image dimensions outside the gadget bound')
    rgb_size = width * height * 2
    alpha_size = meta.get('alpha_bytes', 0)
    if type(alpha_size) is not int or alpha_size not in (0, width * height):
        raise ValueError('Invalid exported alpha size')
    snapshot_alpha = meta.get('alpha_available')
    if snapshot_alpha is not None and type(snapshot_alpha) is not bool:
        raise ValueError('Invalid exported alpha availability')
    if snapshot_alpha is False and alpha_size:
        raise ValueError('Inconsistent exported alpha metadata')
    missing_alpha = (snapshot_alpha is True and not alpha_size) or (
        snapshot_alpha is None and with_alpha and observed_alpha and not alpha_size)
    expected = rgb_size + alpha_size
    if meta.get('bytes') != expected:
        raise ValueError('Invalid exported image size')
    body = bytearray()
    end = time.monotonic() + 150
    while time.monotonic() < end:
        line = board.read_line(end)
        if not line:
            continue
        if '@pixel_export_error ' in line:
            raise RuntimeError('Export invalidated')
        if line == '@pixel_end':
            break
        at = line.find('@pixel_bytes ')
        if at >= 0:
            body.extend(base64.b64decode(line[at + len('@pixel_bytes '):], validate=True))
            if len(body) > expected:
                raise ValueError('Export exceeded its advertised bound')
    else:
        raise TimeoutError('Image export incomplete')
    if len(body) != expected or zlib.crc32(body) != meta.get('crc'):
        raise ValueError('Image export checksum mismatch')
    source_key = generation(board)
    if source_key != meta.get('source_key'):
        raise ValueError('Avatar changed during export; retry with the current image')
    if missing_alpha:
        raise ValueError('The pinned export has alpha; retry using alpha export')
    rgb = bytearray()
    for i, (pixel,) in enumerate(struct.iter_unpack('<H', body[:rgb_size])):
        r, g, b = (pixel >> 11) & 31, (pixel >> 5) & 63, pixel & 31
        rgb.extend(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
        if alpha_size:
            rgb.append(body[rgb_size + i])
    image = Image.frombytes('RGBA' if alpha_size else 'RGB', (width, height), bytes(rgb))
    output = io.BytesIO()
    image.save(output, format='PNG')
    image.close()
    return output.getvalue(), source_key


def private_new(path, data):
    path = Path(path)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, 'wb') as output:
            output.write(data)
            output.flush()
            os.fsync(output.fileno())
    except BaseException:
        path.unlink(missing_ok=True)
        raise


def compile_current(port, output, preview, profile, colors, dither, remove_white_background=False):
    with chat.Board(port) as board:
        status = board.status(timeout=5)
        if not status or not status.get('device', {}).get('link', {}).get('paired'):
            raise RuntimeError('The paired gadget must answer before exporting its image')
        encoded, key = read_image(board)
    result = compile_image(encoded, profile=profile, colors=colors, dither=dither, source_key=key,
                           remove_white_background=remove_white_background)
    private_new(output, result.pack)
    if preview:
        private_new(preview, result.preview_png)
    print(json.dumps({key: result.manifest[key] for key in ('width', 'height', 'palette_count', 'total_size')}, sort_keys=True))


def compile_action_sources(port, output, preview, action_specs, profile, colors, dither,
                           frame_ms, once, loop, remove_white_background=False):
    action_inputs = {}
    for spec in action_specs:
        name, separator, path = spec.partition('=')
        if not separator or not name or not path:
            raise AvatarError('invalid_action_input')
        action_inputs.setdefault(name, []).append(_read_private(path))
    with chat.Board(port) as board:
        status = board.status(timeout=5)
        if not status or not status.get('device', {}).get('link', {}).get('paired'):
            raise RuntimeError('The paired gadget must answer before reading its avatar generation')
        key = generation(board)
    result = compile_actions(
        action_inputs,
        profile=profile,
        colors=colors,
        dither=dither,
        source_key=key,
        frame_ms=frame_ms,
        once=once,
        loop=loop,
        remove_white_background=remove_white_background,
    )
    private_new(output, result.pack)
    if preview:
        private_new(preview, result.preview_png)
    print(json.dumps({
        'format': result.manifest['format'],
        'total_size': result.manifest['total_size'],
        'source_key': result.manifest['source_key'],
        'actions': result.manifest['actions'],
    }, sort_keys=True))


def install(port, path, enable=True):
    with open(path, 'rb') as source:
        pack = source.read(65537)
    meta = validate_pack(pack)
    with chat.Board(port) as board:
        status = board.status(timeout=5)
        if not status or not status.get('device', {}).get('link', {}).get('paired'):
            raise RuntimeError('The paired gadget must answer before installation')
        if generation(board) != meta['source_key']:
            raise ValueError('Avatar generation changed: compile the current avatar first')
        def command(line, prefix='@pixel_install ', timeout=10):
            board.write_line(line)
            if receive(board, prefix, timeout) != 'ok':
                raise RuntimeError('Device rejected the pixel pack or storage is unavailable')
        try:
            command('pixel.begin=%d,%s' % (len(pack), meta['source_key']))
            for offset in range(0, len(pack), 600):
                command('pixel.chunk=%d:%s' % (offset, base64.b64encode(pack[offset:offset + 600]).decode('ascii')))
            command('pixel.commit', timeout=30)
        except BaseException:
            try:
                command('pixel.abort')
            except Exception:
                pass
            raise
        if enable:
            command('pixel.on', prefix='@pixel_setting ')
        board.write_line('pixel')
        print(receive(board, '@pixel '))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    comp = commands.add_parser('compile-current')
    comp.add_argument('--port', required=True)
    comp.add_argument('--output', required=True)
    comp.add_argument('--preview')
    comp.add_argument('--profile', type=int, choices=(64, 96), default=64)
    comp.add_argument('--colors', type=int, default=24)
    comp.add_argument('--dither', action='store_true')
    comp.add_argument('--remove-white-background', action='store_true')
    anim = commands.add_parser('compile-actions', help='compile GIF, APNG, WebP, or ordered image clips for the current avatar')
    anim.add_argument('--port', required=True)
    anim.add_argument('--action', dest='action_specs', action='append', required=True, metavar='NAME=PATH')
    anim.add_argument('--output', required=True)
    anim.add_argument('--preview')
    anim.add_argument('--profile', type=int, choices=ANIMATION_PROFILES, default=48)
    anim.add_argument('--colors', type=int, default=24)
    anim.add_argument('--dither', action='store_true')
    anim.add_argument('--frame-ms', type=int, default=100)
    anim.add_argument('--once', action='append', default=[])
    anim.add_argument('--loop', action='append', default=[])
    anim.add_argument('--remove-white-background', action='store_true')
    inst = commands.add_parser('install')
    inst.add_argument('--port', required=True)
    inst.add_argument('--no-enable', action='store_true', help='Install without changing the selected avatar style')
    inst.add_argument('pack')
    args = parser.parse_args()
    try:
        if args.command == 'compile-current':
            compile_current(args.port, args.output, args.preview, args.profile, args.colors, args.dither,
                            args.remove_white_background)
        elif args.command == 'compile-actions':
            compile_action_sources(args.port, args.output, args.preview, args.action_specs,
                                   args.profile, args.colors, args.dither, args.frame_ms,
                                   args.once, args.loop, args.remove_white_background)
        else:
            install(args.port, args.pack, enable=not args.no_enable)
    except (AvatarError, RuntimeError, ValueError, OSError, TimeoutError, chat.BoardError) as error:
        # No credential or private image content is part of these fixed failures.
        print(str(error), file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
