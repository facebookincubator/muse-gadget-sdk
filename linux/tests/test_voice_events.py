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

import asyncio
import base64
import json
import time
import wave
from types import SimpleNamespace

import pytest

from musegadget import voice_call as voice
from musegadget.voice_audio import WavAudio
from musegadget.voice_call import (AudioChunk, InputSuppressed, PlaybackFlushed, ResponseDone,
                                   ResponseStarted, TranscriptDelta, TranscriptDone, VoiceCall,
                                   Working)
from test_streaming import chunk, connected
from test_streaming import response as reply_to
from test_voice_audio import open_audio, playback
from test_voice_call import TONE, Output, admit, hangup, line, next_event
from test_voice_gate import audio, silent_source, speech, turn
from test_voice_lifecycle import wait_until

HALF = TONE[:960]
QUIET = b"\x10\x00" * 480


def created(response_id):
    return {"type": "response.created", "response": {"id": response_id}}


def done(response_id, status="completed"):
    return {"type": "response.done", "response": {"id": response_id, "status": status}}


def said(text):
    return {"type": "response.output_audio_transcript.delta", "event_id": "e", "delta": text}


def transcript(text):
    return {"type": "response.output_audio_transcript.done", "event_id": "e", "transcript": text}


def settled(submission):
    return {"type": "hatch.voice.turn_settled", "response_message_id": submission}


def run_call(script):
    events = []

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await script(vm, media, call, output, events)
            await chunk(vm, media, end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await asyncio.wait_for(task, 2) == "remote_end"

    asyncio.run(asyncio.wait_for(scenario(), 5))
    return events


@pytest.mark.parametrize("observe", [False, True], ids=["audio_only", "observed"])
@pytest.mark.parametrize("words", [said, transcript])
def test_call_keeps_five_seconds_of_held_pcm_with_transcripts(words, observe):
    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic",
                             on_event=[].append if observe else None)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(speech()) + line(created("r1")))
            for _ in range(125):
                await chunk(vm, media, line(audio("p1", TONE)))
            await chunk(vm, media, line(words("Hello")) + line(turn()), end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == TONE * 125

    asyncio.run(asyncio.wait_for(scenario(), 10))


def test_final_speech_plays_in_full_though_every_sleep_wakes_late(monkeypatch):
    # A busy machine wakes each sleep late. Playback keeps time by the clock,
    # so the lateness doesn't add up and the drain at hangup has room for it all.
    async def late(delay, *args):
        await asyncio.sleep(delay + 0.01, *args)

    monkeypatch.setattr(voice, "asyncio", SimpleNamespace(**{**vars(asyncio), "sleep": late}))

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            task = asyncio.create_task(VoiceCall(session, device_id="gadget-synthetic").run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(speech()) + line(created("r1")))
            for _ in range(125):
                await chunk(vm, media, line(audio("p1", TONE)))
            await chunk(vm, media, line(turn()), end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == TONE * 125

    asyncio.run(asyncio.wait_for(scenario(), 20))


def test_a_stalled_loop_catches_up_only_as_far_as_a_bounded_output_holds(monkeypatch):
    # Like LiveAudio: the device plays in real time and holds at most eight frames.
    class Device(Output):
        def __init__(self):
            super().__init__()
            self.queued, self.at, self.dropped = 0.0, time.monotonic(), None

        def drain(self):
            now = time.monotonic()
            self.queued = max(0.0, self.queued - (now - self.at) * voice.SAMPLE_RATE * 2)
            self.at = now

        def write(self, data):
            self.drain()
            self.queued += len(data)
            if self.queued > 8 * voice.FRAME_BYTES:
                raise OSError("audio device playback queue full")
            super().write(data)

        def flush(self):
            self.drain()
            self.dropped = self.queued
            super().flush()

    outputs, stalled = [], []   # the output is made in the loop: asyncio.Event needs one on Python 3.9

    async def sleep(delay, *args):
        if outputs and len(outputs[0].pcm) >= 25 * len(TONE) and not stalled:
            stalled.append(time.sleep(0.6))   # something holds the event loop
        await asyncio.sleep(delay, *args)

    monkeypatch.setattr(voice, "asyncio", SimpleNamespace(**{**vars(asyncio), "sleep": sleep}))

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Device()
            outputs.append(output)
            task = asyncio.create_task(VoiceCall(session, device_id="gadget-synthetic").run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(speech()) + line(created("r1")))
            for _ in range(100):
                await chunk(vm, media, line(audio("p1", TONE)))
            await chunk(vm, media, line(turn()), end=True)
            while len(output.pcm) < 100 * len(TONE) and not task.done():
                await asyncio.sleep(0.05)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"

    asyncio.run(asyncio.wait_for(scenario(), 20))
    assert stalled
    assert outputs[0].dropped < len(TONE)   # the call waited for what the device still held


def play_into_a_sink(monkeypatch, chunks, *, holds, first_callback, behind=0.0):
    """Plays ``chunks`` into an output that reports what it holds, holds at most ``holds`` ms
    and takes 40 ms each 40 ms, first ``first_callback`` s after the first write; playback
    starts ``behind`` s behind its schedule. Returns the PCM played."""
    clock = [1000.0]

    async def sleep(delay, *args):
        clock[0] += delay
        await asyncio.sleep(0)

    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))
    monkeypatch.setattr(voice, "asyncio", SimpleNamespace(**{**vars(asyncio), "sleep": sleep}))
    ms = voice.SAMPLE_RATE * 2 // 1000

    class Sink(Output):
        def __init__(self):
            super().__init__()
            self.queued, self.first, self.taken = 0, None, 0

        def write(self, pcm):
            self.first = self.first or clock[0]
            taken = int((clock[0] - self.first - first_callback) // voice.FRAME_SECONDS) + 1
            self.queued = max(0, self.queued - max(0, taken - self.taken) * voice.FRAME_BYTES)
            self.taken = max(taken, self.taken)
            if self.queued + len(pcm) > holds * ms:
                raise OSError("audio device playback queue full")
            self.queued += len(pcm)
            super().write(pcm)
            return self.queued

    async def scenario():  # VoiceCall needs a running loop on Python 3.9
        call = VoiceCall(None, device_id="gadget-synthetic")
        call._output = sink = Sink()
        call._next_write = clock[0] - behind if behind else 0.0
        for pcm in chunks:
            call._playback.append((pcm, True, "r1"))
            call._playback_bytes += len(pcm)
            call._audible_frames += 1
        task = asyncio.create_task(call._play())
        while len(sink.pcm) < sum(map(len, chunks)) and not task.done():
            await asyncio.sleep(0)
        task.cancel()
        return bytes(sink.pcm)

    return asyncio.run(scenario())


def test_an_output_that_holds_two_frames_gets_them_no_faster_than_it_plays(monkeypatch):
    # Three frames are ready; its first callback comes 41 ms after the first write.
    assert play_into_a_sink(monkeypatch, [TONE] * 3, holds=80, first_callback=0.041) == TONE * 3


def test_mixed_chunks_after_a_stall_never_overfill_an_output_that_holds_80_ms(monkeypatch):
    # 40, 20 and 40 ms chunks, playback a second behind, and the next callback 30 ms away.
    chunks = [TONE, TONE[:len(TONE) // 2], TONE]
    assert play_into_a_sink(monkeypatch, chunks, holds=80, first_callback=0.030, behind=1.0) == b"".join(chunks)


def test_the_hangup_drain_waits_for_quiet_frames_the_output_still_holds(monkeypatch):
    clock = [1000.0]

    async def sleep(delay, *args):
        clock[0] += delay

    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))
    monkeypatch.setattr(voice, "asyncio", SimpleNamespace(**{**vars(asyncio), "sleep": sleep}))

    async def scenario():  # VoiceCall needs a running loop on Python 3.9
        call = VoiceCall(None, device_id="gadget-synthetic")
        call._playing_until = clock[0] - 1   # the last audible frame is long settled
        call._output_until = clock[0] + 2 * voice.FRAME_SECONDS   # two quiet frames still queued
        await call._drain_playback()
        return call._output_until

    output_until = asyncio.run(scenario())
    assert clock[0] >= output_until   # they played before the call hung up


def test_the_hangup_drain_waits_for_a_full_queue_after_what_the_output_holds(monkeypatch):
    clock = [1000.0]

    async def sleep(delay, *args):
        clock[0] += delay

    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))
    monkeypatch.setattr(voice, "asyncio", SimpleNamespace(**{**vars(asyncio), "sleep": sleep}))

    async def scenario():  # VoiceCall needs a running loop on Python 3.9
        call = VoiceCall(None, device_id="gadget-synthetic")
        # Seven frames the output still holds after a catch-up, then five seconds of queue.
        call._output_until = clock[0] + 7 * voice.FRAME_SECONDS
        call._playing_until = (call._output_until + voice.MAX_PLAYBACK_BYTES / (voice.SAMPLE_RATE * 2)
                               + voice.SETTLE_SECONDS)
        await call._drain_playback()
        return call._playing_until

    playing_until = asyncio.run(scenario())
    assert clock[0] >= playing_until   # the last of it played before the call hung up


def test_held_words_have_their_own_byte_and_count_bounds():
    async def scenario():  # VoiceCall needs a running loop on Python 3.9
        call = VoiceCall(None, device_id="gadget-synthetic", on_event=[].append)
        call._reply_gate.event(speech())
        call._reply_gate.event(created("r1"))
        with pytest.raises(ValueError, match="buffer full"):
            call._words(TranscriptDone("r1", "a" * (voice.MAX_HELD_TEXT_BYTES + 1)))
        for _ in range(voice.MAX_HELD_ITEMS):
            call._words(TranscriptDelta("r1", "a"))
        with pytest.raises(ValueError, match="buffer full"):
            call._words(TranscriptDelta("r1", "a"))
        assert len(call._waiting) == voice.MAX_HELD_ITEMS

    asyncio.run(scenario())


def test_empty_transcript_deltas_are_neither_held_nor_delivered():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [speech(), created("r1")] + [said("")] * 50)))
        await chunk(vm, media, line(said("Hi")))
        await wait_until(lambda: len(call._waiting) == 1)
        await chunk(vm, media, b"".join(map(line, [audio("p1", TONE), turn(), said("")])))
        await wait_until(lambda: output.pcm == TONE)

    events = run_call(script)
    assert [event for event in events if isinstance(event, TranscriptDelta)] == [
        TranscriptDelta("r1", "Hi")]


def suppressed(item="current"):
    return {"type": "hatch.voice.input_suppressed", "item_id": item}


def test_only_suppression_of_the_current_input_is_reported_once():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            suppressed(), speech("old"), speech(), suppressed("old"),
            suppressed(None), suppressed(42), suppressed("unknown"),
            created("before"), suppressed(), suppressed(), speech(), suppressed(),
            created("after"), speech("next"), suppressed("next"),
        ])))

    assert run_call(script) == [
        ResponseStarted("before"), InputSuppressed(), ResponseStarted("after"), InputSuppressed(),
    ]


