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

"""Weak symbols in components/muse. A weak default satisfies the link on its own, so a firmware's strong definition in
an archive member nothing else needs is never pulled in, and the default silently wins. A hook the firmware defines
in its own files is a required strong symbol behind a Kconfig option (no default when it's on) or a setter; each weak
symbol left is one whose strong definition sits in a file the build links for other reasons, and says why here."""

import os
import re
import shlex
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
CC = shlex.split(os.environ.get('CC', 'cc'))

# The weak symbols left, and why each can't lose to a strong definition the link leaves out.
LEFT = {
    'board_rendering': 'the e-ink UI asks the board; the reTerminal Sticky defines it in its board file, which the '
                       'build links for the board functions it needs, in the component linked whole (WHOLE_ARCHIVE)',
    'muse_lcd_bands_video_met': 'muse_lcd_bands.c, linked for the band driver the board uses; boards without it '
                                'have no video timing to report',
    'muse_ui_notify_low_battery': 'muse_home.c, linked by the UI for the home; builds without a home show nothing',
    'muse_ui_notify_low_battery_owned': 'the same (muse_home.c); without a home it falls back to the plain hook',
    'muse_ptest_board_stop': 'each power-test board file, linked for the board functions with no default',
    'muse_ptest_board_run_active': 'the same',
    'muse_ptest_board_charging_supported': 'the same',
    'muse_ptest_board_charging': 'the same',
    'muse_ptest_board_console_flush': 'the same',
    'muse_ptest_board_console_write': 'the same',
    'muse_ptest_board_console_init': 'the same',
    'muse_ptest_board_console_getc': 'the same',
    'muse_pixel_working_accent': "the avatar's muse_pixel.c, linked for the drawing it always does; optional for "
                                 'your own avatar (tools/muse/AVATAR_RECIPE.md)',
    'muse_pixel_set_background': 'the same',
    'muse_pixel_cell_rgb565': 'the same (a weak reference: absent, the UI draws from its own cell cache)',
    'muse_mosaico_iris_start': 'components_mosaico/muse_mosaico_iris, a component linked whole (WHOLE_ARCHIVE) when '
                               'the Mosaico iris overlay adds it',
    'noise_core_x25519_selftest': "a weak reference noise_core forces into the link (-u) in every build whose console "
                                  'has the command',
    'muse_voice_call_save': 'weak only with CONFIG_MUSE_REALTIME_VOICE_SAVED_CALL off, as no firmware defines it '
                            'then; on, there is no default',
    'muse_voice_call_load': 'the same',
}

WEAK = re.compile(r'__attribute__\s*\(\([^)]*\bweak(_import)?\b|^\s*#\s*pragma\s+weak\b')
CALL = re.compile(r'\b([A-Za-z_]\w*)\s*\(')
PRAGMA = re.compile(r'#\s*pragma\s+weak\s+([A-Za-z_]\w*)')


def weak_symbols():
    found = {}
    for path in sorted(MUSE.rglob('*')):
        if path.suffix not in ('.c', '.cpp', '.h') or not path.is_file():
            continue
        for n, line in enumerate(path.read_text(errors='replace').splitlines(), 1):
            if WEAK.search(line):
                pragma = PRAGMA.search(line)
                names = [pragma.group(1)] if pragma else \
                    [m for m in CALL.findall(line) if m not in ('__attribute__', 'weak', 'weak_import', 'unused')]
                found.setdefault(names[0] if names else '?', []).append('%s:%d' % (path.relative_to(ROOT), n))
    return found


def between(source, starts, end):
    """The source from the first of starts that's there up to (not including) end."""
    i = min(source.index(s) for s in starts if s in source)
    return source[i:source.index(end, i)]


def build(*commands):
    for command in commands:
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(' '.join(map(str, command)) + '\n' + result.stdout + result.stderr)


