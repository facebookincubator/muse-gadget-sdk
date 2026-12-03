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

import json
import sys
from types import SimpleNamespace

import pytest

from musegadget import wakeword_check as checker


def test_a_library_that_cannot_run_is_an_actionable_failure(monkeypatch):
    def broken():
        raise OSError("synthetic missing symbol")

    monkeypatch.setattr(checker, "_detector_check", broken)
    with pytest.raises(checker.CompatibilityError, match="could not run"):
        checker.check()


class SyntheticDetector:
    """Stands in for the native detector: answers by how the audio was chunked."""

    def __init__(self, fires_on_bytes=None):
        self.fires_on_bytes = fires_on_bytes
        self.closed = False

    def reset(self):
        pass

    def feed(self, pcm):
        return len(pcm) == self.fires_on_bytes

    def close(self):
        self.closed = True


@pytest.mark.parametrize("fires_on_bytes", [None, 1023], ids=["consistent", "chunking_changes_answer"])
def test_check_runs_the_detector_and_passes_only_a_consistent_one(monkeypatch, fires_on_bytes):
    made = []

    def detector():
        made.append(SyntheticDetector(fires_on_bytes))
        return made[-1]

    monkeypatch.setitem(sys.modules, "musegadget.wakeword", SimpleNamespace(
        ResearchWakeWordWarning=UserWarning, WakeWordDetector=detector))
    if fires_on_bytes is None:
        assert checker.check()["ok"] is True
    else:
        with pytest.raises(checker.CompatibilityError, match="differently"):
            checker.check()
    assert len(made) == 1 and made[0].closed


def test_audio_dependencies_checked_without_importing_or_opening_audio(monkeypatch):
    monkeypatch.setitem(sys.modules, "sounddevice", None)
    monkeypatch.setattr(checker.metadata, "version", lambda name: "synthetic")
    monkeypatch.setattr(
        checker.ctypes.util, "find_library", lambda name: "synthetic-portaudio"
    )
    monkeypatch.setattr(
        checker.ctypes, "CDLL", lambda path: SimpleNamespace(Pa_GetVersion=object())
    )
    assert checker.audio_prerequisites()["portaudio_available"] is True

    def missing(path):
        raise OSError("synthetic missing library")

    monkeypatch.setattr(checker.ctypes, "CDLL", missing)
    with pytest.raises(checker.CompatibilityError, match="PortAudio is unavailable"):
        checker.audio_prerequisites()

    def no_package(name):
        raise checker.metadata.PackageNotFoundError(name)

    monkeypatch.setattr(checker.metadata, "version", no_package)
    with pytest.raises(checker.CompatibilityError, match="musegadget\\[voice\\]"):
        checker.audio_prerequisites()


def test_checker_command_emits_structured_success_and_failure(monkeypatch, capsys):
    checked = []

    def check(**options):
        checked.append(options["check_audio"])
        return {"ok": True, "microphone_opened": False}

    monkeypatch.setattr(checker, "check", check)
    assert checker.main(["--check-audio"]) == 0 and checked == [True]
    assert json.loads(capsys.readouterr().out)["microphone_opened"] is False

    def fail(**unused):
        raise checker.CompatibilityError("Synthetic reset mismatch")

    monkeypatch.setattr(checker, "check", fail)
    assert checker.main([]) == 1
    assert json.loads(capsys.readouterr().out) == {
        "ok": False,
        "error": "Synthetic reset mismatch",
    }
