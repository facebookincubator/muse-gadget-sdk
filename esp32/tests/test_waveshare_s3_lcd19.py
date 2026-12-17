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

"""The Waveshare ESP32-S3-Touch-LCD-1.9's mic read, and the shared Kconfig and
component rules it must not disturb."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
BOARD = MUSE / 'boards/board_waveshare_s3_lcd19.c'


def dependencies():
    """Each managed dependency's name and `if` rules, in file order."""
    deps, current = [], None
    for line in (MUSE / 'idf_component.yml').read_text().splitlines():
        top = re.match(r'^  ([\w./-]+):\s*$', line)
        if top:
            current = (top.group(1), [])
            deps.append(current)
            continue
        rule = re.match(r'^\s+- if:\s*(.+)$', line)
        if rule and current:
            current[1].append(rule.group(1))
    return deps


def function(source, name):
    match = re.search(r"static (?:esp_err_t|void|int) " + name + r"\([^)]*\)\n\{", source)
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


def board_choice():
    """(config name, its depends-on lines) for each MUSE_BOARD choice entry."""
    text = (MUSE / 'Kconfig').read_text()
    choice = text[text.index('choice MUSE_BOARD'):text.index('endchoice')]
    entries = re.split(r'^\s*config (MUSE_BOARD_\w+)\s*$', choice, flags=re.M)[1:]
    return [(name, re.findall(r'^\s*depends on (.+)$', body, flags=re.M))
            for name, body in zip(entries[::2], entries[1::2])]


class WaveshareS3Lcd19(unittest.TestCase):
    def test_no_dependency_is_declared_twice(self):
        names = [name for name, _ in dependencies()]
        self.assertEqual(len(names), len(set(names)), names)

    def test_every_board_is_guarded_by_its_target(self):
        for name, depends in board_choice():
            if name in ('MUSE_BOARD_NONE', 'MUSE_BOARD_BMGR_GENERIC'):
                continue
            with self.subTest(board=name):
                self.assertEqual(len(depends), 1, depends)
                self.assertRegex(depends[0], r'^IDF_TARGET_ESP32\w*$')

    def test_mic_read_removes_dc_and_applies_gain(self):
        board = BOARD.read_text()
        code = r'''
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef int esp_err_t;
typedef void *i2s_chan_handle_t;
typedef void *esp_codec_dev_handle_t;
typedef int esp_codec_dev_type_t;
typedef struct audio_codec_data_if_t audio_codec_data_if_t;
#define ESP_OK 0
#define ESP_CODEC_DEV_OK 0
#define ESP_CODEC_DEV_READ_FAIL -5
#define pdMS_TO_TICKS(ms) (ms)
#define MIC_GAIN_OFFSET_DB 0
static i2s_chan_handle_t s_mic_rx;
static int s_mic_gain_q8 = 256;
static int32_t s_mic_dc[2];
static int16_t feed[2];
static size_t short_by;
static esp_err_t i2s_channel_read(i2s_chan_handle_t h, void *dst, size_t size, size_t *got, int ticks)
{
    (void)h; (void)ticks;
    int16_t *s = dst;
    for (size_t i = 0; i < size / 2; i++) s[i] = feed[i & 1];
    *got = size - short_by;
    return ESP_OK;
}
''' + function(board, 'mic_read') + function(board, 'set_mic_gain') + r'''
int main(void)
{
    int16_t buf[512];
    /* A constant offset on each slot is tracked and taken off. */
    feed[0] = 1000; feed[1] = -800;
    for (int n = 0; n < 40; n++) assert(mic_read(NULL, (uint8_t *)buf, sizeof buf) == 0);
    assert(abs(buf[510]) < 8 && abs(buf[511]) < 8);
    /* 30 dB of gain multiplies a step by about 31.6, and clips at full scale. */
    set_mic_gain(NULL, 30);
    assert(s_mic_gain_q8 > 31 * 256 && s_mic_gain_q8 < 32 * 256);
    feed[0] = 1000 + 100; feed[1] = -800 + 2000;
    assert(mic_read(NULL, (uint8_t *)buf, 4) == 0);
    assert(buf[0] > 3000 && buf[0] < 3300);
    assert(buf[1] == INT16_MAX);
    /* Negative steps clip at the bottom too, at the most gain Muse allows. */
    set_mic_gain(NULL, 36);
    feed[0] = 1000 - 2000; feed[1] = -800 - 2000;
    assert(mic_read(NULL, (uint8_t *)buf, 4) == 0);
    assert(buf[0] == INT16_MIN && buf[1] == INT16_MIN);
    /* A short read is a failure, not a buffer of stale samples. */
    short_by = 2;
    assert(mic_read(NULL, (uint8_t *)buf, sizeof buf) == ESP_CODEC_DEV_READ_FAIL);
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'prog.c'
            path.write_text(code)
            cc = shlex.split(os.environ.get('CC', 'cc'))
            subprocess.run(cc + ['-std=c11', '-Wall', '-Wextra', '-Werror', '-include', 'stdlib.h', str(path),
                                 '-o', str(path.with_suffix('')), '-lm'],
                           check=True, capture_output=True, text=True)
            subprocess.run([str(path.with_suffix(''))], check=True)

if __name__ == '__main__':
    unittest.main()
