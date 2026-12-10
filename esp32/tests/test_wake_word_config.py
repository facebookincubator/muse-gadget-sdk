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

""""Hey Muse" on the Link voice path (main/wake_word.c): its build and opt-in contract."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(*parts):
    return (ROOT.joinpath(*parts)).read_text()


def code(text):
    """C source without comments."""
    return re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)


def c_function(text, signature):
    start = text.index(signature)
    depth = 0
    for i in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[i], 0)
        if depth == 0:
            return text[start : i + 1]
    raise AssertionError(signature)


class WakeWordConfigTest(unittest.TestCase):
    def test_offered_on_link_voice_but_not_with_ble_audio(self):
        kconfig = read("components", "muse_wakeword", "Kconfig")
        self.assertIn('menu "Muse wake word"\n    depends on MUSE_ENABLED || HOMEHUB_VOICE', kconfig)
        block = kconfig[kconfig.index("config MUSE_WAKEWORD_ENABLE") :]
        block = block[: block.index("help")]
        self.assertIn("depends on MUSE_ENABLED || !MUSE_GADGET_BLE_AUDIO", block)
        self.assertIn("default n", block)
        self.assertNotIn("HOMEHUB_WAKE_WORD", read("main", "Kconfig.projbuild"))

    def test_xvf3800_compiles_it_in_with_the_runner_settings(self):
        config = read("devices", "sdkconfig.seeed-respeaker-xvf3800")
        self.assertRegex(config, r"(?m)^CONFIG_MUSE_WAKEWORD_ENABLE=y$")
        self.assertRegex(config, r"(?m)^# CONFIG_ET_OPTIMIZE_SIZE is not set$")
        self.assertRegex(config, r"(?m)^# CONFIG_ESPNN_DELEGATE_CONSTANTS_TO_PSRAM is not set$")

    def test_link_glue_builds_only_without_the_full_ui(self):
        cmake = read("main", "CMakeLists.txt")
        self.assertRegex(
            cmake,
            r"if\(CONFIG_MUSE_WAKEWORD_ENABLE AND NOT CONFIG_MUSE_ENABLED\)[^\n]*\n(?:\s*#[^\n]*\n)*"
            r"\s*list\(APPEND GADGET_SRCS \"wake_word.c\"\)",
        )
        # The full UI's glue stays inside the MUSE_ENABLED block of components/muse.
        muse = read("components", "muse", "CMakeLists.txt")
        self.assertLess(muse.index("if(CONFIG_MUSE_ENABLED)"), muse.index('"muse_wakeword_glue.c"'))
        self.assertIn("#define VOICE_WAKE_WORD (CONFIG_MUSE_WAKEWORD_ENABLE && !CONFIG_MUSE_ENABLED)",
                      read("main", "voice.c"))

    def test_no_esp_sr_and_no_model_partition(self):
        self.assertNotIn("esp-sr", read("main", "idf_component.yml"))
        self.assertNotIn("model,", read("partitions.csv"))

    def test_listening_starts_off_and_is_kept(self):
        glue = code(read("main", "wake_word.c"))
        init = c_function(glue, "bool wake_word_init(void)")
        self.assertRegex(init, r'atomic_store\(&s_enabled, config_get_str\(KEY_WAKE_WORD.*!strcmp\(buf, "1"\)\)')
        setter = c_function(glue, "void muse_wakeword_set_enabled(bool on)")
        self.assertIn('config_set_str(KEY_WAKE_WORD, on ? "1" : "0")', setter)

    def test_model_is_loaded_only_while_it_can_listen(self):
        # Loaded at boot it took the internal RAM that pairing's TLS needed.
        glue = code(read("main", "wake_word.c"))
        self.assertNotIn("ww_runner_create", c_function(glue, "bool wake_word_init(void)"))
        self.assertEqual(glue.count("ww_runner_create("), 1)
        self.assertIn("ww_runner_create(", c_function(glue, "bool wake_word_start(void)"))
        self.assertIn("ww_runner_destroy(s_runner)", c_function(glue, "void wake_word_stop(void)"))
        voice = code(read("main", "voice.c"))
        wait = c_function(voice, "static wake_wait_t wake_word_wait(void)")
        off, on = wait.index("wake_word_stop()"), wait.index("wake_word_start()")
        self.assertLess(off, on)
        self.assertLess(wait.index("muse_hatch_ready()", off), on)   # paired first
        self.assertLess(on, wait.index("voice_board_mic_start()"))
        for name in ("wake_word_start()", "wake_word_stop()"):
            self.assertEqual(voice.count(name), 1)

    def test_only_gestures_at_the_device_turn_it_on(self):
        glue = code(read("main", "wake_word.c"))
        # One toggle, reached only from the two gestures.
        self.assertEqual(len(re.findall(r"\btoggle_listening\(", glue)), 3)
        toggle = c_function(glue, "bool wake_word_toggle_if_muted(void)")
        self.assertIn("!voice_board_muted()", toggle)
        self.assertIn("toggle_listening(", toggle)
        taps = c_function(glue, "void wake_word_note_mute(bool muted, int64_t now_us)")
        self.assertIn("toggle_listening(", taps)
        self.assertIn("MUTE_TAPS_MS", taps)
        # Mute pressed three times: polled from the dial task, never from a command.
        voice = code(read("main", "voice.c"))
        self.assertIn("wake_word_note_mute(voice_board_muted()", c_function(voice, "static void dial_task(void *arg)"))
        # Nothing writes the mute state, so only its button can make the taps.
        for path in (ROOT / "main").glob("*.c*"):
            self.assertNotIn("XVF3800_GPO_MUTE", path.read_text())
        app = code(read("main", "app.c"))
        double = c_function(app, "static void on_button_double_press(void)")
        self.assertIn("wake_word_toggle_if_muted()", double)
        # Muse can only turn it off.
        disable = c_function(app, "static cJSON *wakeword_disable_command(void)")
        self.assertIn("muse_wakeword_set_enabled(false)", disable)
        self.assertNotRegex(app, r"muse_wakeword_set_enabled\(true\)")

    def test_a_wake_without_speech_sends_nothing(self):
        voice = code(read("main", "voice.c"))
        turn = c_function(voice, "static bool wifi_turn(void)")
        self.assertLess(turn.index("wake_speech_follows()"), turn.index("muse_hatch_turn_begin()"))
        follows = c_function(voice, "static bool wake_speech_follows(void)")
        self.assertIn("CONFIG_MUSE_WAKEWORD_START_TIMEOUT_MS", follows)
        self.assertNotIn("muse_hatch_turn", follows)
        # The speech level is the board's (its overlay may lower it), not a fixed one.
        glue = code(read("main", "wake_word.c"))
        self.assertIn("CONFIG_HOMEHUB_WAKE_SPEECH_RMS", glue)
        self.assertNotIn("MUSE_WAKEWORD_ENERGY_RMS_DEFAULT", glue)
        kconfig = read("main", "Kconfig.projbuild")
        self.assertRegex(kconfig, r"config HOMEHUB_WAKE_SPEECH_RMS\n(?:.*\n)*?\s+default 512\n")

    def test_listening_follows_the_opt_in(self):
        voice = code(read("main", "voice.c"))
        wait = c_function(voice, "static wake_wait_t wake_word_wait(void)")
        self.assertIn("!wake_word_enabled()", wait)
        record = c_function(voice, "static size_t record(bool wake_triggered, size_t *held, bool *released)")
        self.assertIn("if (!wake_word_enabled()) break;", record)
        self.assertIn("CONFIG_MUSE_WAKEWORD_END_SILENCE_MS", record)


if __name__ == "__main__":
    unittest.main()