def test_audio_only_call_builds_no_events(monkeypatch):
    built = []

    def observe(event_type):
        def build(*args):
            event = event_type(*args)
            built.append(event)
            return event
        return build

    for event_type in (ResponseStarted, ResponseDone, TranscriptDelta, TranscriptDone,
                       AudioChunk, Working, PlaybackFlushed, InputSuppressed):
        monkeypatch.setattr(voice, event_type.__name__, observe(event_type))

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic")
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, b"".join(map(line, [
                speech("first"), suppressed("first"),
                speech(), created("r1"), said("Hello"), transcript("Hello"),
                audio("p1", TONE), turn(), done("r1"), settled("turn"),
            ])))
            await output.written.wait()
            await call.barge_in()
            await chunk(vm, media, end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == TONE

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert built == []


def test_events_follow_a_reply_and_audio_offsets_count_samples_per_response():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            turn("item-1", "sub-1"), created("r1"), said("Hello "), audio("p1", TONE),
            said("there"), audio("p1", HALF), transcript("Hello there"), done("r1"),
            settled("sub-1"), created("r2"), audio("p2", QUIET), done("r2", "cancelled"),
        ])))
        await wait_until(lambda: len(output.pcm) == len(TONE) + len(HALF) + len(QUIET))

    events = run_call(script)
    assert events == [
        Working(True),
        ResponseStarted("r1"),
        TranscriptDelta("r1", "Hello "),
        AudioChunk("r1", 0, TONE),
        TranscriptDelta("r1", "there"),
        AudioChunk("r1", 960, HALF),
        TranscriptDone("r1", "Hello there"),
        ResponseDone("r1", "completed"),
        Working(False),
        ResponseStarted("r2"),
        AudioChunk("r2", 0, QUIET),
        ResponseDone("r2", "cancelled"),
    ]


def test_audio_keeps_the_response_it_started_in_when_the_next_response_opens():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            created("r1"), audio("p1", TONE), created("r2"), audio("p1", HALF), audio("p2", HALF),
        ])))
        await wait_until(lambda: len(output.pcm) == len(TONE) + 2 * len(HALF))

    assert run_call(script) == [
        ResponseStarted("r1"),
        AudioChunk("r1", 0, TONE),
        ResponseStarted("r2"),
        AudioChunk("r1", 960, HALF),
        AudioChunk("r2", 0, HALF),
    ]


def test_a_response_that_can_still_play_keeps_its_offset_past_the_id_bound():
    tiny = b"\x10\x00" * 2
    legacy = {"type": "response.output_audio.delta", "delta": base64.b64encode(tiny).decode()}
    others = ["r%d" % n for n in range(2, voice.MAX_IDS + 3)]

    async def script(vm, media, call, output, events):
        await chunk(vm, media, line(created("r1")) + line(audio("p1", HALF)))
        await chunk(vm, media, b"".join(line(event) for response_id in others
                                        for event in (created(response_id), legacy)))
        await wait_until(lambda: len(output.pcm) == len(HALF) + len(others) * len(tiny))
        await chunk(vm, media, line(audio("p1", HALF)))
        await wait_until(lambda: len(output.pcm) == 2 * len(HALF) + len(others) * len(tiny))
        assert len(call._audio_offsets) <= voice.MAX_IDS

    chunks = [event for event in run_call(script) if isinstance(event, AudioChunk)]
    assert chunks == [AudioChunk("r1", 0, HALF), *(AudioChunk(response_id, 0, tiny)
                                                   for response_id in others),
                      AudioChunk("r1", 480, HALF)]


def test_zero_keepalive_binds_provider_to_the_response_open_at_first_audio():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            created("r1"), audio("p1", b"\0" * len(TONE)), created("r2"),
            audio("p1", TONE), audio("p2", HALF),
        ])))
        await wait_until(lambda: len(output.pcm) == len(TONE) + len(HALF))

    assert run_call(script) == [
        ResponseStarted("r1"),
        ResponseStarted("r2"),
        AudioChunk("r1", 0, TONE),
        AudioChunk("r2", 0, HALF),
    ]


@pytest.mark.parametrize("observe", [False, True])
def test_held_transcript_does_not_turn_zero_keepalives_into_reply_audio(observe):
    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            events = []
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic",
                             on_event=events.append if observe else None)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(speech()) + line(created("r1")) + line(said("Hello")))
            for _ in range(126):
                await chunk(vm, media, line(audio("p1", b"\0" * len(TONE))))
            await chunk(vm, media, line(turn()), end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == b""
            assert events == ([ResponseStarted("r1"), Working(True),
                               TranscriptDelta("r1", "Hello")] if observe else [])

    asyncio.run(asyncio.wait_for(scenario(), 5))


def test_held_reply_words_and_audio_are_delivered_when_its_turn_confirms_it():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-1"), created("r1"), said("Hi "), audio("p1", TONE),
        ])))
        await wait_until(lambda: bool(call._waiting))
        assert events == [ResponseStarted("r1")]
        await chunk(vm, media, b"".join(map(line, [turn("item-1", "sub-1"), said("there"), audio("p1", HALF)])))
        await wait_until(lambda: len(output.pcm) == len(TONE) + len(HALF))

    assert run_call(script) == [
        ResponseStarted("r1"),
        Working(True),
        TranscriptDelta("r1", "Hi "),
        AudioChunk("r1", 0, TONE),
        TranscriptDelta("r1", "there"),
        AudioChunk("r1", 960, HALF),
    ]


@pytest.mark.parametrize("replacement_pcm", [HALF, b"\0" * len(HALF)], ids=["tone", "quiet"])
def test_replacement_of_a_held_reply_keeps_the_new_responses_transcript(replacement_pcm):
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech(), created("r1"), said("old"), audio("p1", TONE),
            created("r2"), said("Olá"), transcript("Olá"), audio("p2", replacement_pcm), turn(),
        ])))
        await wait_until(lambda: len(output.pcm) == len(replacement_pcm))
        assert output.pcm == replacement_pcm
        await asyncio.sleep(len(replacement_pcm) / (voice.SAMPLE_RATE * 2))

    assert run_call(script) == [
        ResponseStarted("r1"),
        ResponseStarted("r2"),
        Working(True),
        TranscriptDelta("r2", "Olá"),
        TranscriptDone("r2", "Olá"),
        AudioChunk("r2", 0, replacement_pcm),
    ]


def test_a_provider_that_replaces_a_held_one_in_the_same_response_keeps_its_words():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-1"), created("r1"), audio("p1", TONE), said("Hello"), transcript("Hello"),
            audio("p2", HALF), turn("item-1", "sub-1"),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        ResponseStarted("r1"),
        Working(True),
        TranscriptDelta("r1", "Hello"),
        TranscriptDone("r1", "Hello"),
        AudioChunk("r1", 0, HALF),
    ]


def test_a_held_reply_dropped_for_another_callers_turn_says_nothing():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-2"), created("r2"), said("lost "), audio("p2", TONE),
            turn("item-1", "sub-1"), said("words"), transcript("lost words"), done("r2"),
        ])))
        await wait_until(lambda: ResponseDone("r2", "completed") in events)

    assert run_call(script) == [
        ResponseStarted("r2"),
        Working(True),
        ResponseDone("r2", "completed"),
    ]


@pytest.mark.parametrize("dropped", [
    [said("lost "), audio("p2", TONE), turn("item-1", "sub-1")],
    [said("lost "), turn("item-1", "sub-1"), audio("p2", TONE)],
], ids=["audio_held_first", "audio_after_foreign_turn"])
def test_words_of_a_reply_dropped_for_another_callers_turn_stay_dropped_after_the_callers_turn(dropped):
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [speech("item-2"), created("r2")] + dropped + [
            turn("item-2", "sub-2"), transcript("lost words"), audio("p2", TONE),
            created("r3"), audio("p3", HALF), said("kept"),
        ])))
        await wait_until(lambda: output.pcm == HALF and TranscriptDelta("r3", "kept") in events)

    events = run_call(script)
    spoken = (TranscriptDelta, TranscriptDone, AudioChunk)
    assert [event for event in events if isinstance(event, spoken)] == [
        AudioChunk("r3", 0, HALF), TranscriptDelta("r3", "kept")]


def test_a_late_foreign_turn_keeps_the_words_of_the_confirmed_reply_still_playing():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-2"), turn("item-2", "sub-2"), created("r2"), audio("p2", TONE),
            turn("item-1", "sub-1"), said("still "), transcript("still here"), audio("p2", HALF),
            created("r3"), said("not this"), audio("p3", HALF),
        ])))
        await wait_until(lambda: len(output.pcm) == len(TONE) + len(HALF)
                         and ResponseStarted("r3") in events)

    events = run_call(script)
    spoken = (TranscriptDelta, TranscriptDone, AudioChunk)
    assert [event for event in events if isinstance(event, spoken)] == [
        AudioChunk("r2", 0, TONE), TranscriptDelta("r2", "still "),
        TranscriptDone("r2", "still here"), AudioChunk("r2", 960, HALF)]


def test_a_dropped_foreign_reply_does_not_silence_the_words_of_the_reply_still_playing():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("B"), turn("B", "SB"), created("RB"), audio("PB"),
            turn("A", "SA"), audio("PA"),  # new after another caller's turn: dropped
            said("still here"), transcript("still here"), audio("PB"),
        ])))
        await wait_until(lambda: len(output.pcm) == 2 * len(TONE))

    assert run_call(script) == [
        Working(True),
        ResponseStarted("RB"),
        AudioChunk("RB", 0, TONE),
        TranscriptDelta("RB", "still here"),
        TranscriptDone("RB", "still here"),
        AudioChunk("RB", 960, TONE),
    ]


def test_words_play_with_a_continuation_that_replaces_the_confirmed_reply():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-1"), turn("item-1", "sub-1"), created("r1"), audio("p1", TONE * 5),
            audio("p2", HALF), said("more"),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        Working(True),
        ResponseStarted("r1"),
        AudioChunk("r1", 0, TONE * 5),
        PlaybackFlushed(("r1",)),
        AudioChunk("r1", 4800, HALF),
        TranscriptDelta("r1", "more"),
    ]


def test_a_reply_dropped_for_a_late_foreign_turn_does_not_silence_the_next_reply():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-2"), created("r1"), said("old"), audio("p1", TONE), created("r2"),
            turn("item-1", "sub-1"),  # drops r1's held reply
            turn("item-2", "sub-2"), said("new"), audio("p2", HALF),
        ])))
        await wait_until(lambda: len(output.pcm) == len(HALF))

    assert run_call(script) == [
        ResponseStarted("r1"),
        ResponseStarted("r2"),
        Working(True),
        TranscriptDelta("r2", "new"),
        AudioChunk("r2", 0, HALF),
    ]


def test_caller_speech_flushes_delivered_audio_and_drops_the_rest_of_the_reply():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE * 5)) + line(speech("item-2")))
        await wait_until(lambda: PlaybackFlushed(("r1",)) in events)
        await chunk(vm, media, b"".join(map(line, [
            said("stale"), audio("p1", TONE), transcript("stale"), done("r1", "cancelled"),
            turn("item-2", "sub-2"), created("r2"), said("Yes"), audio("p2", HALF),
        ])))
        await wait_until(lambda: AudioChunk("r2", 0, HALF) in events)

    assert run_call(script) == [
        ResponseStarted("r1"),
        AudioChunk("r1", 0, TONE * 5),
        PlaybackFlushed(("r1",)),
        ResponseDone("r1", "cancelled"),
        Working(True),
        ResponseStarted("r2"),
        TranscriptDelta("r2", "Yes"),
        AudioChunk("r2", 0, HALF),
    ]


