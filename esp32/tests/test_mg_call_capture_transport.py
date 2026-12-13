# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Real staged call sender, LC3 encoder, protocol and delayed-output cancellation.

Only board/RTOS glue is faked. Production voice function bodies are extracted
unchanged at test time; mg_proto.c, codec and token-proof reference run natively.
All input is a generated tone; no device, network, account or private media.
"""
from __future__ import annotations

import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from host_sanitizers import sanitizer_flags
from test_mg_ble import MG, PROTOCOLS, ROOT, codec_build, compile_and_run, proof_vectors_header


VOICE_FUNCTIONS = (
    "big_alloc", "gesture", "mg_voice_gesture", "mg_voice_press_down", "mg_voice_press_up",
    "mg_voice_press_abandon", "mg_voice_press_close", "mg_voice_claim_turn", "mg_voice_begin",
    "begin", "queue_out", "mg_voice_audio",
    "mg_voice_end", "end_live", "local_capture_lease",
    "mg_voice_handsfree_lease", "mg_voice_call_capture_lease",
    "mg_voice_handsfree_cancel", "mg_voice_handsfree_send",
)


def function(source: str, name: str) -> str:
    # Match a definition, not the forward declarations in mg_voice.c.
    match = re.search(r"^(?:static )?[\w *]+\b" + re.escape(name) + r"\([^;{]*\)\s*\{", source, re.M)
    if match is None:
        raise AssertionError(f"production definition not found: {name}")
    pos, depth = match.end(), 1
    while depth:
        depth += (source[pos] == "{") - (source[pos] == "}")
        pos += 1
    return source[match.start():pos]


class CallMicTransport(unittest.TestCase):
    def run_transport(self, mode: str) -> str:
        voice = (MG / "mg_voice.c").read_text()
        state = voice[voice.index('static const char *TAG = "mg.voice";'):voice.index("static void *big_alloc(")]
        state += re.search(r"^#define MG_MIC_RATE_HZ .*$", voice, re.M).group(0) + "\n"
        local_start = voice.index("typedef struct {\n    size_t frames;")
        local_end = voice.index("} mg_local_stage_t;", local_start) + len("} mg_local_stage_t;")
        functions = "\n\n".join(function(voice, name) for name in VOICE_FUNCTIONS)
        template = Path(__file__).with_name("mg_call_capture_transport_harness.c.in").read_text()
        driver = template.replace("@VOICE_STATE@", state).replace("@LOCAL_STAGE@", voice[local_start:local_end]) \
                         .replace("@VOICE_FUNCTIONS@", functions)
        self.assertNotRegex(driver, r"@[A-Z_]+@")
        srcs, defs, incs = codec_build(True, lc3_24k=False, opus=False)
        defs += ["CONFIG_MUSE_GADGET_BLE_LOCAL_CAPTURE=1"]
        with tempfile.TemporaryDirectory(prefix="mg-call-capture-") as tmp:
            generated = Path(tmp)
            proof_vectors_header(generated)
            c = generated / "transport.c"
            c.write_text(driver)
            return compile_and_run(
                self,
                [c, MG / "mg_proto.c", MG / "mg_linkpol.c", MG / "mg_session.c", MG / "mg_ui.c",
                 MG / "mg_queue.c", MG / "mg_route.c", MG / "mg_codec.c", MG / "mg_play.c",
                 MG / "mg_resample.c", ROOT / "components/muse_vstream/muse_vstream.c",
                 ROOT / "tests/mg_token_proof_ref.c"],
                defs, [generated, MG, MG / "include", ROOT / "components/muse_vstream/include", PROTOCOLS, *incs],
                vendor=srcs, extra=[*sanitizer_flags(), "-g", "-Wno-unused-function"], args=[mode],
            )

    def test_invalid_admission_and_delayed_revocation_emit_no_audio(self):
        out = self.run_transport("gates")
        self.assertIn("PASS gates: push-to-talk off refuses the lease and the capture in a live owner call, with or "
                      "without a call consent hook; 10 admission refusals with it on and the hook, and 7 "
                      "delayed-output revocations", out)

    def test_real_cancel_discards_old_audio_and_preserves_new_capture(self):
        out = self.run_transport("cancel")
        self.assertIn("PASS cancel: owner predicate and generation, queued discard, manual admission, stale token and "
                      "stale cancel isolation", out)

    def test_new_proof_retires_unsent_manual_call_audio(self):
        out = self.run_transport("reproof")
        self.assertIn("PASS reproof: unsent call audio retired by a new proof; legacy push-to-talk hold unchanged; a "
                      "heard staged utterance's stop_mic still goes; a malformed challenge changes nothing", out)

    def test_a_hold_while_the_owner_call_connects_is_an_ordinary_turn(self):
        out = self.run_transport("joining")
        self.assertIn("PASS joining: a hold while the owner call connects is an ordinary turn, given the call's "
                      "consent or ended as it goes live, and ended when the call is held", out)


if __name__ == "__main__":
    unittest.main()
