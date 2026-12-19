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

"""Whole production voice/input/settings C against deterministic, hardware-free fakes."""
import os
import re
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
# Builds with the wake word compiled in (boards with PSRAM, as the option needs).
WAKEWORD_BUILDS = {(1, 1), (0, 1), (1, 0), (3, 0)}
MG = ROOT / 'components/muse_gadget_ble'
FAKE_HEADERS = [
    'esp_attr.h', 'esp_err.h', 'esp_heap_caps.h', 'esp_log.h', 'esp_system.h', 'esp_timer.h',
    'esp_codec_dev.h', 'lvgl.h', 'driver/gpio.h', 'nvs.h', 'nvs_flash.h',
    'freertos/FreeRTOS.h', 'freertos/task.h', 'freertos/queue.h',
    'freertos/idf_additions.h', 'freertos/semphr.h', 'muse_restart.h', 'muse_bootguard.h', 'muse_wdt.h', 'muse_stack.h', 'muse_local_press.h', 'muse_mirror.h',
]


# GNU ld options; Apple's linker has its own spellings (and no -no-pie).
DARWIN = sys.platform == 'darwin'
LINK_GC = ['-Wl,-dead_strip'] if DARWIN else ['-Wl,--gc-sections']
NO_PIE = [] if DARWIN else ['-no-pie']