@pytest.mark.parametrize("failure", ["stopped", "full"])
def test_rejected_playback_is_reported_as_flushed_when_run_ends(monkeypatch, failure):
    output = open_audio(monkeypatch, (24000,), (24000,))
    if failure == "stopped":
        output._output_stream.active = False
        message = "audio device stopped"
    else:
        for _ in range(8):
            output.write(TONE)
        message = "audio device playback queue full"

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            events = []
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(created("r1")) + line(audio("p1", HALF)))
            await hangup(vm, media, start)
            with pytest.raises(OSError, match=message):
                await task
            assert call.end_call_acknowledged
            assert call.cleanup_error is None
            assert not session._requests
            assert events == [
                ResponseStarted("r1"), AudioChunk("r1", 0, HALF), PlaybackFlushed(("r1",)),
            ]

    try:
        asyncio.run(asyncio.wait_for(scenario(), 5))
    finally:
        output.close()


@pytest.mark.parametrize("preceding_audio", [b"", TONE], ids=["quiet_only", "after_tone"])
def test_playback_flush_names_queued_quiet_audio(monkeypatch, preceding_audio):
    clock = [1000.0]
    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))
    output = open_audio(monkeypatch, (24000,), (24000,))

    async def scenario():
        events = []
        call = VoiceCall(None, device_id="gadget-synthetic", on_event=events.append)
        call._output = output
        if preceding_audio:
            call._queue_pcm(preceding_audio, "r1")
        task = asyncio.create_task(call._play())
        try:
            if preceding_audio:
                await wait_until(lambda: output._playback_bytes == len(preceding_audio))
                assert playback(output) == preceding_audio
                clock[0] += 0.05  # The tone ended, but its microphone settling tail remains.
            call._queue_pcm(QUIET, "r2")
            await wait_until(lambda: output._playback_bytes == len(QUIET))
            assert call._gated() == bool(preceding_audio)
            await call.barge_in()
            assert playback(output) == b"\0" * voice.FRAME_BYTES
            assert [event for event in events if isinstance(event, PlaybackFlushed)] == [
                PlaybackFlushed(("r2",)),
            ]
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    try:
        asyncio.run(asyncio.wait_for(scenario(), 2))
    finally:
        output.close()


def test_barge_in_keeps_written_wav_audio_without_reporting_it_flushed(monkeypatch, tmp_path):
    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: 1000.0))
    input_path, output_path = tmp_path / "in.wav", tmp_path / "out.wav"
    with wave.open(str(input_path), "wb") as wav:
        wav.setparams((1, 2, 24000, 0, "NONE", "not compressed"))
        wav.writeframes(b"")
    events = []

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = WavAudio(input_path, output_path)
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            try:
                media, start = await admit(vm)
                await chunk(vm, media, line(created("r1")) + line(audio("p1", HALF)))
                await wait_until(lambda: output._output.getnframes() == 480)
                await call.barge_in()
                assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
                await chunk(vm, media, end=True)
                await hangup(vm, media, start, media_ended=True)
                assert await task == "remote_end"
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)
                output.close()

    asyncio.run(asyncio.wait_for(scenario(), 5))
    with wave.open(str(output_path), "rb") as wav:
        assert wav.getnframes() == 480
        assert wav.readframes(480) == HALF
    assert events == [ResponseStarted("r1"), AudioChunk("r1", 0, HALF)]


def test_microphone_settling_tail_is_not_reported_as_flushed_audio(monkeypatch):
    clock = [1000.0]
    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))

    async def scenario():
        events = []
        output = Output()
        call = VoiceCall(None, device_id="gadget-synthetic", on_event=events.append)
        call._output = output
        call._queue_pcm(TONE, "r1")
        task = asyncio.create_task(call._play())
        try:
            await output.written.wait()
            clock[0] += 0.1
            assert call._gated()
            await call.barge_in()
            assert [event for event in events if isinstance(event, PlaybackFlushed)] == []
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    asyncio.run(asyncio.wait_for(scenario(), 2))


@pytest.mark.parametrize("consumption, flushed", [
    ("none", [PlaybackFlushed(("r1", "r2"))]),
    ("first", [PlaybackFlushed(("r2",))]),
    ("partial", [PlaybackFlushed(("r2",))]),
    ("all", []),
])
def test_playback_flush_tracks_delayed_live_audio_callbacks(monkeypatch, consumption, flushed):
    clock = [1000.0]
    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))
    output = open_audio(monkeypatch, (24000,), (24000,))

    async def scenario():
        events = []
        call = VoiceCall(None, device_id="gadget-synthetic", on_event=events.append)
        call._output = output
        call._queue_pcm(HALF, "r1")
        task = asyncio.create_task(call._play())
        try:
            await wait_until(lambda: output._playback_bytes == len(HALF))
            clock[0] += 0.03
            if consumption == "first":
                assert playback(output) == HALF + b"\0" * len(HALF)
            call._queue_pcm(TONE, "r2")
            await wait_until(lambda: not call._playback)
            clock[0] += 0.05
            if consumption in ("partial", "all"):
                assert playback(output) == HALF + TONE[:960]
            if consumption == "all":
                assert playback(output) == TONE[960:] + b"\0" * len(HALF)
            await call.barge_in()
            assert playback(output) == b"\0" * voice.FRAME_BYTES
            assert [event for event in events if isinstance(event, PlaybackFlushed)] == flushed
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    try:
        asyncio.run(asyncio.wait_for(scenario(), 2))
    finally:
        output.close()


class DeviceOutput:
    """A buffered output whose device pulls `frames` frames every `period` s of the fake clock.

    write() returns the bytes still queued, as LiveAudio does; `preload` frames
    are queued before the call writes any, and the device starts pulling once
    it holds `prebuffer` frames. The CPU stalls for `stall` s (default 0.1)
    inside write number `stall_at`, or just before write number `late_at` (playback
    wakes late for it); pulls during a stall don't count as short, since nothing
    can be written then. With a `capacity` in frames, a write that would hold
    more is refused, as LiveAudio refuses one past eight frames. With `room` in
    frames, it declares that much (`queue_bytes`, with `queued_bytes`), as
    LiveAudio does. Its first pull comes `first_pull` s after it starts
    (default: a period). With `freeze` s, the whole board stops for that long
    during playback's first wait for room, the device's callback included, and
    playback wakes first. From write number `dies_at` on, the device never pulls
    again, while its stream still reads as playing.
    """

    def __init__(self, clock, period, frames, stall_at=None, preload=0, late_at=None, count=int,
                 prebuffer=0, stall=0.1, capacity=None, room=None, first_pull=None, freeze=None,
                 dies_at=None, probe_gate=True, loop_stall=None):
        self.clock, self.period, self.size = clock, period, frames * voice.FRAME_BYTES
        self.count, self.prebuffer, self.started = count, prebuffer * voice.FRAME_BYTES, None
        self.stall_seconds, self.first_pull = stall, first_pull
        self.freeze, self.frozen, self.dies_at, self.dead = freeze, False, dies_at, False
        self.loop_stall, self.loop_stalled, self.loop_stall_resumed = loop_stall, False, None
        self.probe_gate = probe_gate
        self.capacity = int(capacity * voice.FRAME_BYTES) if capacity else None
        self.refused = 0
        if room:
            self.queue_bytes = int(room * voice.FRAME_BYTES)
        self.stall_at, self.late_at, self.stalling = stall_at, late_at, False
        self.queued = self.most = preload * voice.FRAME_BYTES
        self.short_pulls = self.open_mic_pulls = 0
        self.pulled, self.pull_log = 0, []  # bytes the device has taken, and when
        self.next_pull = None
        self.writes = []
        self.call = None

    @property
    def queued_bytes(self):
        return self.queued

    def write(self, pcm):
        if len(self.writes) + 1 == self.late_at:
            self.stall()
        if self.capacity and self.queued + len(pcm) > self.capacity:
            self.refused += 1
            raise OSError("audio device playback queue full")
        self.writes.append(self.clock[0])
        self.queued += len(pcm)
        if len(self.writes) == self.dies_at:
            self.next_pull, self.dead = None, True
        if self.next_pull is None and self.queued >= self.prebuffer and not self.dead:
            self.started = self.clock[0]
            self.next_pull = self.clock[0] + (self.first_pull or self.period)
        self.most = max(self.most, self.queued)
        if len(self.writes) == self.stall_at:
            self.stall()
        return self.count(self.queued)

    def stall(self):
        self.stalling = True
        self.advance(self.stall_seconds)
        self.stalling = False

    def flush(self):
        discarded, self.queued = self.queued, 0
        return discarded

    def advance(self, seconds):
        if (self.freeze and not self.frozen and self.capacity and not self.stalling
                and self.queued + voice.FRAME_BYTES > self.capacity):
            # Playback sleeps waiting for room and the board stops past its wake: the
            # device's next pull moves out by as much, so playback runs first.
            self.frozen = True
            self.clock[0] += self.freeze
            if self.next_pull is not None:
                self.next_pull += self.freeze
            return
        target = self.clock[0] + seconds
        if (self.loop_stall and not self.loop_stalled and self.started is not None
                and not self.stalling and target >= self.started + self.loop_stall[0]):
            self.loop_stalled = True
            at, duration = self.started + self.loop_stall[0], self.loop_stall[1]
            if at > self.clock[0]:
                self.advance(at - self.clock[0])
            self.stalling = True
            try:
                self.advance(duration)
            finally:
                self.stalling = False
            self.loop_stall_resumed = self.clock[0]
            return
        while self.next_pull is not None and self.next_pull <= target:
            self.clock[0] = self.next_pull
            if self.probe_gate and self.queued and not self.call._playback and not self.call._gated():
                self.open_mic_pulls += 1
            if self.queued < self.size and self.call._playback and not self.stalling:
                self.short_pulls += 1
            self.pulled += min(self.queued, self.size)
            self.pull_log.append((self.clock[0], self.pulled))
            self.queued = max(0, self.queued - self.size)
            self.next_pull += self.period
        self.clock[0] = target


class WrappingCount(int):
    """An unsigned 32-bit count, as NumPy's uint32 is: subtraction wraps."""

    def __sub__(self, other):
        return WrappingCount((int(self) - int(other)) % 2**32)

    def __rsub__(self, other):
        return WrappingCount((int(other) - int(self)) % 2**32)


class FakeClockAsyncio:
    """voice_call's asyncio with sleep() on the fake clock.

    The earliest sleeper moves the clock and the device model.
    """

    def __init__(self, output):
        self.output, self.wakes = output, []

    def __getattr__(self, name):
        return getattr(asyncio, name)

    async def sleep(self, seconds):
        clock = self.output.clock
        wake = clock[0] + max(0.0, seconds)
        self.wakes.append(wake)
        try:
            while clock[0] < wake:
                if wake <= min(self.wakes):
                    self.output.advance(wake - clock[0])
                else:
                    await asyncio.sleep(0)
            await asyncio.sleep(0)
        finally:
            self.wakes.remove(wake)


