# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""The real protocol queue (mg_proto.c) for the device's talk press and staged captures: press ids, owed ends,
queue capacity, local and call capture revocation and the video fps cap. The harness
(mg_press_transport_harness.c) is built once; each test runs one of its named cases in its own process. Synthetic
data only."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_mg_ble import build_harness, codec_build, ROOT, MG, PROTOCOLS  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

HARNESS = Path(__file__).with_name("mg_press_transport_harness.c")


class LocalProtocol(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmp = tempfile.TemporaryDirectory(prefix="mg-press-")
        cls.addClassCleanup(cls.tmp.cleanup)
        srcs, defs, incs = codec_build(False)
        cls.harness = build_harness(
            Path(cls.tmp.name),
            [HARNESS, MG / "mg_proto.c", MG / "mg_linkpol.c", MG / "mg_session.c", MG / "mg_ui.c",
             MG / "mg_queue.c", MG / "mg_route.c", MG / "mg_codec.c", MG / "mg_play.c", MG / "mg_resample.c",
             ROOT / "components/muse_vstream/muse_vstream.c", ROOT / "tests/mg_token_proof_ref.c"],
            defs, [MG, MG / "include", ROOT / "components/muse_vstream/include", PROTOCOLS, *incs],
            extra=sanitizer_flags(), vendor=srcs)

    def run_case(self, case: str, passed: str) -> None:
        r = subprocess.run([str(self.harness), case], text=True, capture_output=True, cwd=self.tmp.name)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn(f"PASS {passed}", r.stdout)

    def test_local_admission(self) -> None:
        self.run_case("local_admission", "local admission: refused without the opt-in or room for the whole "
                      "utterance, and with push-to-talk off, in the owner's live call too")

    def test_local_revocation(self) -> None:
        self.run_case("local_revocation", "local revocation: the opt-in, a new proof, the context and a stale token; "
                      "a lossless hold and a complete drain; the opt-in and the call's consent read once, at "
                      "admission")

    def test_call_consent(self) -> None:
        self.run_case("call_consent", "call-mic consent: none without it, End discards queued call audio, a new value "
                      "revives nothing, a capture under way takes it as the call goes live")

    def test_readiness_loss(self) -> None:
        self.run_case("readiness_loss", "readiness loss: local and call captures retired before restore, ordinary "
                      "capture unchanged")

    def test_push_to_talk_off_and_on(self) -> None:
        self.run_case("ptt_off_on", "push-to-talk off and on in one write: a home capture ends, and so does an "
                      "owner call's, its ends owed once; a press's capture with the call's consent goes on")

    def test_video_fps(self) -> None:
        self.run_case("video_fps", "video fps: an enforced 30 fps cap refuses 31 without replacing the stream; 15, 30 "
                      "and unstated go; unenforced unchanged")

    def test_local_abort(self) -> None:
        self.run_case("local_abort", "local abort: up and stop only after a button_down that left, owed while Control "
                      "is off; only the stop once its up went")

    def test_call_mute(self) -> None:
        self.run_case("call_mute", "call mute of a press: up and stop only after its button_down left; a down queued "
                      "behind a heard press stays unsent; the mute's ends go before the next press's down")

    def test_joining_mute(self) -> None:
        self.run_case("joining_mute", "joining mute: a revoked joining turn sends nothing it held, closes once with up "
                      "and stop, and leaves its press over")

    def test_joining_mic_off(self) -> None:
        self.run_case("joining_mic_off", "joining mic off: the call's Mic going off ends a joining turn and its queued "
                      "audio at the worker's pump, closed once, also after its release, once the call is live and "
                      "when the call's end comes first, on the end's one read of the Mic and with the gadget's end "
                      "request kept; with the Mic on or without the hook the drain goes")

    def test_press_rollback(self) -> None:
        self.run_case("press_rollback", "press rollback: a press whose capture can't start owes exactly what of its "
                      "close went unsent; a late release sends nothing")

    def test_closed_press(self) -> None:
        self.run_case("press_closed", "closed press: one the device closed or the link took sends nothing more at its "
                      "release or rollback")

    def test_held_turns(self) -> None:
        self.run_case("held_turns", "held turns: a dropped held turn takes only its own press's unsent controls; an "
                      "older utterance goes whole; a released one closed before its label goes owes its up and stop, "
                      "also when released before its capture began; one whose press is released before a capture "
                      "that can't begin owes its stop at the rollback; a gesture-only press queued behind one leaves "
                      "nothing open; a second capture held behind one closes with its stop")

    def test_press_close(self) -> None:
        self.run_case("press_close", "press close: one button_up, at its place, also from the close slots of a full "
                      "queue; ids skip any a queued control carries")

    def test_press_and_local_capture(self) -> None:
        self.run_case("press_and_local", "press and local capture: neither starts inside the other's utterance; a "
                      "gesture-only press, tagged or queued while push-to-talk comes on, leaves none open")

    def test_refused_press(self) -> None:
        self.run_case("refused_press", "refused press: the last press's record stays current")

    def test_discarded_press(self) -> None:
        self.run_case("discarded_press", "discarded press: one whose button_down a drop on its way discards is "
                      "refused; one queued after a drop keeps its record")

    def test_proof_answer(self) -> None:
        self.run_case("proof_answer", "proof answer: kept while Control is off, where it still expires; it goes once "
                      "Control is back")

    def test_data_blip(self) -> None:
        self.run_case("data_blip", "data blip: a turn ended with Data unsubscribed owes its up and stop once, never "
                      "its held audio; a staged capture after is admitted")

    def test_stale_reproof(self) -> None:
        self.run_case("stale_reproof", "stale re-proof: a heard stop_mic held past the proof's staleness bound is "
                      "owed and goes once; a staged capture after is admitted")


if __name__ == "__main__":
    unittest.main()