class StopWatchPTT(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binaries = {}
        # Board 1 is the StopWatch, 2 the AI Passport (low memory), 3 a
        # press-toggle voice-note build, 4 one that resends failed notes. The
        # ble=1 builds: with musegadgets BLE audio, where a press may go to the
        # phone instead.
        # Board 5: a touch board with the phone video view (CONFIG_MUSE_VIDEO), its input only.
        for board, realtime, ble in ((1, 1, 0), (0, 1, 0), (1, 0, 0), (0, 0, 0), (2, 0, 0), (3, 0, 0),
                                     (4, 0, 0), (5, 0, 0), (1, 1, 1), (1, 0, 1), (1, 0, 2)):
            stage = Path(cls.tmp.name) / f'{board}-{realtime}-{ble}'
            stage.mkdir()
            # Byte-identical production units/headers. No function extraction or
            # source-string assertions: the same control flow as firmware runs.
            for source in MUSE.glob('*.h'):
                shutil.copyfile(source, stage / source.name)
            for name in ('muse_voice.c', 'muse_input.c', 'muse_settings.c'):
                shutil.copyfile(MUSE / name, stage / name)
            # Independent UI/core workers can validate against the agreed header
            # before integration. Normal runs always use this checkout's header.
            api_header = os.environ.get('MUSE_PTT_API_HEADER')
            if api_header:
                shutil.copyfile(api_header, stage / 'muse_voice_call.h')
            shutil.copyfile(ROOT / 'tests/muse_ptt_ui_fakes.h', stage / 'muse_ptt_ui_fakes.h')
            for name in FAKE_HEADERS:
                path = stage / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text('#include "muse_ptt_ui_fakes.h"\n')
            (stage / 'sdkconfig.h').write_text(
                '#pragma once\n'
                f'#define CONFIG_MUSE_BOARD_M5STACK_STOPWATCH {int(board == 1)}\n'
                f'#define CONFIG_MUSE_BOARD_M5STACK_STOPWATCH_FAMILY {int(board == 1)}\n'
                f'#define CONFIG_MUSE_BOARD_AI_PASSPORT {int(board == 2)}\n'
                f'#define CONFIG_MUSE_REALTIME_VOICE {realtime}\n'
                # The firmware's per-call hooks: the StopWatch's call build only (muse_ptt_handsfree_hook.c).
                f'#define CONFIG_MUSE_REALTIME_VOICE_CALL_HOOKS {int(board == 1 and realtime == 1 and not ble)}\n'
                f'#define CONFIG_MUSE_VOICE_NOTE_TOGGLE {int(board == 3)}\n'
                f'#define CONFIG_MUSE_VOICE_SESSION {int(board in (1, 3, 4) or realtime)}\n'
                f'#define CONFIG_SPIRAM {int(board in (1, 3, 4) or realtime)}\n'
                f'#define CONFIG_MUSE_RESEND_NOTES {int(board == 4)}\n'
                f'#define CONFIG_MUSE_SOUND_PLAY {int(board in (1, 3))}\n'
                '#define CONFIG_MUSE_RESEND_NOTES_MAX 3\n'
                '#define CONFIG_MUSE_RESEND_NOTES_KB 1024\n'
                '#define CONFIG_MUSE_DEFAULT_VOLUME 20\n'
                f'#define CONFIG_MUSE_BRIGHTNESS_FLOOR {int(board == 1 and realtime == 1 and not ble)}\n'
                f'#define CONFIG_MUSE_GADGET_BLE_AUDIO {int(bool(ble))}\n'
                f'#define CONFIG_MUSE_GADGET_BLE_LIVE_CALL {int(ble == 2)}\n'
                + ('#define CONFIG_MUSE_VIDEO 1\n' if board == 5 else ''))
            ui = (MUSE / 'muse_ui.c').read_text()

            def function(name):
                start = ui.index(f'static void {name}(')
                end = ui.index('{', start) + 1
                depth = 1
                while depth:
                    depth += (ui[end] == '{') - (ui[end] == '}')
                    end += 1
                return ui[start:end] + '\n'

            # The tick's body may sit in its own function (timed under CONFIG_MUSE_PERF).
            body = function('frame_tick_body') if 'static void frame_tick_body(' in ui else ''
            (stage / 'muse_ptt_frame.inc').write_text(body + function('frame_tick'))
            kinds = ('voice',) if ble else ('input',) if board == 5 else ('voice', 'input', 'settings', 'frame')
            for kind in kinds:
                source = ROOT / f'tests/muse_ptt_{kind}_harness.c'
                out = stage / kind
                command = [*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11',
                           '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                           '-Wno-unused-variable', '-Wno-unused-function',
                           '-ffunction-sections', '-fdata-sections', *LINK_GC,
                           '-g', '-O1', *sanitizer_flags(),
                           *NO_PIE, '-include', str(ROOT / 'tests/host_compat.h'),
                           '-I', str(stage),
                           '-I', str(MG / 'include'),   # header-only helpers muse_voice.c takes (mg_loud1s.h)
                           str(source)]
                if kind in ('voice', 'input'):
                    command.append(str(MUSE / 'muse_mic_ring.c'))   # the real ring state (input: the bench's >ring=)
                if kind == 'input':
                    command.append(str(MUSE / 'muse_charged.c'))   # what counts as charged
                if board == 5:
                    command += ['-I', str(ROOT / 'components/muse_vstream/include')]   # muse_video.h's
                if kind == 'voice':
                    command.append(str(MUSE / 'muse_turn_dot.c'))   # the turn dot follows the face's mode
                if kind == 'voice' and (board, realtime) in WAKEWORD_BUILDS:
                    # The wake word paths, with the harness's no-op glue hooks.
                    # The other builds compile them out, as firmware without
                    # the feature does (muse_wakeword_glue.h's inline stubs).
                    command.append('-DCONFIG_MUSE_WAKEWORD_ENABLE=1')
                if kind == 'voice' and realtime:
                    command.append(str(MUSE / 'muse_voice_call_core.c'))
                hook_lib = []
                if kind == 'voice' and (board, realtime, ble) == (1, 1, 0):
                    # The firmware's hook alone in an archive member nothing else references, after everything
                    # (as a component's library links): with the hooks on there's no weak default, so the link
                    # pulls it in; a weak one would satisfy the link and leave it out.
                    hook_obj, hook_ar = stage / 'handsfree_hook.o', stage / 'libhandsfree_hook.a'
                    built = subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Werror',
                                            '-c', str(ROOT / 'tests/muse_ptt_handsfree_hook.c'), '-o', str(hook_obj)],
                                           capture_output=True, text=True)
                    archived = built.returncode or subprocess.run(['ar', 'rcs', str(hook_ar), str(hook_obj)]).returncode
                    if built.returncode or archived:
                        raise AssertionError(built.stdout + built.stderr)
                    hook_lib = [str(hook_ar)]
                if ble:
                    # mg_turn() keeps a count only its log line reads; the fakes' ESP_LOGI drops it.
                    command += ['-Wno-unused-but-set-variable', '-I', str(MG / 'include'),
                                '-I', str(ROOT.parent / 'protocols'), '-I', str(ROOT / 'components/muse_vstream/include'), str(MG / 'mg_route.c')]
                if kind == 'voice':
                    command.append(str(MUSE / 'muse_adpcm.c'))
                    command.append(str(MUSE / 'muse_resend.c'))
                result = subprocess.run([*command, *hook_lib, '-lm', '-o', str(out)], capture_output=True, text=True)
                if result.returncode:
                    raise AssertionError(result.stdout + result.stderr)
                if hook_lib:
                    # Without the firmware's hook the link fails, naming it: no default stands in for it.
                    cls.handsfree_unlinked = subprocess.run([*command, '-lm', '-o', str(stage / 'voice_nohook')],
                                                            capture_output=True, text=True)
                cls.binaries[(kind, board, realtime) + ((ble,) if ble else ())] = out
                if kind == 'input' and (board, realtime) == (1, 1):
                    # The same input, a test image (MUSE_NO_PERSON): injected input takes every person gate.
                    tb = stage / 'input_tb'
                    result = subprocess.run([*command, '-DCONFIG_MUSE_GADGET_TEST_BUILD=1', '-lm', '-o', str(tb)],
                                            capture_output=True, text=True)
                    if result.returncode:
                        raise AssertionError(result.stdout + result.stderr)
                    cls.binaries[('input_tb', board, realtime)] = tb
                    # With the cable mirror (CONFIG_MUSE_MIRROR): muse_input_inject() enabled.
                    mirror = stage / 'input_mirror'
                    result = subprocess.run([*command, '-DCONFIG_MUSE_MIRROR=1', '-lm', '-o', str(mirror)],
                                            capture_output=True, text=True)
                    if result.returncode:
                        raise AssertionError(result.stdout + result.stderr)
                    cls.binaries[('input_mirror', board, realtime)] = mirror

    def run_case(self, kind, scenario, board=1, realtime=1, ble=0):
        key = (kind, board, realtime) + ((ble,) if ble else ())
        result = subprocess.run([str(self.binaries[key]), str(scenario)],
                                capture_output=True, text=True, timeout=10,
                                env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                                     'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    # main's voice scenarios carried into muse_ptt_voice_harness.c are 100 +
    # main's numbers (141-149, 164-169, 185-215): the call scenarios are 41-51 and 60-78.
    def test_failed_notes_make_room_by_dropping_the_oldest(self):
        self.run_case('voice', 210, board=4, realtime=0)

    def test_failed_notes_retry_quietly_until_they_land(self):
        self.run_case('voice', 211, board=4, realtime=0)

    def test_refused_or_unacknowledged_notes_are_not_sent_again(self):
        for scenario in (212, 213):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, board=4, realtime=0)

    def test_a_note_is_kept_after_the_release_only_if_muse_cannot_have_it(self):
        self.run_case('voice', 214, board=4, realtime=0)

    def test_a_full_resend_queue_does_not_refuse_a_press(self):
        self.run_case('voice', 215, board=4, realtime=0)

    def test_an_owner_change_drops_the_saved_notes(self):
        self.run_case('voice', 216, board=4, realtime=0)

    def test_a_note_begun_for_an_earlier_account_never_streams_to_the_next(self):
        self.run_case('voice', 217, board=4, realtime=0)

    def test_a_saved_note_picked_before_an_account_change_never_goes(self):
        self.run_case('voice', 218, board=4, realtime=0)

    def test_a_sound_play_clip_is_queued_for_its_owner_and_session(self):
        # Played whole; refused while another waits, muted, for an earlier owner or a session that has gone, or
        # with no speaker or voice task (288). An owner change (289) or the same owner's switch to another VM
        # (296) drops one still queued.
        for scenario in (288, 289, 296):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, board=1, realtime=0)

    def test_a_sound_play_clip_plays_from_the_voice_loop_once_a_client_is_idle(self):
        # Through voice_task: played at its idle pass (251), after a late reply from Muse waiting then (237), and
        # on from where it stopped after one arriving during it (238); on a musegadgets BLE build it waits for a
        # client's reply to end before claiming the speaker (250), and a reply starting at the claim (232) or
        # during the clip (239) keeps the speaker or is held while the clip stops for it, never cut short,
        # refused or played over, the clip going on after it (239). Every chunk is written under the claim.
        for scenario in (251, 237, 238):
            for realtime in (0, 1):
                with self.subTest(scenario=scenario, realtime=realtime):
                    self.run_case('voice', scenario, board=1, realtime=realtime)
        # A chirp's (235) or the bench loopback's (236) claim in the same pass pauses a Live call's reply for that
        # sound only, never for the clip; the loopback plays under its claim.
        for scenario in (250, 232, 235, 236, 239):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, board=1, realtime=0, ble=1)

    def test_a_talk_press_during_the_reply_that_stopped_a_clip_stops_it_for_good(self):
        # A late reply from Muse stops the clip; a tap of the talk key while it plays: the clip never goes on (241).
        for realtime in (0, 1):
            with self.subTest(realtime=realtime):
                self.run_case('voice', 241, board=1, realtime=realtime)

    def test_a_sound_play_clip_wakes_a_dark_screen_and_shows_its_icon_until_it_ends(self):
        # The screen lit and held lit through every chunk with the sound icon up and no caption; afterwards the
        # usual timeout runs (242).
        for realtime in (0, 1):
            with self.subTest(realtime=realtime):
                self.run_case('voice', 242, board=1, realtime=realtime)

    def test_a_press_in_a_realtime_call_stops_a_waiting_clip(self):
        self.run_case('voice', 245, board=1, realtime=1)

    def test_a_call_starting_drops_a_waiting_clip(self):
        # A clip behind a client's reply with a hands-free call kept for the loop (264), and one put back
        # behind the reply that stopped it, the call asked for while that reply plays (265): the call takes
        # the speaker and the sound is gone by the time it starts, so neither plays after it. A kept call
        # that can't start, Wi-Fi off, leaves the sound to play after the reply (266), and one
        # queued once a call is under way still waits the call out (267).
        for scenario in (264, 265, 266, 267):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, board=1, realtime=1, ble=1)

    def test_a_call_asked_for_that_cant_start_leaves_a_waiting_clip(self):
        # On an idle speaker: the call decides first, and the sound plays whole after it (268).
        self.run_case('voice', 268, board=1, realtime=1, ble=1)

    def test_a_clip_sits_out_a_call_waiting_for_wifi(self):
        # Wi-Fi napping: the call gets its ten seconds first (298, it never starts and the sound plays whole
        # after it; 299, Wi-Fi returns inside the wait and the starting call drops the sound).
        for scenario in (298, 299):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, board=1, realtime=1, ble=1)

    def test_a_call_starting_at_a_press_settles_a_clips_tail_first(self):
        # No hold gate before a realtime call: hands-free by the firmware's hook (300) or push-to-talk (301),
        # none of the clip's settle goes up as call audio. A barge-in's drain in record() counts too (302).
        self.run_case('voice', 300, board=1, realtime=1)
        self.run_case('voice', 301, board=1, realtime=1)
        self.run_case('voice', 302, board=1, realtime=0)

    def test_a_clips_settle_reaches_neither_the_wake_detector_nor_its_note(self):
        # The detector hears nothing of the settle and the room again after it (303); a seeded wake note's
        # first fresh chunk comes after the settle's reads (304).
        self.run_case('voice', 303, board=1, realtime=0)
        self.run_case('voice', 304, board=1, realtime=0)

    def test_a_talk_press_stopping_a_clip_leaves_its_tail_out_of_the_note(self):
        # The press is held through its gate; the clip's tail and the mic's buffered reads aren't pre-roll (280),
        # with press-to-toggle notes (281) and for a press in the clip's last chunk (282) too.
        self.run_case('voice', 280, board=1, realtime=0)
        self.run_case('voice', 281, board=3, realtime=0)
        self.run_case('voice', 282, board=1, realtime=0)

    def test_a_clips_settle_neither_outlasts_it_nor_waits_for_the_hold(self):
        # A phone's reply after the clip doesn't stretch the clip's settle into the next press (283); a press
        # already past its hold still has the clip's tail settled first (284).
        self.run_case('voice', 283, board=1, realtime=0)
        self.run_case('voice', 284, board=1, realtime=0)

    def test_a_clips_settle_gives_way_to_a_failing_mic_and_a_clients_capture(self):
        # A press's gate gives up on the clip's settle when the mic fails (285); a client's capture after the
        # clip takes its tail, so the next press keeps all its own reads (286).
        self.run_case('voice', 285, board=1, realtime=0)
        self.run_case('voice', 286, board=1, realtime=0, ble=1)

    def test_a_waking_press_after_a_clip_leaves_its_tail_out_of_the_note(self):
        # The screen put to sleep during a clip, then a waking press held: the clip's tail is settled first (287).
        self.run_case('voice', 287, board=1, realtime=0)

    def test_a_phone_live_call_starting_drops_the_sound(self):
        # The hook stops a playing clip for good and drops a waiting one (269); muse_call.c calls it as a call
        # really starts (connecting or live), not when one is only asked for.
        self.run_case('voice', 269, board=1, realtime=0)
        # With the Live call compiled in (ble=2): a proven phone call holds the sound, an unproven one doesn't.
        self.run_case('voice', 269, board=1, realtime=0, ble=2)
        call = (MUSE / 'muse_call.c').read_text()
        start = call.index('static void set_phase(')
        body = call[start:call.index('\n}\n', start)]
        starts = body.index('if (starts) {')
        self.assertIn('muse_voice_clip_call_started();', body[starts:])
        # muse_call.c itself isn't host-compiled: the unproven mark gates the drop, read raw because the phase
        # isn't stored yet, and an unproven call leaves no ended tail.
        self.assertIn('if (!(atomic_load(&s_call) & MUSE_CALL_WORD_UNPROVEN)) {', body[starts:body.index('muse_voice_clip_call_started();', starts)])
        self.assertIn('if (!muse_call_unproven()) {\n                s_ended_us = now_us();', body)

    def test_an_unproven_call_proven_drops_the_sound(self):
        # An unproven central's call (connecting) keeps a sound asked for before it; once the phone reports it proven
        # (live), it's the owner's call and the sound goes, as for one that starts proven. muse_call.c's own
        # client_state() and set_phase() with the real call word (muse_call_lock.h) and phone states; the rest is
        # stubbed, as muse_call.c isn't host-compiled whole.
        call = (MUSE / 'muse_call.c').read_text()

        def function(head):
            start = call.index('\n' + head + '\n{') + 1   # the definition, not a forward declaration
            return call[start:call.index('\n}\n', start) + 3]

        heads = ('static muse_call_phase_t call_phase(void)', 'static void call_store_phase(muse_call_phase_t phase)',
                 'static void call_store_unproven(bool unproven)',
                 'const char *muse_call_phase_name(muse_call_phase_t phase)',
                 'static void set_phase(muse_call_phase_t phase)', 'bool muse_call_unproven(void)',
                 'bool muse_call_owner_active(void)', 'static void client_state(uint8_t state, bool unproven)')
        harness = r"""
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "muse_call.h"
#include "muse_call_backstop.h"
#include "muse_call_lock.h"
#include "muse_call_video_met.h"
#include "mgcommands.h"
#define CONFIG_MUSE_SOUND_PLAY 1
#define CONFIG_MUSE_VIDEO 0
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define BANNER_ENDED_MS 1500
#define BANNER_PROBLEM_MS 3000
#define BANNER_SETUP_MS 5000
#define BANNER_SETUP "setup"
enum { MUSE_PASS_WHY_PHONE_CALL };
static atomic_uint s_call;
static volatile int64_t s_ended_us, s_live_us;
static muse_call_timers_t s_timers;
static volatile uint32_t s_close_gen;
static volatile bool s_check_volume;
static bool s_hinted;
static volatile uint8_t s_held_state;
static int64_t s_held_us;
static int drops;
static void muse_voice_clip_call_started(void) { drops++; }
static int64_t now_us(void) { return 1000000; }
static void muse_lcd_bands_video_met(uint32_t *f, uint32_t *m, uint32_t *g, uint32_t *gm) { *f = *m = *g = *gm = 0; }
static void vstats_edge(void) {}
static void muse_subs_call_end(void) {}
static bool muse_state_asleep(void) { return false; }
static void muse_state_set_asleep(bool asleep) { (void)asleep; }
static void muse_state_poke(void) {}
static bool muse_passcode_locked(void) { return false; }
static void muse_passcode_request_keypad(int why) { (void)why; }
static void mg_ble_live_call_held(bool held) { (void)held; }
static void mg_ble_live_call(bool on) { (void)on; }
static int mg_ble_live_call_failure_reason(void) { return 0; }
static void held_teardown(void) {}
static bool ui_stream_on(void) { return false; }
static void finish(const char *banner, int ms, const char *why) { (void)banner; (void)ms; (void)why; }
static void client_state(uint8_t state, bool unproven);
""" + ''.join(function(h) for h in heads) + r"""
int main(void)
{
    client_state(mg_live_call_state_connecting, true);
    printf("unproven connecting: %s, owner %d, drops %d\n", muse_call_phase_name(call_phase()),
           muse_call_owner_active(), drops);
    client_state(mg_live_call_state_live, false);
    printf("proven live: %s, owner %d, drops %d\n", muse_call_phase_name(call_phase()), muse_call_owner_active(),
           drops);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            shutil.copyfile(MUSE / 'muse_call.h', stage / 'muse_call.h')   # beside the stand-ins for its UI headers
            (stage / 'lvgl.h').write_text('typedef struct lv_obj_t lv_obj_t;\n')
            (stage / 'muse_touch.h').write_text('typedef struct muse_touch_gesture muse_touch_gesture_t;\n')
            (stage / 'call.c').write_text(harness)
            out = stage / 'call'
            built = subprocess.run([*shlex.split(os.environ.get('CC', 'cc')), '-std=gnu11', '-Wall', '-Werror',
                                    '-Wno-unused-function', '-g', *sanitizer_flags(), '-I', str(stage),
                                    '-I', str(MUSE), '-I', str(ROOT.parent / 'protocols'), str(stage / 'call.c'),
                                    '-o', str(out)], capture_output=True, text=True)
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(out)], capture_output=True, text=True, timeout=10)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertEqual(ran.stdout.splitlines(), ['unproven connecting: connecting, owner 0, drops 0',
                                                   'proven live: live, owner 1, drops 1'])

    def test_a_capture_and_a_late_reply_in_one_chunk_take_the_capture_first(self):
        self.run_case('voice', 263, board=1, realtime=0, ble=1)

    def test_a_power_off_drops_a_waiting_clip_even_if_it_fails(self):
        self.run_case('voice', 259, board=1, realtime=0)
        # A download finishing during the shutdown wait is refused too (305).
        self.run_case('voice', 305, board=1, realtime=0)

    def test_a_call_or_a_press_while_a_sound_downloads_refuses_it(self):
        # A phone's Live call or a talk press starting after sound.play was asked for, before its sound is ready (307).
        self.run_case('voice', 307, board=1, realtime=0)

    def test_a_mute_as_a_clip_is_queued_refuses_it(self):
        self.run_case('voice', 257, board=1, realtime=0)
        # One undone again inside that window refuses it too (306).
        self.run_case('voice', 306, board=1, realtime=0)

    def test_a_mute_undone_within_one_chunk_stops_a_clip_for_good(self):
        self.run_case('voice', 255, board=1, realtime=0)

    def test_a_press_as_a_clip_hands_over_to_a_reply_stops_it_for_good(self):
        self.run_case('voice', 247, board=1, realtime=0)

    def test_a_talk_press_stops_a_waiting_clip_at_the_press(self):
        self.run_case('voice', 249, board=1, realtime=1)

    def test_a_mute_reaches_a_waiting_clip_from_its_listeners(self):
        # The speaker settings' listener (muse_app.c) and face-down quiet (muse_motion.c) tell the voice task
        # (muse_voice_clip_mute_changed, scenario 244), so a mute stops a waiting clip whatever loop runs.
        app = (MUSE / 'muse_app.c').read_text()
        for case in ('    case MUSE_SETTING_VOLUME:', '    case MUSE_SETTING_SPEAKER:'):
            body = app[app.index(case):]
            body = body[:body.index('break;')]
            self.assertIn('muse_voice_clip_mute_changed();', body)
        motion = (MUSE / 'muse_motion.c').read_text()
        self.assertIn('if (quiet && !was_quiet) {\n        muse_voice_clip_mute_changed();', motion)

    def test_a_clients_capture_stops_a_waiting_clip(self):
        self.run_case('voice', 246, board=1, realtime=0, ble=1)

    def test_a_clip_puts_up_no_caption(self):
        self.run_case('voice', 248, board=1, realtime=0)

    def test_a_sound_play_clip_for_an_ended_session_frees_its_slot(self):
        self.run_case('voice', 243, board=1, realtime=0)

    def test_a_mute_while_a_reply_holds_a_stopped_clip_stops_it_for_good(self):
        self.run_case('voice', 244, board=1, realtime=0, ble=1)

    def test_a_sound_play_clip_waits_out_a_long_reply(self):
        # A client's reply the clock jumps 31 s inside (233, BLE build): a clip queued behind it plays whole
        # after it, and one stopped for it goes on from its fourth chunk, as one queued during a 35 s reply
        # over Wi-Fi plays after it (234).
        self.run_case('voice', 233, board=1, realtime=0, ble=1)
        for realtime in (0, 1):
            with self.subTest(realtime=realtime):
                self.run_case('voice', 234, board=1, realtime=realtime)

    def test_a_sound_play_clip_stops_between_chunks(self):
        # A talk press (left queued for the loop), a mute, an owner change, a shutdown, a failed write, a
        # switch to another VM or a face-down quiet (290-294, 297, 240); on a musegadgets BLE build a client's
        # capture (295). Cut off for good, not queued again, and the speech chain's tail is dropped, not played.
        for scenario in (290, 291, 292, 293, 294, 297, 240):
            for realtime in (0, 1):
                with self.subTest(scenario=scenario, realtime=realtime):
                    self.run_case('voice', scenario, board=1, realtime=realtime)
        self.run_case('voice', 295, board=1, realtime=0, ble=1)

    def test_another_hand_set_account_drops_the_saved_notes(self):
        # Another hand-set token (Settings, phone setup) or none: muse_settings.c tells Muse before the new token can
        # be read (MUSE_SETTING_ACCOUNT, tests/muse_settings_reset_harness.c), and muse_app.c's listener drops the
        # saved notes (scenario 216's muse_voice_notes_forget()) and the latest reply (test_muse_watcher_controls).
        app = (MUSE / 'muse_app.c').read_text()
        case = app[app.index('    case MUSE_SETTING_ACCOUNT:'):]
        self.assertTrue(case.startswith('    case MUSE_SETTING_ACCOUNT:\n        muse_account_forget();'))
        forget = app[app.index('void muse_account_forget(void)\n{'):]
        forget = forget[:forget.index('\n}\n')]
        self.assertIn('muse_voice_notes_forget();', forget)
        self.assertIn('muse_review_forget();', forget)

    def test_reply_ring_advances_without_rewinding_across_messages(self):
        for board, realtime in ((1, 1), (0, 1), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 143, board=board, realtime=realtime)

    def test_reply_ring_clears_on_incomplete_error_and_interruption(self):
        for scenario in (144, 145, 146):
            self.run_case('voice', scenario)

    def test_wake_word_press_that_interrupts_a_reply_stays_synthetic(self):
        # Otherwise the next turn treats it as a finger: on live-call PTT
        # boards a held call with the mic open and no release coming.
        for board, realtime in ((1, 1), (0, 1)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 190, board=board, realtime=realtime)

    def test_stray_wake_word_edges_never_shape_a_button_note(self):
        for board, realtime in ((1, 1), (0, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 169, board=board, realtime=realtime)

    def test_recorder_cap_tells_the_wake_word_glue(self):
        # The recorder's cap counts the seed and admission audio, so it can
        # end a hands-free turn before the core's own cap: the glue must hear.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 168, board=board, realtime=realtime)

    def test_short_wake_word_turn_never_starts_a_call(self):
        # Disabling listening right after a hands-free start posts a
        # synthetic release: that's a short note, never tap-to-call. A turn
        # that can't qualify (e.g. a capture error) just ends.
        for board, realtime in ((0, 1), (1, 1), (1, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 187, board=board, realtime=realtime)

    def test_wake_word_turn_is_admitted_at_once_and_a_press_takes_it_over(self):
        for board, realtime in ((1, 1), (0, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 192, board=board, realtime=realtime)
                self.run_case('voice', 193, board=board, realtime=realtime)

    def test_wake_word_note_ends_at_its_release_in_toggle_builds(self):
        self.run_case('voice', 167, board=3, realtime=0)

    def test_wake_word_seed_is_at_most_one_second(self):
        # The pre-roll seed is the only audio from before a detection that
        # can leave the device.
        for board, realtime in ((1, 1), (1, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 194, board=board, realtime=realtime)

    def test_wake_word_note_continues_past_the_seed_without_a_gap(self):
        # The wake task trails the voice task: the chunks already tapped past
        # the seed's end follow the seed, then live reads, each once.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 195, board=board, realtime=realtime)

    def test_finger_owns_a_hands_free_note_against_a_racing_release(self):
        # Endpointing read its input before the press and posts a release
        # after it: the note must run on until the finger lets go.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 196, board=board, realtime=realtime)

    def test_turning_listening_off_sends_nothing_more(self):
        # Off after admission: no turn opens. Off while recording: the note
        # is dropped, even with listening already back on. Off while a note
        # is still uploading: no more goes, no commit, nothing kept.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 201, board=board, realtime=realtime)
                self.run_case('voice', 200, board=board, realtime=realtime)
                self.run_case('voice', 204, board=board, realtime=realtime)

    def test_turning_listening_off_stops_a_note_already_uploading(self):
        # A hands-free note's guard, which Muse's session asks before each part
        # (test_muse_voice_note), says no once listening is off: nothing more
        # of it goes, even once its end is queued.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 205, board=board, realtime=realtime)

    def test_turning_listening_off_leaves_a_note_the_button_took_over(self):
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 203, board=board, realtime=realtime)

    def test_wake_word_note_with_lost_audio_ends_unsent(self):
        # Sustained overload overwrote part of the audio after the seed: the
        # turn ends before anything goes, rather than sending a note with a hole.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 197, board=board, realtime=realtime)

    def test_stale_press_takes_nothing_over_from_a_hands_free_note(self):
        # A press the input queue's overflow invalidated must not take the
        # note over (its release would be ignored too, leaving a 15 s note).
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 198, board=board, realtime=realtime)

    def test_rejected_hands_free_turns_free_their_buffer(self):
        # Each overload rejection frees the recording buffer, across
        # consecutive attempts through the voice loop.
        for board, realtime in ((1, 1), (1, 0), (3, 0)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 188, board=board, realtime=realtime)

    def test_wake_word_note_does_not_repeat_the_idle_pre_roll(self):
        # The seed already ends at the speech start; the idle ring covers
        # the same audio and would play it twice.
        for board, realtime in ((1, 1), (0, 1)):
            with self.subTest(board=board, realtime=realtime):
                self.run_case('voice', 191, board=board, realtime=realtime)

    def test_reply_completion_is_visible_but_ptt_still_interrupts(self):
        self.run_case('voice', 143)
        self.run_case('voice', 147)

    def test_release_tail_is_sample_bounded_even_with_fast_reads(self):
        self.run_case('voice', 22)

    def test_failed_tail_reads_cannot_extend_release_deadline(self):
        self.run_case('voice', 23)

    def test_note_preserves_buffered_order_and_streams_fresh_pcm_exactly(self):
        # PSRAM PCM, low-memory 320 ms pre-roll, low-memory 120 ms pre-roll.
        for board in (1, 0, 2):
            for scenario in (160, 161, 162, 163):
                with self.subTest(board=board, scenario=scenario):
                    self.run_case('voice', scenario, board=board, realtime=0)

    def test_toggle_note_ignores_release_and_sends_on_second_press(self):
        self.run_case('voice', 164, board=3, realtime=0)

    def test_toggle_note_shorter_than_the_minimum_is_not_sent(self):
        for scenario in (165, 186):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, board=3, realtime=0)

    def test_toggle_note_still_sends_at_the_recording_limit(self):
        self.run_case('voice', 166, board=3, realtime=0)

    def test_toggle_waking_press_only_wakes(self):
        self.run_case('voice', 185, board=3, realtime=0)

    def test_toggled_note_blocks_menu_and_sleep(self):
        self.run_case('input', 23, board=3, realtime=0)

    def test_blue_shutdown_hold_and_remote_end_cancel_capture_tail(self):
        for scenario in (24, 25, 26, 27):
            self.run_case('voice', scenario)

    def test_call_now_starts_a_hands_free_call_on_any_board(self):
        for scenario in (79, 80, 81):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario)
                self.run_case('voice', scenario, board=0)

    def test_a_call_asked_for_during_a_voice_note_reply_stops_it_and_starts(self):
        for scenario in (87, 88, 89, 90):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario)
                self.run_case('voice', scenario, board=0)

    def test_a_call_asked_for_from_any_task_wakes_for_it(self):
        self.run_case('input', 25)

    def test_a_call_asked_for_waits_for_the_note_to_reach_muse(self):
        self.run_case('voice', 92)

    def test_a_call_asked_for_starts_while_the_voice_task_rests(self):
        self.run_case('voice', 93)
        self.run_case('voice', 93, board=0)

    def test_a_muted_echo_cancelled_call_keeps_the_mic_open_through_a_reply(self):
        self.run_case('voice', 96)

    def test_a_call_asked_for_on_a_locked_gadget_asks_for_the_passcode(self):
        self.run_case('voice', 95)

    def test_a_hands_free_barge_in_takes_the_reply_off_the_screen(self):
        self.run_case('voice', 94)

    def test_a_call_asked_for_takes_the_speaker_from_a_client(self):
        self.run_case('voice', 79, ble=1)

    def test_a_call_asked_for_while_a_saved_note_is_due_starts(self):
        self.run_case('voice', 85)
        self.run_case('voice', 85, board=0)

    def test_a_call_asked_for_while_wifi_naps_waits_for_it_bounded(self):
        for scenario in (219, 220, 222, 223, 224, 225, 226, 227, 228, 229):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario)

    def test_a_barge_in_flush_lifts_the_talker_gate_at_once(self):
        self.run_case('voice', 221)
        self.run_case('voice', 221, board=0)

    def test_echo_cancelled_board_calls_full_duplex(self):
        for scenario in (82, 83, 84):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario)
                self.run_case('voice', scenario, board=0)

    def test_new_down_closes_old_tail_before_opening_new_press(self):
        self.run_case('voice', 28)

    def test_full_outer_queue_fails_call_closed_and_requires_fresh_press(self):
        for scenario in (30, 31, 32, 33, 34):
            self.run_case('voice', scenario)

    def test_speaking_avatar_level_cannot_decay_into_listening_meter(self):
        self.run_case('frame', 1)

    def test_live_mic_not_speaker_and_interrupt_release_hold_errors(self):
        self.run_case('voice', 1)

    def test_down_up_down_up_in_one_poll(self):
        self.run_case('voice', 2)

    def test_remote_end_clears_ui(self):
        self.run_case('voice', 3)

    def test_shutdown_requests_end(self):
        self.run_case('voice', 4)

    def test_legacy_press_hangs_up(self):
        self.run_case('voice', 5, board=0)

    def test_release_during_startup(self):
        self.run_case('voice', 6)

    def test_end_wait_is_bounded(self):
        self.run_case('voice', 7)

    def test_waking_tap_preserves_next_press(self):
        self.run_case('voice', 8)

    def test_waking_hold_does_not_upload_preroll(self):
        self.run_case('voice', 9)

    def test_ui_labels_hints_and_modes(self):
        self.run_case('voice', 10)

    def test_poweroff_only_signals_until_voice_task_closes_tail_once(self):
        self.run_case('voice', 11)

    def test_default_ptt_bypasses_entire_note_path(self):
        self.run_case('voice', 20)

    def test_interrupting_saved_note_preserves_release_into_call(self):
        self.run_case('voice', 0)

    def test_waking_hold_prefix_excludes_stale_idle_audio(self):
        self.run_case('voice', 17)

    def test_release_during_wake_threshold_discards_capture(self):
        self.run_case('voice', 18)

    def test_waking_capture_failure_never_reuses_stale_chunk(self):
        self.run_case('voice', 19)

    def test_shutdown_rejects_new_admission(self):
        self.run_case('voice', 16)

    def test_held_call_press_does_not_leave_a_pending_call(self):
        self.run_case('input', 10)

    def test_consumer_plays_three_seconds_before_delayed_stop_ended_event(self):
        self.run_case('voice', 141)

    def test_ptt_call_asks_again_when_muse_drops_the_input(self):
        self.run_case('voice', 29)

    def test_ptt_call_new_press_clears_the_ask_again_caption(self):
        self.run_case('voice', 230)

    def test_ptt_call_asks_again_mid_hold(self):
        self.run_case('voice', 231)

    def test_hands_free_transcript_starts_speaking_before_audio(self):
        self.run_case('voice', 49)

    def test_hands_free_working_keeps_the_mic_open(self):
        self.run_case('voice', 149)

    def test_goodbye_tail_drains_bounded_and_yellow_interrupts(self):
        for scenario in (12, 13, 14):
            self.run_case('voice', scenario)

    def test_new_call_after_remote_end_has_fresh_ui(self):
        self.run_case('voice', 15)

    def test_note_mode_persists_without_changing_other_board_defaults(self):
        for board, realtime in ((1, 1), (0, 1), (1, 0)):
            self.run_case('settings', 1, board=board, realtime=realtime)

    def test_mic_gain_kept_and_console_words(self):
        # A stored Settings gain boots as stored, a fresh NVS at the default; mic.gain? /
        # mic.gain=N parse and clamp.
        for board, realtime in ((1, 1), (0, 1)):
            self.run_case('settings', 2, board=board, realtime=realtime)

    def test_bench_volume_is_ram_only(self):
        # Bench and test mutes are RAM-only. vol=N on
        # muse_settings.c never writes NVS, a reboot comes back at the saved volume, vol=saved restores
        # it, a user's or the app's change ends it and is saved over the saved values; the boot's
        # restore from NVS notifies nothing; the word's grammar and answers (muse_vol_word.h).
        for board, realtime in ((1, 1), (0, 1)):
            self.run_case('settings', 3, board=board, realtime=realtime)

    def test_brightness_floor_is_10_unless_the_device_sets_its_own(self):
        # The StopWatch build here has CONFIG_MUSE_BRIGHTNESS_FLOOR and sets 1; the others keep 10.
        for board, realtime in ((1, 1), (0, 1), (1, 0)):
            self.run_case('settings', 4, board=board, realtime=realtime)

    def test_legacy_aux_sleep_wake_double_and_long_press(self):
        for scenario in (1, 2, 3):
            self.run_case('input', scenario)

    def test_stopwatch_blue_hangs_up_in_call_and_pending_call(self):
        # The StopWatch's dedicated speaker button (blue with calls on), through
        # the production dedicated_buttons() path.
        for scenario in (4, 5, 6):
            self.run_case('input', scenario)
        for scenario in (5, 6):
            self.run_case('input', scenario, board=0)
            self.run_case('input', scenario, realtime=0)

    def test_pending_call_mark_cleared_by_waking_tap_and_rest_only(self):
        for scenario in (35, 36, 37, 38, 39, 40):
            self.run_case('voice', scenario)
            self.run_case('voice', scenario, board=0)

    def test_stopwatch_hangup_fails_closed_and_survives_sleep_and_power(self):
        for scenario in (11, 12, 13, 14):
            self.run_case('input', scenario)
        for scenario in (11, 12):
            self.run_case('input', scenario, board=0)

    def test_talk_quick_tap_wake_menu_pairing_and_lock(self):
        # Locked by the passcode, a talk press opens the keypad and is dropped.
        self.run_case('input', 7)

    def test_a_talk_press_applies_the_lock_after_5_min_dark(self):
        # "After 5 min" lapsed with the screen dark, before the UI's tick: the press itself locks and opens the keypad.
        self.run_case('input', 24)
        self.run_case('input', 24, board=0)

    def test_an_injected_aux_key_never_confirms_a_prompt_that_armed_after_it(self):
        # A Nordic UART line's key=aux queued before the setup prompt armed, taken by the input task after: on a
        # release image it confirms nothing (checked where the press is used, aux_key), and with no prompt up it
        # presses as before; the wired console's key=aux confirms; a test image confirms both.
        self.run_case('input', 30)
        self.run_case('input', 31)
        self.run_case('input', 30, board=0)
        self.run_case('input_tb', 30)
        self.run_case('input_tb', 31)

    def test_a_press_over_a_prompt_under_the_video_view_closes_it_then_one_press_confirms(self):
        # The covered prompt confirms nothing, but no press is lost to it: the first closes the view, with the talk
        # key talking or at Screen only, and the next press after the prompt is on show confirms.
        self.run_case('input', 40, board=5, realtime=0)

    def test_at_screen_only_the_talk_key_never_ends_or_takes_a_talk_the_screen_holds(self):
        # The S3 1.75C's top key at Settings > Talk "Screen only": pressed and let go while the screen holds talk, it
        # neither ends that turn nor takes it over; its own press from before the change still ends at its release.
        self.run_case('input', 41)

    def test_at_screen_and_button_the_control_that_handed_over_the_turn_ends_nothing(self):
        # Settings > Talk "Screen and button": the key let go after the screen's hold took its turn ends nothing, nor
        # does the screen's lift after the key took the screen's; the turn ends at its holder's release.
        self.run_case('input', 42)

    def test_a_talk_press_the_update_takes_ends_the_turn_another_control_holds(self):
        # The update's confirm prompt over a face hold's turn (a board's MUSE_BTN_TALK_HELD): the talk key's press is
        # the update's and ends the held turn; its release is the update's too. Nothing stays open.
        self.run_case('input', 43)

    def test_a_face_hold_on_the_finger_the_home_already_talks_for_is_no_second_turn(self):
        # The home's hold region talks, and the board's face hold matures on the same finger: one turn, one end.
        self.run_case('input', 44)

    def test_a_screen_release_press_release_between_polls_leaves_no_turn_open(self):
        # The screen's talk let go, touched and let go again between two polls: the turn ends; let go and touched
        # again, still held, the new press takes the turn.
        self.run_case('input', 45)

    def test_a_latched_aux_key_released_and_clicked_between_reads_is_up_after_them(self):
        # A PMU aux key held, then both edges in one read: up after them, so its next press is a press.
        self.run_case('input', 46)

    def test_an_aux_release_from_before_the_update_card_ends_its_hold(self):
        # A PMU aux key held from before the update's card, let go and clicked on the card in one read: the click is
        # the update's, the release ends the hold (no power-off).
        self.run_case('input', 47)

    def test_an_update_click_during_the_screens_talk_ends_that_turn_and_keeps_no_release(self):
        # The screen's talk holds the turn and the talk key clicks on the update's card: the turn ends, and the key's
        # next turn ends at its own release.
        self.run_case('input', 48)

    def test_a_face_hold_after_an_update_confirm_still_ends_its_turn(self):
        # BOOT confirms an update and stays held, then a face hold takes the turn (Waveshare S3 1.46/1.43C/1.85C
        # talk_by handover): both let go in either order and no talk turn stays open.
        self.run_case('input', 49)

    def test_a_mirrored_aux_event_after_a_talk_tap_leaves_no_turn_open(self):
        # Cable mirror (CONFIG_MUSE_MIRROR): a talk press and release followed by an aux press before one poll
        # opens and closes one turn with no talk held.
        self.run_case('input_mirror', 50)

    def test_display_only_talk_press_never_posts(self):
        self.run_case('input', 22)
        self.run_case('input', 22, board=0)

    def test_blue_call_routing_is_stopwatch_only(self):
        self.run_case('input', 8)
        self.run_case('input', 8, board=0)
        self.run_case('input', 8, realtime=0)

    def test_active_call_prevents_auto_sleep(self):
        # And on USB the screen times out as on battery (no keep-alive).
        self.run_case('input', 9)

    def test_sleep_when_charged(self):
        # USB/battery x charged/not x Always/Never, a held lit screen,
        # the usual timeout after, dark stays dark, the charger's done bit
        # over the percentage, the latch tracked whatever the setting (a
        # switch to Never holds at once mid top-up; only unplug clears it;
        # a failed read keeps it but holds nothing until a good reading
        # on USB, with no plug-in wake), the % fallback's 90/85 hysteresis, a
        # hidden setting, and the USB plug-in wake.
        self.run_case('input', 20)

    def test_dark_panel_hold_talks_from_the_press(self):
        # A held talk key talks from a dark panel, with one press: 400 ms
        # held talks, 150 ms only wakes, and the resting codecs' slow first read
        # never eats the 250 ms threshold (it counts from the press). Every
        # route: the StopWatch's push-to-talk call, a voice note, the BLE client.
        for scenario in (41, 42, 43):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario)
                self.run_case('voice', scenario, board=0)
                self.run_case('voice', scenario, realtime=0)
                self.run_case('voice', scenario, ble=1)
                self.run_case('voice', scenario, realtime=0, ble=1)

    def test_a_press_starts_a_handsfree_call_when_the_firmware_asks(self):
        # muse_voice_call_handsfree() says yes: the press's call is hands-free (no holding, its release doesn't end
        # it, no pre-roll); it says no: push-to-talk, the pre-roll first, as without the hook. A gadget locked by the
        # time the press is decided isn't asked: push-to-talk; nor is a waking tap behind a reply, or a press from
        # the screen (which may turn out a swipe). The talk key's press on a lit screen is hands-free.
        for scenario in (46, 47, 48, 52, 53, 54):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario)
        # The input task posts a screen's talk press as a touch's, a key's not.
        self.run_case('input', 32)

    def test_the_handsfree_hook_has_no_default_with_the_hooks_on(self):
        # The cases above link the firmware's hook from an archive member nothing else references; without it the
        # link fails, naming it (no weak default stands in for a definition the linker left out).
        unlinked = getattr(type(self), 'handsfree_unlinked', None)
        if unlinked is None:
            self.skipTest('the StopWatch call build was not made here')
        self.assertNotEqual(unlinked.returncode, 0, 'linked without the firmware\'s hook')
        self.assertIn('muse_voice_call_handsfree', unlinked.stdout + unlinked.stderr)

    def test_face_and_panel_follow_audio_not_the_open_stream(self):
        # One reply stream per Live call (mgcommands.h): open and silent between
        # replies, no speaking face and no panel hold; each reply's audio brings them, its end ends them.
        self.run_case('voice', 51, ble=1)
        self.run_case('voice', 51, realtime=0, ble=1)

    def test_client_capture_waits_for_the_codecs_to_open(self):
        # The StopWatch on battery: a start_mic right after a wake, while the codecs are still opening,
        # must not end at the first closed read with nothing sent.
        for scenario in (44, 45):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, ble=1)
                self.run_case('voice', scenario, realtime=0, ble=1)


    def test_auto_sleep_only_when_truly_idle(self):
        for board, realtime in ((1, 1), (0, 1), (1, 0)):
            self.run_case('input', 21, board=board, realtime=realtime)

    def test_active_turn_pokes_idle_clock(self):
        # main's voice 42 (#281), carried as 142 in muse_ptt_voice_harness.c.
        for board, realtime in ((1, 1), (0, 1), (1, 0)):
            self.run_case('voice', 142, board=board, realtime=realtime)

    def test_explicit_notes_and_other_boards_keep_notes(self):
        self.run_case('voice', 21)
        self.run_case('voice', 20, board=0)
        self.run_case('voice', 20, realtime=0)


    def test_ble_or_realtime_voice_by_route(self):
        # With musegadgets BLE audio, each press goes the way the route policy
        # says (mg_route.c, the real decision): to the phone over BLE, into the
        # queue for it, nowhere, or Muse's realtime voice over Wi-Fi, which then
        # runs exactly as on a build without BLE (a call on the StopWatch,
        # otherwise a voice note). No route leaves a call mark behind.
        for scenario in range(60, 69):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, ble=1)
                self.run_case('voice', scenario, realtime=0, ble=1)

    def test_release_post_roll_to_the_phone(self):
        # A release keeps capturing ~200 ms, then
        # the last frame, then stop_mic; the ring is up through the post-roll
        # (72). A turn the device ends, at the 15 s cap (67) or the client
        # stopping it (68), stops at once with nothing after button_up. Every
        # capture still ends with stop_mic.
        # A new press 100 ms into a post-roll (73) cuts it: turn 1 ends with
        # its stop_mic, turn 2 starts at once, no refused press, no gap in the
        # mic (its pre-roll holds every read since turn 1's end).
        for scenario in (72, 73, 67, 68):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, ble=1)
                self.run_case('voice', scenario, realtime=0, ble=1)

    def test_barge_in_mutes_the_reply_at_touch_down(self):
        # The barge-in echo rule: a talk
        # press during a reply mutes it at touch-down (the input task's post,
        # before the voice task sees the press), so the pre-roll records none
        # of it. Held (74): no reply sample plays from touch-down on and the
        # turn is claimed at the hold threshold (stop_streaming drop, as
        # before), never resumed. A tap (75): the reply resumes at the tap
        # from the very sample it paused at, nothing claimed. The pause itself
        # (credits, the ring, a call's flush, a client's stop) is
        # test_mg_ble's barge pause case.
        for scenario in (74, 75):
            with self.subTest(scenario=scenario):
                self.run_case('voice', scenario, ble=1)
                self.run_case('voice', scenario, realtime=0, ble=1)


class DuplexGateSetting(unittest.TestCase):
    def test_the_talker_gate_setting_is_shared_atomically(self):
        # muse_voice_set_duplex_gate() is called from any task while the voice task reads it in a call.
        src = (MUSE / 'muse_voice.c').read_text()
        self.assertRegex(src, r'static atomic_bool s_duplex_gate;')
        for use in re.findall(r'[^\n]*\bs_duplex_gate\b[^\n]*', src):
            if 'static atomic_bool s_duplex_gate' not in use:
                self.assertRegex(use, r'atomic_(load|store)\(&s_duplex_gate', use)


if __name__ == '__main__':
    unittest.main()