def device_call(monkeypatch, output):
    clock = output.clock
    monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0]))
    monkeypatch.setattr(voice, "asyncio", FakeClockAsyncio(output))
    call = VoiceCall(None, device_id="gadget-synthetic")  # no on_event: write() counts still apply
    call._output = output
    output.call = call
    return call


def play_reply(monkeypatch, output, frames, delta=None):
    """Plays a reply of ``frames`` frames, arriving as audio deltas of ``delta`` bytes if given."""
    async def scenario():
        call = device_call(monkeypatch, output)
        pcm = TONE * frames
        for offset in range(0, len(pcm), delta or len(pcm)):
            call._queue_pcm(pcm[offset:offset + (delta or len(pcm))], "r1")
        task = asyncio.create_task(call._play())

        async def drained():
            while call._playback or output.queued:
                await asyncio.sleep(0)
        try:
            await asyncio.wait_for(drained(), 20)
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    asyncio.run(scenario())


# An output that declares its room, as LiveAudio does (eight frames). The mic
# gate assumes the device plays what it holds at real time once the reply is
# written, so it opens early for one far slower (as before).
@pytest.mark.parametrize("period, frames, stall_at, late_at, mic_shut", [
    (0.04, 1, None, None, True),
    (0.16, 4, None, None, True),
    (0.32, 8, None, None, True),
    (0.04 / 0.9, 1, None, None, True),
    (0.1, 1, None, None, False),
    (0.04, 1, 20, None, True),
    (0.04, 1, None, 20, True),
], ids=["frame_callbacks", "four_frame_callbacks", "eight_frame_callbacks",
        "ten_percent_slow_device", "forty_percent_speed_device", "cpu_stall_inside_write",
        "late_wake_before_write"])
def test_playback_keeps_a_declared_output_fed_without_overfilling_it(
        monkeypatch, period, frames, stall_at, late_at, mic_shut):
    output = DeviceOutput([1000.0], period, frames, stall_at, late_at=late_at, capacity=8, room=8)
    play_reply(monkeypatch, output, 100)
    assert len(output.writes) == 100 and output.refused == 0
    assert output.short_pulls == 0  # the device never runs dry while the reply still has audio
    if mic_shut:  # the mic stays shut while the device still holds the reply
        assert output.open_mic_pulls == 0


def test_an_output_that_prebuffers_is_fed_at_the_clock_until_it_plays(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, prebuffer=25)  # a 1 s jitter buffer
    play_reply(monkeypatch, output, 125)
    assert len(output.writes) == 125 and output.short_pulls == 0
    # It starts playing a prebuffer's time after the reply's first frame.
    assert output.started - output.writes[0] <= 24 * voice.FRAME_SECONDS + 1e-9


def test_an_unsigned_write_count_paces_like_an_int(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, count=WrappingCount)
    play_reply(monkeypatch, output, 20)
    assert len(output.writes) == 20 and output.short_pulls == 0
    gaps = [b - a for a, b in zip(output.writes, output.writes[1:])]
    assert max(gaps) <= 2 * voice.FRAME_SECONDS  # frame cadence, not a wait on a wrapped count


def test_a_flush_lets_a_declared_output_take_the_next_reply_at_once(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8)

    async def scenario():
        call = device_call(monkeypatch, output)
        call._queue_pcm(TONE * 12, "r1")
        task = asyncio.create_task(call._play())
        try:
            async def writes(n):
                while len(output.writes) < n:
                    await asyncio.sleep(0)
            await asyncio.wait_for(writes(8), 10)  # it's full, and playback waits for room
            await voice.asyncio.sleep(0.01)
            call._flush()  # a barge-in, with the next reply already queued
            flushed = output.clock[0]
            call._queue_pcm(TONE * 3, "r2")
            await asyncio.wait_for(writes(11), 10)
            return output.writes[-3] - flushed, output.writes[-1] - output.writes[-3]
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    # The first goes within a frame of the flush (the wait for room it cut short),
    # and all three fit at once.
    after_flush, spread = asyncio.run(scenario())
    assert after_flush <= voice.FRAME_SECONDS + 1e-9 and spread == 0


def play_chunks(monkeypatch, output, chunks):
    """Plays ``chunks`` as one reply; returns how many were written and _play()'s error, if any."""
    async def scenario():
        call = device_call(monkeypatch, output)
        for pcm in chunks:
            call._playback.append((pcm, True, "r1"))
            call._playback_bytes += len(pcm)
            call._audible_frames += 1
        task = asyncio.create_task(call._play())
        try:
            while call._playback and not task.done():
                await asyncio.sleep(0)
            await asyncio.sleep(0)
            return len(output.writes), task.exception() if task.done() else None
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    return asyncio.run(scenario())


@pytest.mark.parametrize("stall", [round(0.05 + 0.01 * n, 2) for n in range(22)])
def test_a_late_wake_never_overfills_an_output_that_holds_80_ms(monkeypatch, stall):
    # Real playback, then 40, 20 and 40 ms chunks, playback waking late for the first of them.
    chunks = [TONE] * 10 + [TONE, TONE[:len(TONE) // 2], TONE] + [TONE] * 5
    output = DeviceOutput([1000.0], 0.04, 1, late_at=11, stall=stall, capacity=2)
    assert play_chunks(monkeypatch, output, chunks) == (len(chunks), None)


@pytest.mark.parametrize("delta_ms", [25, 50])
def test_audio_deltas_shorter_or_longer_than_a_frame_keep_a_frame_callback_fed(
        monkeypatch, delta_ms):
    output = DeviceOutput([1000.0], 0.04, 1, first_pull=0.038)
    play_reply(monkeypatch, output, 125, delta=delta_ms * voice.SAMPLE_RATE * 2 // 1000)
    assert output.short_pulls == 0  # no empty callback while the reply still has audio


@pytest.mark.parametrize("first_pull", [0.300, 0.305, 0.310, 0.315, 0.318])
@pytest.mark.parametrize("declared", [True, False], ids=["declared", "undeclared"])
def test_an_output_with_room_for_its_pull_is_never_overfilled(monkeypatch, first_pull, declared):
    # Room for eight frames, pulling eight every 320 ms.
    output = DeviceOutput([1000.0], 0.32, 8, capacity=8, room=8 if declared else None,
                          first_pull=first_pull)
    assert play_chunks(monkeypatch, output, [TONE] * 125) == (125, None)
    if declared:
        assert output.short_pulls == 0


@pytest.mark.parametrize("first_pull", [0.020, 0.025, 0.030, 0.035, 0.038])
@pytest.mark.parametrize("room", [None, 1], ids=["undeclared", "declared_one_frame"])
def test_an_output_with_room_for_one_frame_is_never_overfilled(monkeypatch, first_pull, room):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=1, room=room, first_pull=first_pull)
    assert play_chunks(monkeypatch, output, [TONE] * 25) == (25, None)


def test_a_whole_board_freeze_does_not_end_the_call_on_a_full_output(monkeypatch):
    # The loop and the device callback stop together for 0.5 s while playback waits for
    # room; the loop wakes before the next callback.
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8, freeze=0.5)
    assert play_chunks(monkeypatch, output, [TONE] * 25) == (25, None)
    assert output.frozen and output.refused == 0


class LateWakes(FakeClockAsyncio):
    """Every sleep wakes late, as on a loaded single core."""

    def __init__(self, output, lateness=0.045):
        super().__init__(output)
        self.lateness = lateness

    async def sleep(self, seconds):
        await super().sleep(seconds + self.lateness)


def test_a_dead_device_still_fails_the_call_when_every_wake_is_late(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8, dies_at=12)

    async def scenario():
        call = device_call(monkeypatch, output)
        monkeypatch.setattr(voice, "asyncio", LateWakes(output))
        for _ in range(40):
            call._queue_pcm(TONE, "r1")
        started = output.clock[0]
        task = asyncio.create_task(call._play())
        try:
            while not task.done() and output.clock[0] - started < 10:
                await asyncio.sleep(0)
            return output.clock[0] - started, task.exception() if task.done() else None
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    elapsed, error = asyncio.run(scenario())
    assert isinstance(error, OSError) and elapsed < 3


@pytest.mark.parametrize("lateness", [0.02, 0.045, 0.1])
def test_a_dead_device_with_keepalives_fails_promptly_when_every_wake_is_late(
        monkeypatch, lateness):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8, dies_at=2)

    async def scenario():
        call = device_call(monkeypatch, output)
        monkeypatch.setattr(voice, "asyncio", LateWakes(output, lateness=lateness))
        call._queue_pcm(TONE * 2, "r1")
        started = output.clock[0]
        player = asyncio.create_task(call._play())

        async def send_keepalives():
            while True:
                await voice.asyncio.sleep(voice.FRAME_SECONDS)
                call._queue_pcm(b"\0" * voice.FRAME_BYTES, "r1")

        keepalives = asyncio.create_task(send_keepalives())
        try:
            while not player.done() and output.clock[0] - started < 15:
                await asyncio.sleep(0)
            return output.clock[0] - started, player.exception() if player.done() else None
        finally:
            keepalives.cancel()
            player.cancel()
            await asyncio.gather(keepalives, player, return_exceptions=True)

    elapsed, error = asyncio.run(scenario())
    assert isinstance(error, OSError) and elapsed < 3, f"elapsed={elapsed:.3f}s, error={error!r}"


def test_undeclared_output_playing_until_tracks_last_audible_write(monkeypatch):
    output = DeviceOutput([1000.0], 0.16, 4, first_pull=0.155)
    reported = []
    orig_write = output.write

    def recording_write(pcm):
        pending = orig_write(pcm)
        reported.append(pending)
        return pending

    output.write = recording_write

    async def scenario():
        call = device_call(monkeypatch, output)
        call._queue_pcm(TONE * 5, "r1")
        task = asyncio.create_task(call._play())
        try:
            while call._playback:
                await asyncio.sleep(0)
            return call._playing_until, output.writes[-1], reported[-1]
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    playing_until, last_write, last_queued = asyncio.run(scenario())
    expected = last_write + last_queued / (voice.SAMPLE_RATE * 2) + voice.SETTLE_SECONDS
    assert abs(playing_until - expected) <= 1e-6, (
        f"playing_until={playing_until:.6f}, expected={expected:.6f}"
    )