class WeakSymbols(unittest.TestCase):
    def test_each_weak_symbol_left_is_one_the_link_cant_lose(self):
        found = weak_symbols()
        self.assertEqual(sorted(set(found) - set(LEFT)), [], {k: found[k] for k in set(found) - set(LEFT)})
        self.assertEqual(sorted(set(LEFT) - set(found)), [], 'no longer weak: drop it from LEFT')

    def test_the_firmwares_restart_hooks_link_from_any_of_its_files(self):
        # With CONFIG_MUSE_SETTINGS_RESTART_HOOKS, the firmware's last reset and restart, alone in an archive member
        # nothing else needs, are linked and used; without them the image doesn't link. Off, the defaults.
        source = (MUSE / 'muse_settings_ui.c').read_text()
        block = between(source, ("/* ---- The firmware's last reset and restart", '/* Why the chip last reset'),
                        '/* ---------- navigation ---------- */')
        prelude = r'''
#include <stdio.h>
typedef enum { ESP_RST_UNKNOWN, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT,
               ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_SDIO, ESP_RST_USB,
               ESP_RST_JTAG, ESP_RST_EFUSE, ESP_RST_PWR_GLITCH, ESP_RST_CPU_LOCKUP } esp_reset_reason_t;
static __attribute__((unused)) esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_SW; }
typedef enum { MUSE_RESTART_CONSOLE } muse_restart_why_t;
static __attribute__((unused)) void muse_restart_soon(muse_restart_why_t why) { (void)why; puts("default restart"); }
const char *muse_settings_ui_last_reset(void);
void muse_settings_ui_restart(void);
'''
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / 'firmware.c').write_text(
                '#include <stdio.h>\n'
                'const char *muse_settings_ui_last_reset(void) { return "firmware reset"; }\n'
                'void muse_settings_ui_restart(void) { puts("firmware restart"); }\n')
            (out / 'main.c').write_text(
                '#include <stdio.h>\nconst char *muse_settings_ui_last_reset(void);\n'
                'void muse_settings_ui_restart(void);\n'
                'int main(void) { puts(muse_settings_ui_last_reset()); muse_settings_ui_restart(); return 0; }\n')
            (out / 'ui.c').write_text(prelude + block)
            warn = ['-std=c11', '-Wall', '-Wextra', '-Werror']
            build([*CC, *warn, '-c', str(out / 'firmware.c'), '-o', str(out / 'firmware.o')],
                  ['ar', 'rcs', str(out / 'libfirmware.a'), str(out / 'firmware.o')],
                  [*CC, *warn, '-c', str(out / 'main.c'), '-o', str(out / 'main.o')])
            for hooks in (True, False):
                build([*CC, *warn, f'-DCONFIG_MUSE_SETTINGS_RESTART_HOOKS={int(hooks)}', '-c', str(out / 'ui.c'),
                       '-o', str(out / 'ui.o')])
                for firmware in (True, False):
                    with self.subTest(hooks=hooks, firmware=firmware):
                        binary = out / ('ui_%d_%d' % (hooks, firmware))
                        linked = subprocess.run([*CC, str(out / 'main.o'), str(out / 'ui.o'),
                                                 *([str(out / 'libfirmware.a')] if firmware else []), '-o',
                                                 str(binary)], capture_output=True, text=True)
                        if hooks and not firmware:
                            self.assertNotEqual(linked.returncode, 0, "linked without the firmware's hooks")
                            for symbol in ('muse_settings_ui_last_reset', 'muse_settings_ui_restart'):
                                self.assertIn(symbol, linked.stdout + linked.stderr)
                            continue
                        self.assertEqual(linked.returncode, 0, linked.stderr)
                        ran = subprocess.run([str(binary)], capture_output=True, text=True)
                        want = 'firmware reset\nfirmware restart\n' if hooks else 'Restart\ndefault restart\n'
                        self.assertEqual(ran.stdout, want)

    def test_a_program_with_more_than_one_board_says_which_builds_use_wifi(self):
        # The home's Wi-Fi icon follows the build; the simulator, with every board in one program, sets it per board.
        source = (MUSE / 'muse_home.c').read_text()
        block = between(source, ("/* The board's Muse build uses Wi-Fi",), 'static void build_battery(')
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            (out / 'home.c').write_text('#include <stdbool.h>\n' + block)
            (out / 'main.c').write_text(
                '#include <assert.h>\n#include <stdbool.h>\n#include <stdlib.h>\n'
                'bool muse_home_wifi_build(void);\nvoid muse_home_set_wifi_build(bool wifi);\n'
                'int main(int argc, char **argv) {\n'
                '    (void)argc; assert(muse_home_wifi_build() == (atoi(argv[1]) != 0));\n'
                '    muse_home_set_wifi_build(false); assert(!muse_home_wifi_build());\n'
                '    muse_home_set_wifi_build(true); assert(muse_home_wifi_build());\n'
                '    return 0;\n}\n')
            for standalone, wifi in ((0, 1), (1, 0)):
                with self.subTest(standalone=standalone):
                    binary = out / ('home_%d' % standalone)
                    build([*CC, '-std=c11', '-Wall', '-Wextra', '-Werror',
                           f'-DCONFIG_MUSE_GADGET_BLE_STANDALONE={standalone}', str(out / 'home.c'),
                           str(out / 'main.c'), '-o', str(binary)])
                    self.assertEqual(subprocess.run([str(binary), str(wifi)]).returncode, 0)


if __name__ == '__main__':
    unittest.main()
