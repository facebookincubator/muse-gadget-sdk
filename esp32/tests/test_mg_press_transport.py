# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""The real protocol queue (mg_proto.c) for the device's talk press: owed ends, the close slots, queue capacity and
Control's subscription, with mg_voice.c's own press calls (a refused button_down, a capture that never began) cut
from it into the harness (mg_press_transport_harness.c.in). The harness is built once; each test runs one of its
named cases in its own process. Synthetic data only."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_mg_ble import build_harness, codec_build, ROOT, MG, PROTOCOLS  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

HARNESS = Path(__file__).with_name("mg_press_transport_harness.c.in")


def function(text: str, signature: str) -> str:
    """The definition starting at signature (a line's start), through its closing brace."""
    start = text.index("\n" + signature) + 1
    depth = 0
    for i in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[i], 0)
        if depth == 0:
            return text[start:i + 1]
    raise ValueError(signature)


class PressTransport(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory(prefix="mg-press-")
        cls.addClassCleanup(cls.tmp.cleanup)
        srcs, defs, incs = codec_build(False)
        voice = (MG / "mg_voice.c").read_text()
        harness = Path(cls.tmp.name) / "mg_press_transport_harness.c"
        harness.write_text(HARNESS.read_text().replace("@VOICE@", "\n\n".join(
            function(voice, sig) for sig in ("bool mg_voice_hold(void)", "bool mg_voice_held_begin(void)",
                                             "void mg_voice_press_refused(void)",
                                             "bool mg_voice_begin(mg_route_t route, bool from_client)"))))
        cls.harness = build_harness(
            Path(cls.tmp.name),
            [harness, MG / "mg_proto.c", MG / "mg_linkpol.c", MG / "mg_session.c", MG / "mg_ui.c",
             MG / "mg_queue.c", MG / "mg_route.c", MG / "mg_codec.c", MG / "mg_play.c", MG / "mg_resample.c",
             ROOT / "components/muse_vstream/muse_vstream.c", ROOT / "tests/mg_token_proof_ref.c"],
            defs, [MG, MG / "include", ROOT / "components/muse_vstream/include", PROTOCOLS, *incs],
            extra=sanitizer_flags(), vendor=srcs)

    def run_case(self, case: str, passed: str) -> None:
        r = subprocess.run([str(self.harness), case], text=True, capture_output=True, cwd=self.tmp.name)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn(f"PASS {passed}", r.stdout)

    def test_proof_answer(self) -> None:
        self.run_case("proof_answer", "proof answer: kept while Control is off, where it still expires; it goes once "
                      "Control is back")

    def test_data_blip(self) -> None:
        self.run_case("data_blip", "data blip: a turn ended with Data unsubscribed owes its up and stop once, never "
                      "its held audio; its late release sends nothing; the next press is heard")

    def test_stale_reproof(self) -> None:
        self.run_case("stale_reproof", "stale re-proof: a heard stop_mic held past the proof's staleness bound is "
                      "owed and goes once; a press after is heard")

    def test_close_slots(self) -> None:
        self.run_case("close_slots", "close slots: a turn's button_up and stop_mic wait in the slots kept for them; a "
                      "new button_down and a capture start are refused while they wait; everything goes in order "
                      "after")

    def test_a_refused_press_keeps_an_earlier_presss_held_turn(self) -> None:
        self.run_case("refused_keeps_held_turn", "refused press keeps the held turn: a press that joined an earlier "
                      "press's held turn takes none of it when its button_down is refused")

    def test_a_refused_press_drops_only_its_own_held_turn(self) -> None:
        self.run_case("refused_own_held_turn", "refused press drops its own held turn: one it began goes, nothing "
                      "else")

    def test_a_queued_press_whose_capture_never_began_sends_nothing(self) -> None:
        self.run_case("unbegun_queued", "unbegun press, queued: its button_down goes unsent and its release sends "
                      "nothing")

    def test_a_heard_press_whose_capture_never_began_is_closed(self) -> None:
        self.run_case("unbegun_heard", "unbegun press, heard: closed with its button_up and stop_mic; its release "
                      "sends nothing more")

    def test_a_refused_press_drops_its_bench_guard(self) -> None:
        self.run_case("refused_guard", "refused press drops its bench guard: a press refused at its button_down leaves "
                      "no guard held")

    def test_a_press_released_before_its_capture_failed_sends_nothing(self) -> None:
        self.run_case("unbegun_released", "unbegun press, released first: its button_down and button_up both go "
                      "unsent")

    def test_a_release_after_an_unbegun_press_sends_no_orphan_up(self) -> None:
        self.run_case("unbegun_no_orphan_up", "unbegun press, no orphan up: its release finds no open button_down and "
                      "sends nothing")

    def test_a_heard_press_released_with_data_off_still_sends_its_up(self) -> None:
        self.run_case("up_while_data_off", "up while Data is off: a heard press's release goes on Control; its "
                      "stop_mic and the next press follow")

    def test_a_client_capture_heard_begin_always_gets_its_stop(self) -> None:
        self.run_case("client_stop_kept", "client stop kept: a client capture the client heard begin always gets its "
                      "stop_mic")

    def test_dropping_an_empty_held_turn_keeps_the_staleness_bound(self) -> None:
        self.run_case("held_take_keeps_stale", "held turn dropped keeps the staleness bound: earlier held output still "
                      "goes stale")

    def test_a_release_after_an_unbegun_press_respects_a_queued_close(self) -> None:
        self.run_case("orphan_up_queued_close", "orphan up, queued close: a release after an unbegun press finds the "
                      "last queued press closed")

    def test_a_release_in_a_subscription_blip_waits_behind_its_queued_down(self) -> None:
        self.run_case("queued_down_release_blip", "queued down, release in a blip: the release waits behind its "
                      "button_down and goes in order")

    def test_a_held_turn_taken_leaves_no_deadline_it_armed(self) -> None:
        self.run_case("held_take_no_foreign_deadline", "held turn taken leaves no deadline it armed: a later capture "
                      "runs past it")

    def test_four_waiting_ends_keep_their_capture_levels(self) -> None:
        self.run_case("four_levels", "four levels: four stop_mics waiting at once each keep their capture level")

    def test_a_held_turn_taken_after_a_match_leaves_no_bound(self) -> None:
        self.run_case("held_take_after_match", "held turn taken after a match: no bound is left once the earlier output "
                      "may go")

    def test_a_held_turn_taken_after_a_challenge_leaves_the_earlier_bound(self) -> None:
        self.run_case("held_take_challenge_during", "held turn taken, challenge during it: the earlier output keeps the "
                      "bound the challenge gave it")

    def test_a_release_with_control_off_waits_without_rounds(self) -> None:
        self.run_case("release_control_off", "release with Control off: its up waits without the worker's rounds and "
                      "goes once Control is back")

    def test_a_heard_release_goes_without_the_proof(self) -> None:
        self.run_case("release_unproven", "release unproven: a heard gesture-only press's up goes without the proof")

    def test_an_unbegun_press_leaves_no_staleness_bound_when_nothing_waits(self) -> None:
        self.run_case("unbegun_disarms", "unbegun press disarms: nothing left waiting leaves no staleness bound for the "
                      "next capture")

    def test_a_gesture_behind_an_owed_up_goes_without_the_proof(self) -> None:
        self.run_case("unproven_down_behind_owed_up", "unproven down behind an owed up: it goes after the up without "
                      "the proof")

    def test_gestures_gone_before_the_proof_leave_no_staleness_bound(self) -> None:
        self.run_case("gesture_drain_disarms", "gesture drain disarms: gestures gone before the proof leave no staleness "
                      "bound")

    def test_a_press_joining_a_held_turn_is_closed_with_its_stop(self) -> None:
        self.run_case("held_join_unbegun_stop", "held join, unbegun: a held press's button_down is an utterance's, "
                      "closed with its stop_mic")

    def test_a_release_goes_ahead_of_a_waiting_reply(self) -> None:
        self.run_case("release_ahead_of_replies", "release ahead of replies: a release goes at once, ahead of a "
                      "waiting reply")

    def test_audio_after_a_waiting_release_never_overtakes_it(self) -> None:
        self.run_case("release_offset_kept", "release offset kept: audio after a release that had to wait never reaches "
                      "the client ahead of it")

    def test_owed_ends_first(self) -> None:
        self.run_case("owed_ends_first", "owed ends first: a device-ended turn's up and stop go before the next "
                      "press's button_down")


if __name__ == "__main__":
    unittest.main()