def test_the_mic_reopens_promptly_after_a_whole_loop_stall(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8, probe_gate=False,
                          loop_stall=(0.8, 0.6))
    reply_frames = 25
    reply_bytes = reply_frames * voice.FRAME_BYTES

    async def scenario():
        call = device_call(monkeypatch, output)
        clock = output.clock
        monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0],
                                                           time=lambda: clock[0]))
        call.ready.set()
        start = clock[0]
        sent = []

        async def on_the_wire(event):
            if event["type"] == "input_audio_buffer.append":
                sent.append(clock[0])
            return clock[0]

        async def caller():
            while True:
                await voice.asyncio.sleep(voice.FRAME_SECONDS)
                yield TONE

        call._event = on_the_wire
        call._queue_pcm(TONE * reply_frames, "r1")
        tasks = [
            asyncio.create_task(call._play()),
            asyncio.create_task(call._input(caller(), realtime=True)),
        ]
        try:
            finish = None
            while clock[0] < start + 10:
                if output.loop_stalled and output.pulled >= reply_bytes:
                    finish = finished_at(output, reply_bytes)
                    if any(t >= output.loop_stall_resumed for t in sent):
                        break
                await asyncio.sleep(0)
            return sent, finish, output.loop_stall_resumed
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    sent, finish, resume = asyncio.run(scenario())
    assert output.loop_stalled and resume is not None and finish is not None
    after = [t for t in sent if t >= resume]
    assert after, "caller was never heard after the stall"
    base = max(resume, finish)
    limit = voice.SETTLE_SECONDS + 2 * voice.FRAME_SECONDS
    assert after[0] - base <= limit + 1e-6, (
        f"reopened late after stall: delay={after[0] - base:.4f}s (limit={limit:.2f}s)"
    )


def test_a_short_reply_at_call_end_plays_on_a_device_that_starts_late(monkeypatch):
    # Eight frames of room, the first pull 350 ms after the first write: past the 280 ms
    # the estimate gives two frames (the drain wakes every 40 ms).
    output = DeviceOutput([1000.0], 0.32, 8, capacity=8, room=8, first_pull=0.35)

    async def scenario():
        call = device_call(monkeypatch, output)
        call._queue_pcm(TONE * 2, "r1")
        task = asyncio.create_task(call._play())
        try:
            while len(output.writes) < 2:  # both frames written at once
                await asyncio.sleep(0)
            await asyncio.wait_for(call._drain_playback(), 20)  # then the remote stops
            return output.queued
        finally:
            task.cancel()
            await asyncio.gather(task, return_exceptions=True)

    assert asyncio.run(scenario()) == 0  # both frames played before the hangup


def finished_at(output, reply_bytes):
    """When the device finished playing the first ``reply_bytes`` bytes."""
    before = 0
    for pulled_at, total in output.pull_log:
        if total >= reply_bytes:
            return pulled_at + (reply_bytes - before) / (voice.SAMPLE_RATE * 2)
        before = total
    raise AssertionError("reply never finished pulling")


@pytest.mark.parametrize("keepalives", [None, 0.04, 0.12], ids=["no_ka", "ka_40ms", "ka_120ms"])
@pytest.mark.parametrize("hold", ["none", "mid_reply", "after_drain"])
@pytest.mark.parametrize("stall", [False, True], ids=["no_stall", "capture_stall"])
@pytest.mark.parametrize("device", [
    (0.04, 1, None, 25),
    (0.32, 8, 0.31, 25),
    (0.32, 8, None, 25),
    (0.32, 8, None, 24),
    (0.32, 8, 0.31, 2),
], ids=["fast", "late_starting", "burst", "burst_24", "late_starting_2"])
def test_the_mic_reopens_one_settle_after_a_reply_finishes_playing(
        monkeypatch, keepalives, hold, stall, device):
    period, frames, first_pull, reply_frames = device
    output = DeviceOutput([1000.0], period, frames, capacity=8, room=8,
                          first_pull=first_pull, probe_gate=False)
    reply_bytes = reply_frames * voice.FRAME_BYTES

    async def scenario():
        call = device_call(monkeypatch, output)  # half duplex
        clock = output.clock
        monkeypatch.setattr(voice, "time", SimpleNamespace(monotonic=lambda: clock[0],
                                                           time=lambda: clock[0]))
        call.ready.set()
        start = clock[0]
        sent = []
        hold_release = 0.0
        capture_resume = 0.0

        async def on_the_wire(event):
            if event["type"] == "input_audio_buffer.append":
                sent.append(clock[0])
            return clock[0]

        def set_hold(held):  # as _receive() handles hatch.voice.switch_input_hold
            if call.held != held:
                call._mic_epoch += 1
            call.held = held

        async def caller():
            nonlocal capture_resume
            stalled = False
            while True:
                if stall and not stalled and clock[0] >= start + 0.8:
                    stalled = True
                    await voice.asyncio.sleep(1.2)
                    capture_resume = clock[0]
                    yield TONE
                    continue
                await voice.asyncio.sleep(voice.FRAME_SECONDS)
                yield TONE

        call._event = on_the_wire
        if hold != "none":
            set_hold(True)
        call._queue_pcm(TONE * reply_frames, "r1")
        tasks = [
            asyncio.create_task(call._play()),
            asyncio.create_task(call._input(caller(), realtime=True)),
        ]
        if keepalives is not None:
            async def send_keepalives():
                while True:
                    await voice.asyncio.sleep(keepalives)
                    call._queue_pcm(b"\0" * voice.FRAME_BYTES, "r1")
            tasks.append(asyncio.create_task(send_keepalives()))
        if hold != "none":
            release_at = 0.5 if hold == "mid_reply" else 1.8

            async def release_hold():
                nonlocal hold_release
                await voice.asyncio.sleep(release_at)
                hold_release = clock[0]
                set_hold(False)
            tasks.append(asyncio.create_task(release_hold()))
        try:
            finish = None
            while clock[0] < start + 10:
                if output.pulled >= reply_bytes:
                    finish = finished_at(output, reply_bytes)
                    if any(t >= finish for t in sent):
                        break
                await asyncio.sleep(0)
            return sent, finish, hold_release, capture_resume
        finally:
            for task in tasks:
                task.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)

    sent, finish, hold_release, capture_resume = asyncio.run(scenario())
    assert finish is not None
    assert all(t >= finish for t in sent), f"echo before finish ({finish:.4f}): {sent[:3]}"
    after = [t for t in sent if t >= finish]
    assert after, "caller was never heard after the reply"
    target = max(finish + voice.SETTLE_SECONDS, hold_release, capture_resume)
    assert after[0] <= target + voice.FRAME_SECONDS + 0.001, (
        f"reopened late: sent={after[0]:.4f}, target={target:.4f}, "
        f"margin={after[0] - target:.4f}s (finish={finish:.4f})"
    )


@pytest.mark.parametrize("device, frames", [
    ((0.04, 1, None), 8),
    ((0.32, 8, 0.35), 2),   # its first pull 350 ms after the first write, past the estimate
], ids=["fast", "late_starting"])
def test_a_short_idle_timeout_waits_for_queued_audio_to_play(monkeypatch, device, frames):
    period, pull, first_pull = device
    output = DeviceOutput([1000.0], period, pull, capacity=8, room=8, first_pull=first_pull)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 0.15
        call._started_mono = output.clock[0]  # as run() sets it
        call.ready.set()
        call._queue_pcm(TONE * frames, "r1")  # the reply's tail, written at once
        player = asyncio.create_task(call._play())
        try:
            await asyncio.wait_for(call._watchdog(), 20)
            return call.reason, output.queued
        finally:
            player.cancel()
            await asyncio.gather(player, return_exceptions=True)

    assert asyncio.run(scenario()) == ("idle_timeout", 0)  # it played out first


async def written(output, player, n):
    """Wait for playback's first ``n`` writes; fail, rather than hang, when they don't come."""
    for _ in range(100_000):
        if len(output.writes) >= n:
            return
        assert not player.done(), player
        await asyncio.sleep(0)
    raise AssertionError(f"playback wrote {len(output.writes)} of {n} frames")


def test_a_device_that_stops_pulling_still_lets_an_idle_call_end(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8, dies_at=1)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 0.15
        call._started_mono = output.clock[0]
        call.ready.set()
        call._queue_pcm(TONE * 2, "r1")
        player = asyncio.create_task(call._play())
        try:
            await asyncio.wait_for(call._watchdog(), 20)
            return call.reason, output.queued, output.clock[0] - output.writes[-1]
        finally:
            player.cancel()
            await asyncio.gather(player, return_exceptions=True)

    reason, queued, waited = asyncio.run(scenario())
    # Idle once it has taken nothing for as long as its room takes to play, plus a frame, and
    # the idle timeout after that (the watchdog looks every 0.1 s).
    assert reason == "idle_timeout" and queued == 2 * voice.FRAME_BYTES
    stalled = 8 * voice.FRAME_SECONDS + voice.FRAME_SECONDS
    assert stalled + 0.15 - 1e-6 <= waited <= stalled + 0.15 + 0.1 + 1e-6


def test_a_barge_in_counts_what_played_even_when_playback_is_late(monkeypatch):
    # A slow device plays on while playback doesn't look; the flush sees what it took itself.
    output = DeviceOutput([1000.0], 0.1, 1, capacity=8, room=8)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 0.15
        call._started_mono = output.clock[0]
        call.ready.set()
        call._queue_pcm(TONE * 8, "r1")
        player = asyncio.create_task(call._play())
        await written(output, player, 8)
        player.cancel()
        await asyncio.gather(player, return_exceptions=True)
        await voice.asyncio.sleep(output.writes[0] + 0.6 - output.clock[0])
        call._flush()   # a barge-in's flush
        flushed = output.clock[0]
        await asyncio.wait_for(call._watchdog(), 20)
        return call.reason, output.clock[0] - flushed

    reason, after = asyncio.run(scenario())
    assert reason == "idle_timeout" and after >= 0.15 - 1e-6


def test_flushing_a_stalled_device_doesnt_restart_the_idle_timeout(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8, dies_at=1)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 1.0
        call._started_mono = output.clock[0]
        call.ready.set()
        call._queue_pcm(TONE * 2, "r1")
        player = asyncio.create_task(call._play())
        watchdog = asyncio.create_task(call._watchdog())
        try:
            await written(output, player, 2)
            await voice.asyncio.sleep(output.writes[-1] + 0.8 - output.clock[0])   # stalled at 0.36 s
            assert not watchdog.done()
            call._flush()   # a barge-in's flush
            await asyncio.wait_for(watchdog, 20)
            return call.reason, output.clock[0] - output.writes[-1]
        finally:
            for task in (player, watchdog):
                task.cancel()
            await asyncio.gather(player, watchdog, return_exceptions=True)

    reason, waited = asyncio.run(scenario())
    stalled = 8 * voice.FRAME_SECONDS + voice.FRAME_SECONDS
    assert reason == "idle_timeout" and waited <= stalled + 1.0 + 0.1 + 1e-6


def test_a_short_idle_timeout_waits_for_a_slow_device_while_playback_is_late(monkeypatch):
    # The device takes a frame every 100 ms (slower than it plays), and playback doesn't look
    # again after writing the reply's tail: the watchdog sees for itself that it still plays.
    output = DeviceOutput([1000.0], 0.1, 1, capacity=8, room=8)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 0.15
        call._started_mono = output.clock[0]
        call.ready.set()
        call._queue_pcm(TONE * 8, "r1")
        player = asyncio.create_task(call._play())
        await written(output, player, 8)
        player.cancel()
        await asyncio.gather(player, return_exceptions=True)
        await asyncio.wait_for(call._watchdog(), 20)
        return call.reason, output.queued

    assert asyncio.run(scenario()) == ("idle_timeout", 0)


