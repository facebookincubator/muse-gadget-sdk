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

    def test_only_link_boards_whose_light_shows_listening(self):
        # The ring (or the reSpeaker Lite's LED) shows that it listens; an
        # e-paper Link board such as the Waveshare 1.54G has no such light.
        kconfig = read("components", "muse_wakeword", "Kconfig")
        block = kconfig[kconfig.index("config MUSE_WAKEWORD_ENABLE") :]
        block = block[: block.index("help")]
        self.assertIn(
            "depends on MUSE_ENABLED || HOMEHUB_LED_BACKEND_VOICE_RING || HOMEHUB_LED_BACKEND_RESPEAKER_LITE"
            " || HOMEHUB_LED_BACKEND_XVF3800",
            block,
        )
        status = code(read("main", "led_status.c"))
        self.assertIn("void led_status_set_wake_listening(bool on)", status)
        dark = c_function(status, "static inline rgb_t connected_dark(void)")
        self.assertIn("if (s_wake_listening) return COLOR_LISTENING;", dark)
        self.assertEqual(status.count("COLOR_GREEN : connected_dark()"), 2)   # the ring boards and the XVF3800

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

    def test_listening_starts_off_and_is_kept_as_the_full_ui_keeps_it(self):
        glue = code(read("main", "wake_word.c"))
        init = c_function(glue, "bool wake_word_init(void)")
        self.assertIn("atomic_store(&s_enabled, muse_settings_wakeword_on());", init)
        # The full UI's own key (components/muse/muse_settings.c): off unless set.
        reader = c_function(glue, "bool muse_settings_wakeword_on(void)")
        self.assertIn("nvs_open(MUSE_SETTINGS_NS, NVS_READONLY", reader)
        self.assertIn("nvs_get_u8(h, MUSE_SETTINGS_KEY_WAKEWORD, &on) != ESP_OK) on = 0", reader)
        writer = c_function(glue, "static bool store_wakeword(bool on)")
        self.assertIn("nvs_set_u8(h, MUSE_SETTINGS_KEY_WAKEWORD, 1) : nvs_erase_key(h, MUSE_SETTINGS_KEY_WAKEWORD)", writer)
        self.assertIn("(void)store_wakeword(on);", c_function(glue, "void muse_settings_set_wakeword_on(bool on)"))
        full = code(read("components", "muse", "muse_settings.c"))
        self.assertIn("nvs_get_u8(s_nvs, MUSE_SETTINGS_KEY_WAKEWORD", full)
        self.assertIn('#define MUSE_SETTINGS_NS "muse"', read("components", "muse", "muse_owner_keys.h"))
        # On takes effect once saved, off at once (with the saving after it).
        # One change at a time, boot's load included, so what's saved and what's live never end up apart.
        locked = c_function(glue, "static bool set_enabled(bool on)")
        self.assertLess(locked.index("set_lock();"), locked.index("set_enabled_locked(on)"))
        self.assertLess(locked.index("set_enabled_locked(on)"), locked.index("set_unlock();"))
        init = c_function(glue, "bool wake_word_init(void)")
        self.assertLess(init.index("set_lock();"), init.index("atomic_store(&s_enabled, muse_settings_wakeword_on());"))
        self.assertLess(init.index("atomic_store(&s_loaded, true);"), init.index("set_unlock();"))
        setter = c_function(glue, "static bool set_enabled_locked(bool on)")
        self.assertIn("if (on && !atomic_load(&s_ready)) return true;", setter)
        self.assertLess(setter.index("store_wakeword(true)"), setter.index("atomic_exchange(&s_enabled, on)"))
        self.assertLess(setter.index("atomic_exchange(&s_enabled, on)"), setter.index("store_wakeword(false)"))
        self.assertIn("(void)set_enabled(on);", c_function(glue, "void muse_wakeword_set_enabled(bool on)"))
        self.assertNotIn("wake_word_on", glue)   # the old Link-only key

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

    def test_only_the_usb_console_turns_it_on(self):
        glue = code(read("main", "wake_word.c"))
        console = c_function(glue, "bool wake_word_console(const char *line)")
        self.assertIn('set_enabled(!strcmp(line, "wake.on"))', console)
        self.assertIn('"@status {\\"board\\":\\"%s\\",\\"device\\":{\\"fw\\":\\"%s\\"},\\"wake_word\\":%s}\\n"', console)
        # Reached only from the USB console's own line reader, which BLE
        # writes never reach (sdk_token_console.h).
        callers = [p.name for p in (ROOT / "main").glob("*.c*") if "wake_word_console(" in code(p.read_text())]
        self.assertEqual(sorted(callers), ["sdk_token_console.c", "wake_word.c"])
        self.assertIn("if (wake_word_console(line)) return true;",
                      c_function(code(read("main", "sdk_token_console.c")), "bool sdk_token_console_command(const char *line)"))
        # No gesture, and nothing on the voice path, turns it on.
        for name in ("app.c", "voice.c", "wake_word.c"):
            self.assertNotIn("wake_word_toggle", code(read("main", name)), name)
            self.assertNotIn("wake_word_note_mute", code(read("main", name)), name)
        self.assertNotIn("muse_wakeword_set_enabled", code(read("main", "voice.c")))
        self.assertEqual(len(re.findall(r"\bset_enabled\(", glue)), 4)   # its definition, the API, wakeword.disable's off and the console
        self.assertIn("return set_enabled(false);", c_function(glue, "bool wake_word_disable(void)"))
        # Muse can only turn it off.
        app = code(read("main", "app.c"))
        disable = c_function(app, "static cJSON *wakeword_disable_command(void)")
        self.assertIn("muse_wakeword_set_enabled(false)", disable)
        self.assertNotRegex(app, r"muse_wakeword_set_enabled\(true\)")
        # The full UI's status says it too, for the web flasher's toggle.
        muse = code(read("components", "muse", "muse_input.c"))
        self.assertIn('muse_settings_wakeword_saved() ? ",\\"wake_word\\":true" : ",\\"wake_word\\":false"', muse)

    def test_listening_arms_when_a_first_setup_commits(self):
        # The voice path's "linked" was read only at boot and at a press, so
        # hands-free listening waited for one of them after a first setup.
        app = code(read("main", "app.c"))
        committed = c_function(app, "static void setup_committed(void)")
        self.assertIn("voice_hatch_refresh();", committed)
        commit = c_function(app, "static bool commit_setup(void)")
        self.assertEqual(commit.count("setup_committed();"), 2)   # both kinds of setup
        self.assertNotIn("s_setup_gen", commit)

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

    def test_a_cancel_stops_a_note_still_going_up(self):
        # Muse's session asks before each part of a note, after what each read brought in, and
        # before its last, whether it may go on (a cancel, or its guard: a hands-free note's
        # listening turned off), so nothing more goes even with parts queued behind a slow
        # upload (test_muse_voice_note), and a part read as listening turned off is never sent.
        session = code(read("components", "muse", "muse_chat_session.cpp"))
        note = c_function(session, "static bool record_note(void)")
        self.assertEqual(note.count("if (!note_goes_on()) {"), 3)
        self.assertLess(note.index("if (!note_goes_on()) {"), note.index("xStreamBufferReceive("))
        self.assertLess(note.rindex("if (!note_goes_on()) {"), note.index("send_note_part(true)"))
        # Both hands-free paths set the guard right after the note starts.
        voice = code(read("main", "voice.c"))
        self.assertLess(voice.index("muse_hatch_turn_begin();"), voice.index("muse_hatch_turn_guard(wake_word_turn_wanted)"))
        full = c_function(code(read("components", "muse", "muse_voice.c")), "static void go_live(void)")
        self.assertLess(full.index("muse_hatch_turn_begin();"), full.index("muse_hatch_turn_guard(wake_note_wanted)"))
        # wakeword.disable that couldn't be saved isn't reported as done.
        app = code(read("main", "app.c"))
        disable = c_function(app, "static cJSON *wakeword_disable_command(void)")
        self.assertIn("if (!wake_word_disable()) {", disable)
        self.assertIn('command_error("not_saved"', disable)

    def test_listening_follows_the_opt_in(self):
        voice = code(read("main", "voice.c"))
        wait = c_function(voice, "static wake_wait_t wake_word_wait(void)")
        self.assertIn("!wake_word_enabled()", wait)
        record = c_function(voice, "static size_t record(bool wake_triggered, size_t *held, bool *released)")
        self.assertIn("if (wake_triggered && !wake_word_turn_wanted()) break;", record)
        self.assertIn("CONFIG_MUSE_WAKEWORD_END_SILENCE_MS", record)


if __name__ == "__main__":
    unittest.main()