def test_an_interrupted_reply_counts_as_activity_until_the_interruption(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=8, room=8)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 0.15
        call._started_mono = output.clock[0]
        call.ready.set()
        call._queue_pcm(TONE * 8, "r1")
        player = asyncio.create_task(call._play())
        watchdog = asyncio.create_task(call._watchdog())
        try:
            await written(output, player, 8)   # written at once; it plays for 0.32 s
            await voice.asyncio.sleep(output.writes[0] + 0.25 - output.clock[0])
            assert not watchdog.done()
            call._flush()   # a barge-in's flush
            flushed = output.clock[0]
            await asyncio.wait_for(watchdog, 20)
            return call.reason, output.clock[0] - flushed
        finally:
            player.cancel()
            await asyncio.gather(player, return_exceptions=True)

    reason, after = asyncio.run(scenario())
    assert reason == "idle_timeout" and after >= 0.15 - 1e-6


class StoppingDevice(DeviceOutput):
    """Its stream stops after write number ``stops_at``: reading what it holds then raises."""

    def __init__(self, *args, stops_at, **kwargs):
        super().__init__(*args, **kwargs)
        self.stops_at = stops_at

    @property
    def queued_bytes(self):
        if len(self.writes) >= self.stops_at:
            raise OSError("audio device stopped")
        return self.queued


@pytest.mark.parametrize("tail", [TONE, b"\0" * voice.FRAME_BYTES], ids=["while_playing", "at_call_end"])
def test_a_device_that_stops_after_the_last_write_fails_the_call(monkeypatch, tail):
    output = StoppingDevice([1000.0], 0.04, 1, capacity=8, room=8, first_pull=0.2, stops_at=2)

    async def scenario():
        call = device_call(monkeypatch, output)
        call._queue_pcm(tail * 2, "r1")
        player = asyncio.create_task(call._play())
        try:
            await written(output, player, 2)
            if tail == TONE:   # playback watches the reply play out
                await asyncio.wait_for(asyncio.shield(player), 20)
            else:   # the remote ends, and the drain waits for the device to play it
                await asyncio.wait_for(call._drain_playback(), 20)
        finally:
            player.cancel()
            await asyncio.gather(player, return_exceptions=True)

    with pytest.raises(OSError, match="audio device stopped"):
        asyncio.run(scenario())


class StoppedSpeaker(DeviceOutput):
    """Reading what it holds raises ``stopped`` once it is set; reading what it can hold, ``room_failure``."""

    stopped = room_failure = None

    @property
    def queued_bytes(self):
        if self.stopped is not None:
            raise self.stopped
        return self.queued

    @property
    def queue_bytes(self):
        if self.room_failure is not None:
            raise self.room_failure
        return self._room

    @queue_bytes.setter
    def queue_bytes(self, room):
        self._room = room


@pytest.mark.parametrize("read, failure", [
    ("stopped", OSError("audio device stopped")),
    ("stopped", asyncio.CancelledError()),
    ("room_failure", asyncio.CancelledError()),
], ids=["stopped", "cancelled_read", "cancelled_room_read"])
def test_a_barge_in_that_finds_the_speaker_stopped_fails_the_call(monkeypatch, read, failure):
    output = StoppedSpeaker([1000.0], 0.04, 1, capacity=8, room=8, first_pull=0.2)

    async def scenario():
        call = device_call(monkeypatch, output)
        call._queue_pcm(TONE * 2, "r1")
        player = asyncio.create_task(call._play())
        await written(output, player, 2)
        player.cancel()
        await asyncio.gather(player, return_exceptions=True)
        setattr(output, read, failure)   # after the last write, before playback looks again
        with pytest.raises(type(failure)):
            call._flush()   # a barge-in's flush, which barge_in() hands to run()
        return output.queued

    assert asyncio.run(scenario()) == 0   # the device discarded it all the same


def test_a_quiet_tail_on_a_stopped_speaker_fails_the_drain_before_an_idle_timeout(monkeypatch):
    output = StoppedSpeaker([1000.0], 0.04, 1, capacity=8, room=8, first_pull=0.2)

    async def scenario():
        call = device_call(monkeypatch, output)
        call.idle_timeout = 0.15
        call._started_mono = output.clock[0]
        call.ready.set()
        call._queue_pcm(b"\1\0" * voice.FRAME_SAMPLES * 8, "r1")   # nonzero, not audible: 0.32 s of it
        player = asyncio.create_task(call._play())
        await written(output, player, 8)
        player.cancel()
        await asyncio.gather(player, return_exceptions=True)
        output.stopped = OSError("audio device stopped")
        call._activity = output.clock[0]   # the call was active just now
        drain = asyncio.create_task(call._drain_playback())   # the remote ends
        watchdog = asyncio.create_task(call._watchdog())
        try:
            with pytest.raises(OSError, match="audio device stopped"):
                await asyncio.wait_for(drain, 20)
            return watchdog.done()
        finally:
            watchdog.cancel()
            await asyncio.gather(watchdog, return_exceptions=True)

    assert asyncio.run(scenario()) is False   # the speaker's error, before the idle timeout


class BrokenRoom(DeviceOutput):
    @property
    def queue_bytes(self):
        raise RuntimeError("no room to report")


def test_an_output_whose_room_cannot_be_read_is_paced_as_undeclared(monkeypatch):
    output = BrokenRoom([1000.0], 0.04, 1, capacity=8)
    play_reply(monkeypatch, output, 25)
    assert len(output.writes) == 25 and output.short_pulls == 0 and output.refused == 0


def test_a_declared_room_under_two_frames_is_paced_as_undeclared(monkeypatch):
    output = DeviceOutput([1000.0], 0.04, 1, capacity=1.5, room=1.5)
    play_reply(monkeypatch, output, 125)
    assert len(output.writes) == 125 and output.short_pulls == 0 and output.refused == 0


def test_a_device_that_pulls_eight_frames_at_once_stays_fed(monkeypatch):
    output = DeviceOutput([1000.0], 0.32, 8)  # a 320 ms sound-device period
    play_reply(monkeypatch, output, 125)
    assert len(output.writes) == 125 and output.short_pulls == 0
    assert output.writes[-1] - output.writes[0] <= 125 * voice.FRAME_SECONDS


def test_next_slot_keeps_the_schedule_until_a_frame_is_late():
    frame = voice.FRAME_SECONDS
    # A slow send doesn't drift, short frames included.
    assert voice.next_slot(10.0, 10.009, 10.03, frame) == pytest.approx(10.0 + frame)
    assert voice.next_slot(10.0, 10.005, 10.006, frame / 2) == pytest.approx(10.0 + frame / 2)
    # Started late, or the send lock held it past the next slot: restart.
    assert voice.next_slot(10.0, 10.011, 10.012, frame) == pytest.approx(10.012 + frame)
    assert voice.next_slot(10.0, 10.0, 10.08, frame) == pytest.approx(10.08 + frame)


def test_barge_in_silences_the_words_of_the_reply_it_cuts_before_its_audio():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, line(created("r1")) + line(said("Sure ")))
        await wait_until(lambda: TranscriptDelta("r1", "Sure ") in events)
        await call.barge_in()
        assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
        await chunk(vm, media, b"".join(map(line, [said("thing"), audio("p1", TONE), done("r1", "cancelled")])))
        await wait_until(lambda: ResponseDone("r1", "cancelled") in events)

    assert run_call(script) == [
        ResponseStarted("r1"),
        TranscriptDelta("r1", "Sure "),
        ResponseDone("r1", "cancelled"),
    ]


def test_caller_speech_drops_only_the_words_of_the_reply_it_cuts():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            created("r1"), said("Sure "), speech("item-2"), said("thing"),
            created("r2"), said("Yes"), audio("p2", HALF), turn("item-2", "sub-2"),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        ResponseStarted("r1"),
        TranscriptDelta("r1", "Sure "),
        ResponseStarted("r2"),
        Working(True),
        TranscriptDelta("r2", "Yes"),
        AudioChunk("r2", 0, HALF),
    ]


def test_barge_in_callback_failure_cancels_response_and_ends_call():
    failure = RuntimeError("synthetic observer failure")
    events = []

    def observe(event):
        events.append(event)
        if isinstance(event, PlaybackFlushed):
            raise failure

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=observe,
                             cleanup_timeout=0.2)
            task = asyncio.create_task(call.run(silent_source(), output))
            try:
                media, start = await admit(vm)
                await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE * 5)))
                await output.written.wait()
                await call.barge_in()
                assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
                await hangup(vm, media, start)
                with pytest.raises(RuntimeError, match="synthetic observer failure") as caught:
                    await task
                assert caught.value is failure
                assert call.end_call_acknowledged
                assert call.cleanup_error is None
                assert not session._requests
                assert [event for event in events if isinstance(event, PlaybackFlushed)] == [
                    PlaybackFlushed(("r1",)),
                ]
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

    asyncio.run(asyncio.wait_for(scenario(), 5))


def test_observer_cancellation_while_shutdown_flushes_still_ends_the_call():
    def observe(event):
        if isinstance(event, PlaybackFlushed):
            raise asyncio.CancelledError  # e.g. reading a cancelled task's result

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=observe,
                             cleanup_timeout=0.2)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE * 5)))
            await output.written.wait()
            task.cancel()
            await hangup(vm, media, start)
            with pytest.raises(asyncio.CancelledError):
                await task
            assert call.end_call_acknowledged
            assert not session._requests

    asyncio.run(asyncio.wait_for(scenario(), 5))


def test_unidentified_responses_and_legacy_audio_report_no_id():
    legacy = {"type": "response.output_audio.delta", "delta": base64.b64encode(HALF).decode()}

    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            said("early"), legacy, {"type": "response.created"}, legacy,
            {"type": "response.done", "response": {"id": "r9", "status": 7}},
        ])))
        await wait_until(lambda: len(output.pcm) == len(HALF) * 2)

    assert run_call(script) == [
        TranscriptDelta(None, "early"),
        AudioChunk(None, 0, HALF),
        ResponseStarted(None),
        AudioChunk(None, 480, HALF),
        ResponseDone("r9", None),
    ]


@pytest.mark.parametrize("observe", [False, True], ids=["audio_only", "observed"])
def test_held_fragments_play_as_whole_frames(observe):
    # Playback sleeps once per queued fragment, so held audio released in
    # tiny pieces would play slower than real time and miss the drain deadline.
    reply = TONE * 5
    fragments = [reply[i:i + 48] for i in range(0, len(reply), 48)]
    events = []
    writes = []

    class Frames(Output):
        def write(self, data):
            writes.append(len(data))
            super().write(data)

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Frames()
            call = VoiceCall(session, device_id="gadget-synthetic",
                             on_event=events.append if observe else None)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            held = [speech("item-1"), created("r1")]
            for index, pcm in enumerate(fragments):
                if index % 40 == 0:
                    held.append(said(f"w{index}"))
                held.append(audio("p1", pcm))
            await chunk(vm, media, b"".join(map(line, held)))
            await wait_until(lambda: call._waiting_bytes == len(reply))
            await chunk(vm, media, line(turn("item-1", "sub-1")))
            await wait_until(lambda: len(output.pcm) == len(reply))
            await chunk(vm, media, end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await asyncio.wait_for(task, 2) == "remote_end"
            assert output.pcm == reply

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert writes == [voice.FRAME_BYTES] * 5
    spoken = []
    for index in range(0, len(fragments), 40):
        spoken.append(TranscriptDelta("r1", f"w{index}"))
        spoken.append(AudioChunk("r1", index * 24, reply[index * 48:(index + 40) * 48]))
    assert events == ([ResponseStarted("r1"), Working(True)] + spoken if observe else [])


def test_held_words_between_frame_boundaries_split_the_reply_where_they_fall():
    reply = TONE * 5
    words = {0: "One ", 25: "two ", 90: "three ", 170: "four"}  # said before these 48-byte fragments
    events = []
    writes = []

    class Frames(Output):
        def write(self, data):
            writes.append(len(data))
            super().write(data)

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Frames()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            held = [speech("item-1"), created("r1")]
            for index in range(len(reply) // 48):
                if index in words:
                    held.append(said(words[index]))
                held.append(audio("p1", reply[index * 48:(index + 1) * 48]))
            await chunk(vm, media, b"".join(map(line, held)))
            await wait_until(lambda: call._waiting_bytes == len(reply))
            await chunk(vm, media, line(turn("item-1", "sub-1")))
            await wait_until(lambda: len(output.pcm) == len(reply))
            await chunk(vm, media, end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await asyncio.wait_for(task, 2) == "remote_end"
            assert output.pcm == reply

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert writes == [1200, 1920, 1200, 1920, 1920, 1440]
    assert events == [
        ResponseStarted("r1"), Working(True),
        TranscriptDelta("r1", "One "), AudioChunk("r1", 0, reply[:1200]),
        TranscriptDelta("r1", "two "), AudioChunk("r1", 600, reply[1200:4320]),
        TranscriptDelta("r1", "three "), AudioChunk("r1", 2160, reply[4320:8160]),
        TranscriptDelta("r1", "four"), AudioChunk("r1", 4080, reply[8160:]),
    ]


@pytest.mark.parametrize("observe", [False, True], ids=["audio_only", "observed"])
def test_many_held_fragments_within_the_byte_limit_still_play(observe):
    reply = (TONE * 103)[:4097 * 48]  # 4,097 fragments, about 4.1 s

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic",
                             on_event=[].append if observe else None)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(speech("item-1")) + line(created("r1")))
            for start_at in range(0, len(reply), 48 * 200):
                part = reply[start_at:start_at + 48 * 200]
                await chunk(vm, media, b"".join(
                    line(audio("p1", part[i:i + 48])) for i in range(0, len(part), 48)))
            while call._waiting_bytes < len(reply):
                await asyncio.sleep(0.01)
            await chunk(vm, media, line(turn("item-1", "sub-1")), end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == reply

    asyncio.run(asyncio.wait_for(scenario(), 15))


def test_audio_announced_before_a_callback_failure_is_reported_flushed():
    failure = RuntimeError("synthetic observer failure")
    events = []

    def observe(event):
        events.append(event)
        if event == TranscriptDelta("r1", "boom"):
            raise failure

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=observe,
                             cleanup_timeout=0.2)
            task = asyncio.create_task(call.run(silent_source(), Output()))
            try:
                media, start = await admit(vm)
                await chunk(vm, media, b"".join(map(line, [
                    speech("item-1"), created("r1"), audio("p1", TONE * 5), said("boom"),
                ])))
                await wait_until(lambda: len(call._waiting) == 2)
                await chunk(vm, media, line(turn("item-1", "sub-1")))
                await hangup(vm, media, start)
                with pytest.raises(RuntimeError, match="synthetic observer failure"):
                    await task
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert events[-3:] == [AudioChunk("r1", 0, TONE * 5), TranscriptDelta("r1", "boom"),
                           PlaybackFlushed(("r1",))]


def turn_settled(submission=None, pending=None):
    event = {"type": "hatch.voice.turn_settled"}
    if submission is not None:
        event["response_message_id"] = submission
    if pending is not None:
        event["async_handoffs_pending"] = pending
    return event


def working_after(*batches):
    async def script(vm, media, call, output, events):
        for batch in batches:
            await chunk(vm, media, b"".join(map(line, batch)) + line(created("mark")))
            await wait_until(lambda: ResponseStarted("mark") in events)
            events.append("|")
            del events[events.index(ResponseStarted("mark"))]

    return [event if event == "|" else event.working
            for event in run_call(script) if event == "|" or isinstance(event, Working)]


def test_working_stops_at_a_spoken_approval_boundary_until_the_next_caller_turn():
    assert working_after(
        [turn("item-1", "sub-1")],
        [turn_settled(pending=1)],  # an approval prompt: it may name no caller turn
        [turn_settled("sub-1", pending=1)],  # still waiting on the caller
        [turn("item-2", "sub-2")],
        [turn_settled("sub-2", pending=0)],  # retires sub-1 too: nothing is pending
    ) == [True, "|", False, "|", "|", True, "|", False, "|"]


def test_a_nothing_pending_settlement_retires_turns_it_does_not_name_except_one_awaiting_its_reply():
    assert working_after(
        [turn("item-1", "sub-1"), created("r1"), done("r1"), turn("item-2", "sub-2")],
        [turn_settled(pending=0)],  # retires sub-1; keeps sub-2, whose reply hasn't finished
        [turn_settled("sub-1", pending=0)],  # a repeat changes nothing
        [turn_settled(pending=0)],  # keeps it only once
    ) == [True, "|", "|", "|", False, "|"]


def test_a_finished_reply_does_not_keep_its_turn_through_a_nothing_pending_settlement():
    reply = {"type": "response.created", "response": {"id": "r1", "submission_message_id": "sub-1"}}
    assert working_after(
        [turn("item-1", "sub-1"), reply, done("r1")],
        [turn_settled(pending=0)],
    ) == [True, "|", False, "|"]


def test_a_replayed_older_turn_does_not_become_the_turn_awaiting_its_reply():
    assert working_after(
        [turn("item-1", "sub-1"), created("r1"), done("r1"),
         turn("item-2", "sub-2"), created("r2"), done("r2")],
        [turn("item-1", "sub-1")],  # a valid replay: both replies already finished
        [turn_settled(pending=0)],
    ) == [True, "|", "|", False, "|"]


@pytest.mark.parametrize("pending", ["0", -1, 0.0, 1e0, True, None])
def test_only_plain_handoff_counts_change_working(pending):
    assert working_after(
        [turn("item-1", "sub-1"), created("r1"), done("r1")],
        [turn_settled(pending=pending)],
    ) == [True, "|", "|"]


def test_a_barge_in_flush_failure_after_the_call_ended_is_raised_to_the_caller():
    failure = RuntimeError("synthetic flush failure")

    async def scenario():
        call = VoiceCall(None, device_id="gadget-synthetic", on_event=[].append)
        call._remote_ended = True

        def fail():
            raise failure

        call._apply_reply_flush = fail
        call._barge_in_failure = asyncio.get_running_loop().create_future()
        await call.barge_in()  # a running call ends with it instead
        assert call._barge_in_failure.exception() is failure
        with pytest.raises(RuntimeError, match="synthetic flush failure"):
            await call.barge_in()  # nothing awaits the finished call's future

    asyncio.run(scenario())


class FlushFailsOnce(Output):
    def __init__(self, failure=None):
        super().__init__()
        self.failure = failure

    def flush(self):
        super().flush()
        failure, self.failure = self.failure, None
        if failure is not None:
            raise failure


@pytest.mark.parametrize("failing", ["callback", "output"])
@pytest.mark.parametrize("failure_type", [asyncio.CancelledError, KeyboardInterrupt, SystemExit,
                                          StopIteration])
def test_barge_in_routes_every_flush_failure_through_run(failing, failure_type, caplog):
    failure = failure_type("synthetic flush failure")

    def observe(event):
        if failing == "callback" and isinstance(event, PlaybackFlushed):
            raise failure

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = FlushFailsOnce(failure if failing == "output" else None)
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=observe,
                             cleanup_timeout=0.2)

            async def run():
                try:
                    return await call.run(silent_source(), output)
                except BaseException as exc:
                    return exc

            task = asyncio.create_task(run())
            try:
                media, start = await admit(vm)
                await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE * 5)))
                await output.written.wait()
                raised = None
                try:
                    await call.barge_in()
                except BaseException as exc:
                    raised = exc
                assert raised is None
                assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
                await hangup(vm, media, start)
                result = await task
                if failure_type is StopIteration:
                    assert type(result) is RuntimeError
                    assert result.__cause__ is failure
                else:
                    assert result is failure
                assert call.end_call_acknowledged
                assert call.cleanup_error is None
                assert not session._requests
                assert caplog.messages == []
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

    asyncio.run(asyncio.wait_for(scenario(), 5))


@pytest.mark.parametrize("observe", [False, True], ids=["audio_only", "observed"])
def test_a_barge_in_flush_failure_at_any_moment_as_the_call_ends_is_raised_exactly_once(observe):
    async def outcome(k):
        failure = RuntimeError("synthetic flush failure")
        async with connected(register_device=False) as (session, vm, unused):
            output = FlushFailsOnce()
            observer = {"on_event": [].append} if observe else {}
            call = VoiceCall(session, device_id="gadget-synthetic", **observer)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            raised = []

            async def barge_in_as_the_call_ends():
                while call.reason != "remote_end":
                    await asyncio.sleep(0)
                for _ in range(k):
                    await asyncio.sleep(0)
                output.failure = failure
                try:
                    await call.barge_in()
                except RuntimeError as exc:
                    raised.append(exc)

            barger = asyncio.create_task(barge_in_as_the_call_ends())
            await chunk(vm, media, line(created("r1")) + line(done("r1")), end=True)
            await hangup(vm, media, start, media_ended=True)
            try:
                await asyncio.wait_for(task, 2)
            except RuntimeError as exc:
                raised.append(exc)
            await asyncio.wait_for(barger, 1)
            assert output.failure is None  # the barge-in's flush did fail
            return [exc for exc in raised if exc is failure] == [failure]

    async def scenario():
        return [k for k in range(8) if not await asyncio.wait_for(outcome(k), 5)]

    assert asyncio.run(scenario()) == []


@pytest.mark.parametrize("order", ["barge_in_then_hang_up", "hang_up_then_barge_in"])
def test_a_barge_in_flush_failure_next_to_hangup_is_not_lost(order, caplog):
    failure = OSError("synthetic flush failure")
    seen = []

    async def scenario(reply_open):
        async with connected(register_device=False) as (session, vm, unused):
            output = FlushFailsOnce()
            call = VoiceCall(session, device_id="gadget-synthetic", cleanup_timeout=0.5)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await wait_until(call.ready.is_set)
            if reply_open:
                await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE * 5)))
                await output.written.wait()
            output.failure = failure

            async def silence_speaker():
                try:
                    await call.barge_in()
                except OSError as exc:
                    seen.append(exc)

            if order == "barge_in_then_hang_up":
                await silence_speaker()
                task.cancel()
            else:
                task.cancel()
                await silence_speaker()
            end = await vm.next_frame()
            while end.kind == "body_chunk":  # quiet appends, and response.cancel if sent
                assert json.loads(end.value.data)["type"] in (
                    "input_audio_buffer.append", "response.cancel")
                end = await vm.next_frame()
            assert end.kind == "request" and end.value.path == "/voice/end-call"
            await reply_to(vm, end.stream_id, b'{"ok":true,"result":{"ok":true}}', end=True)
            final = await vm.next_frame()
            assert final.stream_id == media and final.value.end_body
            await chunk(vm, media, end=True)
            try:
                await task
            except asyncio.CancelledError:
                pass
            except OSError as exc:
                seen.append(exc)
            assert call.end_call_acknowledged

    for reply_open in (False, True):
        seen.clear()
        caplog.clear()
        asyncio.run(asyncio.wait_for(scenario(reply_open), 5))
        logged = [record for record in caplog.records
                  if record.exc_info and record.exc_info[1] is failure
                  or "OSError" in record.getMessage()]
        assert (len(seen), len(logged)) in [(1, 0), (0, 1)]
        assert all(record.exc_info is None for record in logged)
        assert "synthetic flush failure" not in caplog.text


def test_barge_in_failure_is_logged_when_shutdown_raises_another_error(caplog):
    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = FlushFailsOnce()
            call = VoiceCall(session, device_id="gadget-synthetic", cleanup_timeout=0.5)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await call.ready.wait()
            output.failure = OSError("synthetic flush failure")
            await call.barge_in()
            output.failure = asyncio.CancelledError()
            await hangup(vm, media, start)
            with pytest.raises(asyncio.CancelledError):
                await task
            assert call.end_call_acknowledged

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert caplog.messages == ["voice barge-in flush failed (OSError)"]


@pytest.mark.parametrize("callback_failure", [None, ValueError, asyncio.CancelledError])
@pytest.mark.parametrize("path", ["barge_in", "caller_speech", "shutdown"])
def test_audio_discarded_by_a_failing_output_flush_is_still_reported_flushed(path, callback_failure, caplog):
    failure = RuntimeError("synthetic flush failure")
    events = []

    def observe(event):
        events.append(event)
        if callback_failure is not None and isinstance(event, PlaybackFlushed):
            raise callback_failure("synthetic observer failure")

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = FlushFailsOnce(failure)
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=observe,
                             cleanup_timeout=0.2)
            task = asyncio.create_task(call.run(silent_source(), output))
            try:
                media, start = await admit(vm)
                await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE * 5)))
                await output.written.wait()
                if path == "barge_in":
                    await call.barge_in()
                    assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
                elif path == "caller_speech":
                    await chunk(vm, media, line(speech("item-2")))
                else:
                    task.cancel()  # shutdown's flush fails once; cleanup's flush succeeds
                await hangup(vm, media, start)
                with pytest.raises(asyncio.CancelledError if path == "shutdown" else RuntimeError) as caught:
                    await task
                if path != "shutdown":
                    assert caught.value is failure
                assert call.end_call_acknowledged
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert events == [
        ResponseStarted("r1"), AudioChunk("r1", 0, TONE * 5), PlaybackFlushed(("r1",)),
    ]
    if callback_failure is not None:
        assert caplog.messages.count(
            "voice playback observer failed (%s)" % callback_failure.__name__) == 1
    assert "synthetic observer failure" not in caplog.text


class DeviceQueue(Output):
    """A sound card's queue: write() says how much is queued, flush() discards
    it and says how much. A failing flush raises before discarding anything."""

    def __init__(self, failure):
        super().__init__()
        self.queued = bytearray()
        self.failure = failure

    def write(self, data):
        super().write(data)
        self.queued.extend(data)
        return len(self.queued)

    def flush(self):
        super().flush()
        failure, self.failure = self.failure, None
        if failure is not None:
            raise failure
        discarded = len(self.queued)
        self.queued.clear()
        return discarded


@pytest.mark.parametrize("path", ["barge_in", "caller_speech", "shutdown"])
def test_queued_audio_kept_through_a_failing_flush_is_reported_when_discarded(path):
    # The failed flush keeps r1 in the output queue until shutdown or cleanup.
    failure = RuntimeError("synthetic flush failure")
    events = []

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = DeviceQueue(failure)
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append,
                             cleanup_timeout=0.2)
            task = asyncio.create_task(call.run(silent_source(), output))
            try:
                media, start = await admit(vm)
                await chunk(vm, media, line(created("r1")) + line(audio("p1", TONE)))
                await output.written.wait()
                if path == "barge_in":
                    await call.barge_in()
                    assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
                elif path == "caller_speech":
                    await chunk(vm, media, line(speech("item-2")))
                else:
                    task.cancel()  # shutdown's flush fails; cleanup's flush succeeds
                await hangup(vm, media, start)
                with pytest.raises(asyncio.CancelledError if path == "shutdown" else RuntimeError) as caught:
                    await task
                if path != "shutdown":
                    assert caught.value is failure
                assert call.end_call_acknowledged
                assert output.queued == b""
            finally:
                task.cancel()
                await asyncio.gather(task, return_exceptions=True)

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert events == [ResponseStarted("r1"), AudioChunk("r1", 0, TONE), PlaybackFlushed(("r1",))]


@pytest.mark.parametrize("words, expected", [
    ([said("Look \ud83d"), said("\ude00")],
     [TranscriptDelta("r1", "Look \ud83d"), TranscriptDelta("r1", "\ude00")]),
    ([transcript("Look \ud83d")], [TranscriptDone("r1", "Look \ud83d")]),
], ids=["split_emoji", "transcript_done"])
def test_held_surrogates_survive_provider_replacement(words, expected):
    events = []

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = Output()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, b"".join(map(line, [
                speech(), created("r1"), audio("p1", TONE), *words,
                audio("p2", HALF), turn(),
            ])), end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == HALF

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert events == [
        ResponseStarted("r1"), Working(True), *expected, AudioChunk("r1", 0, HALF),
    ]


class DiscardedSamples:
    def __bool__(self):
        raise ValueError("synthetic ambiguous truth value")


class DiscardedCount(int):
    def __bool__(self):
        raise ValueError("synthetic count truth test")


def test_audio_only_call_ignores_output_flush_return_value():
    class SamplesOutput(Output):
        def flush(self):
            super().flush()
            return DiscardedSamples()

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = SamplesOutput()
            call = VoiceCall(session, device_id="gadget-synthetic")
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(audio("p1", TONE)))
            await output.written.wait()
            await chunk(vm, media, b"".join(map(line, [
                speech("item-2"), turn("item-2", "sub-2"), audio("p2", HALF),
            ])), end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == TONE + HALF

    asyncio.run(asyncio.wait_for(scenario(), 5))


@pytest.mark.parametrize("discarded, expected", [
    (DiscardedSamples(), []),
    (True, []),
    (1.5, []),
    (DiscardedCount(len(HALF)), [PlaybackFlushed(("r1",))]),
], ids=["samples", "bool", "float", "integral"])
def test_only_integral_output_flush_counts_report_discarded_audio(discarded, expected):
    events = []

    class BufferedOutput(Output):
        def write(self, data):
            super().write(data)
            return len(data)

        def flush(self):
            super().flush()
            return discarded

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = BufferedOutput()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(created("r1")) + line(audio("p1", HALF)))
            await output.written.wait()
            await call.barge_in()
            assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
            await chunk(vm, media, end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == HALF

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert events == [ResponseStarted("r1"), AudioChunk("r1", 0, HALF), *expected]


@pytest.mark.parametrize("queued, expected", [
    (DiscardedSamples(), []),
    (True, []),
    (1.5, []),
    (DiscardedCount(len(HALF)), [PlaybackFlushed(("r1",))]),
], ids=["samples", "bool", "float", "integral"])
def test_only_integral_output_write_counts_track_queued_audio(queued, expected):
    events = []

    class BufferedOutput(Output):
        def write(self, data):
            super().write(data)
            return queued

        def flush(self):
            super().flush()
            return len(HALF)

    async def scenario():
        async with connected(register_device=False) as (session, vm, unused):
            output = BufferedOutput()
            call = VoiceCall(session, device_id="gadget-synthetic", on_event=events.append)
            task = asyncio.create_task(call.run(silent_source(), output))
            media, start = await admit(vm)
            await chunk(vm, media, line(created("r1")) + line(audio("p1", HALF)))
            await output.written.wait()
            await call.barge_in()
            assert await next_event(vm) == {"type": "response.cancel", "response_id": "r1"}
            await chunk(vm, media, end=True)
            await hangup(vm, media, start, media_ended=True)
            assert await task == "remote_end"
            assert output.pcm == HALF

    asyncio.run(asyncio.wait_for(scenario(), 5))
    assert events == [ResponseStarted("r1"), AudioChunk("r1", 0, HALF), *expected]


@pytest.mark.parametrize("response_id", [None, "r1"], ids=["unnamed", "same_id"])
def test_held_words_of_a_reply_whose_only_audio_was_replaced_are_dropped(response_id):
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech(), created(response_id), audio("p1", TONE), said("old"),
            created(response_id), audio("p2", HALF), turn(),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        ResponseStarted(response_id), ResponseStarted(response_id), Working(True),
        AudioChunk(response_id, 0, HALF),
    ]


def test_held_words_of_a_reply_without_audio_survive_another_replys_drop():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech(), created(None), said("kept"), created(None), audio("p1", TONE),
            created("r2"), audio("p2", HALF), turn(),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        ResponseStarted(None), ResponseStarted(None), ResponseStarted("r2"), Working(True),
        TranscriptDelta(None, "kept"), AudioChunk("r2", 0, HALF),
    ]


def test_a_dropped_streams_trailing_silence_keeps_a_later_replys_held_words():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech("item-1"), turn("item-0", "sub-0"), created("r1"), audio("p1", TONE),
            speech("item-2"), created("r2"), said("kept"), audio("p1", b"\0" * len(TONE)),
            created("r3"), audio("p2", TONE), audio("p3", HALF), turn("item-2", "sub-2"),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        Working(True), ResponseStarted("r1"), ResponseStarted("r2"), ResponseStarted("r3"),
        TranscriptDelta("r2", "kept"), AudioChunk("r3", 0, HALF),
    ]


def test_held_words_of_an_unnamed_reply_are_dropped_with_its_replaced_audio():
    async def script(vm, media, call, output, events):
        await chunk(vm, media, b"".join(map(line, [
            speech(), {"type": "response.created"}, audio("p1", TONE), said("old"),
            {"type": "response.created"}, said("new"), audio("p2", HALF), turn(),
        ])))
        await wait_until(lambda: output.pcm == HALF)

    assert run_call(script) == [
        ResponseStarted(None), ResponseStarted(None), Working(True),
        TranscriptDelta(None, "new"), AudioChunk(None, 0, HALF),
    ]
