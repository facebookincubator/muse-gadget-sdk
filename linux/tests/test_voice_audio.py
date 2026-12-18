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
import math
import struct
import sys
import uuid
from types import SimpleNamespace

import pytest

from musegadget.voice_audio import AudioSocketAudio, AudioSocketError, AudioSocketHangup, LiveAudio, Pcm48To24
from musegadget.voice_call import FRAME_BYTES


class FakeStream:
    def __init__(self, **options):
        self.options = options
        self.active = False
        self.closed = False
        self.calls = []

    def start(self):
        self.calls.append("start")
        self.active = True

    def abort(self):
        self.calls.append("abort")
        self.active = False

    def close(self):
        self.calls.append("close")
        self.active = False
        self.closed = True


class PortAudioError(Exception):
    pass


class SocketWriter:
    def __init__(self):
        self.packets = []
        self.transport = SimpleNamespace(get_write_buffer_size=lambda: 0)

    def write(self, data):
        self.packets.append(data)

    def is_closing(self):
        return False


def audiosocket_packet(kind, payload=b""):
    return struct.pack("!BH", kind, len(payload)) + payload


def open_audio(monkeypatch, input_rates, output_rates):
    def checker(rates):
        def check(device, channels, dtype, samplerate):
            if samplerate not in rates:
                raise PortAudioError("Invalid sample rate")
        return check

    def output_stream(**options):
        checker(output_rates)(None, options["channels"], options["dtype"], options["samplerate"])
        return FakeStream(**options)

    monkeypatch.setitem(sys.modules, "sounddevice", SimpleNamespace(
        RawStream=output_stream, RawInputStream=FakeStream, RawOutputStream=output_stream,
        PortAudioError=PortAudioError, check_input_settings=checker(input_rates),
        check_output_settings=checker(output_rates),
        query_devices=lambda kind: {"name": "USB Mic" if kind == "input" else "USB Speaker",
                                    "default_samplerate": 44100.0}))
    return LiveAudio()


@pytest.fixture(params=[(24000, 48000), (48000, 44100)])
def audio(monkeypatch, request):
    result = open_audio(monkeypatch, request.param, (24000,))
    try:
        yield result
    finally:
        result.close()


@pytest.fixture
def resampled_audio(monkeypatch):
    result = open_audio(monkeypatch, (48000, 44100), (24000,))
    try:
        yield result
    finally:
        result.close()


def playback(audio):
    blocksize = audio._output_stream.options["blocksize"]
    output = bytearray(blocksize * 2)
    callback = audio._output_stream.options["callback"]
    if audio._input_stream is audio._output_stream:
        callback(b"\0" * FRAME_BYTES, output, 960, None, None)
    else:
        callback(output, blocksize, None, None)
    return bytes(output)


def test_capture_prefers_native_24k(monkeypatch):
    monkeypatch.setitem(sys.modules, "sounddevice", SimpleNamespace(
        RawStream=FakeStream, PortAudioError=PortAudioError,
        check_input_settings=lambda **options: None,
        check_output_settings=lambda **options: None))
    audio = LiveAudio()
    try:
        assert audio._input_stream is audio._output_stream
        assert audio._input_stream.options["samplerate"] == 24000
        assert audio._input_stream.options["blocksize"] == 960
        assert audio._input_stream.calls == ["start"]
        pcm = struct.pack("<hhhh", 32767, -32768, 1000, -1000) * 240
        output = bytearray(FRAME_BYTES)
        audio._input_stream.options["callback"](pcm, output, 960, None, None)
        assert audio._capture.get_nowait() == pcm
        assert output == b"\0" * FRAME_BYTES
    finally:
        audio.close()
    assert audio._input_stream.calls == ["start", "abort", "close"]


def test_capture_falls_back_to_48k_independently_of_playback(resampled_audio):
    assert resampled_audio._input_stream.options["samplerate"] == 48000
    assert resampled_audio._input_stream.options["blocksize"] == 1920
    assert resampled_audio._output_stream.options["samplerate"] == 24000
    assert resampled_audio._output_stream.options["blocksize"] == 960


def test_capture_rejects_microphone_without_24k_or_48k(monkeypatch):
    with pytest.raises(OSError, match=r"'USB Mic' supports neither 24 kHz nor 48 kHz \(native rate: 44100 Hz\)"):
        open_audio(monkeypatch, (44100,), (24000,))


def test_resampled_capture_yields_24k_frames(resampled_audio):
    tone = struct.pack("<h", 1000) * 1920
    for _ in range(2):
        resampled_audio._input_stream.options["callback"](tone, 1920, None, None)
    resampled_audio._capture.get_nowait()
    frame = resampled_audio._capture.get_nowait()
    assert frame == struct.pack("<h", 1000) * 960  # unity DC gain once settled


def test_decimator_ignores_chunk_boundaries():
    pcm = b"".join(struct.pack("<h", (i * 997) % 20000 - 10000) for i in range(4000))
    whole = Pcm48To24().feed(pcm)
    chunked = Pcm48To24()
    pieces, offset = [], 0
    for size in (2, 6, 202, 1000, 1, 3):
        size *= 2
        pieces.append(chunked.feed(pcm[offset:offset + size]))
        offset += size
    pieces.append(chunked.feed(pcm[offset:]))
    assert b"".join(pieces) == whole


def tone_level_db(frequency):
    """Steady-state output level of a 48 kHz tone after decimation."""
    amplitude = 16000
    tone = struct.pack("<9600h", *(
        round(amplitude * math.sin(2 * math.pi * frequency * i / 48000)) for i in range(9600)))
    out = struct.unpack("<4800h", Pcm48To24().feed(tone))[200:]
    rms = math.sqrt(sum(v * v for v in out) / len(out))
    return 20 * math.log10(max(rms, 1e-9) / (amplitude / math.sqrt(2)))


def test_decimator_passes_speech_band_and_rejects_aliases():
    for frequency in (300, 1000, 4000, 8000):
        assert abs(tone_level_db(frequency)) < 0.2
    # Above the 24 kHz output's 12 kHz Nyquist a tone would fold back into
    # the speech band; the low-pass must suppress it first.
    for frequency in (13000, 15000, 20000):
        assert tone_level_db(frequency) < -50


def test_decimator_output_is_clamped_to_pcm16():
    square = struct.pack("<h", 32767) * 64 + struct.pack("<h", -32768) * 64
    out = struct.unpack("<256h", Pcm48To24().feed(square * 4))
    assert max(out) == 32767 and min(out) == -32768


def test_audiosocket_24khz_handles_dtmf_and_hangup():
    async def scenario():
        reader = asyncio.StreamReader()
        writer = SocketWriter()
        stream_id = uuid.uuid4()
        first = struct.pack("<480h", *([1000] * 480))
        second = struct.pack("<480h", *([2000] * 480))
        reader.feed_data(
            audiosocket_packet(0x01, stream_id.bytes)
            + audiosocket_packet(0x13, b"\0\0")
        )
        audio = AudioSocketAudio(reader, writer)
        assert await audio.read_uuid() == stream_id
        await audio.start()
        frames = audio.frames()
        reader.feed_data(
            audiosocket_packet(0x13, first)
            + audiosocket_packet(0x13, second)
            + audiosocket_packet(0x03, b"5")
            + audiosocket_packet(0x00)
        )
        assert len(await frames.__anext__()) == FRAME_BYTES
        with pytest.raises(AudioSocketHangup):
            await frames.__anext__()

        audio.write(struct.pack("<960h", *([1000] * 960)))
        kind, length = struct.unpack("!BH", writer.packets[0][:3])
        assert kind == 0x13 and length == FRAME_BYTES
        assert len(writer.packets[0]) == FRAME_BYTES + 3

    asyncio.run(scenario())


@pytest.mark.parametrize("unsupported_type", (0x10, 0x11))
def test_audiosocket_24khz_preserves_pcm_and_rejects_other_sample_rates(unsupported_type):
    async def scenario():
        reader = asyncio.StreamReader()
        writer = SocketWriter()
        pcm = struct.pack("<960h", *([1000] * 960))
        reader.feed_data(audiosocket_packet(0x01, uuid.uuid4().bytes)
                         + audiosocket_packet(0x13, b"\0\0"))
        audio = AudioSocketAudio(reader, writer)
        await audio.read_uuid()
        await audio.start()
        frames = audio.frames()
        reader.feed_data(audiosocket_packet(0x13, pcm))
        assert await frames.__anext__() == pcm
        audio.write(pcm)
        assert writer.packets == [audiosocket_packet(0x13, pcm)]

        reader = asyncio.StreamReader()
        reader.feed_data(audiosocket_packet(0x01, uuid.uuid4().bytes)
                         + audiosocket_packet(unsupported_type, pcm))
        audio = AudioSocketAudio(reader, SocketWriter())
        await audio.read_uuid()
        with pytest.raises(AudioSocketError, match="only 24 kHz AudioSocket PCM is supported"):
            await audio.start()

    asyncio.run(scenario())


def test_audiosocket_pads_the_last_partial_frame_before_hangup():
    async def scenario():
        reader = asyncio.StreamReader()
        partial = struct.pack("<240h", *([1000] * 240))
        reader.feed_data(audiosocket_packet(0x01, uuid.uuid4().bytes)
                         + audiosocket_packet(0x13, b"\0\0"))
        audio = AudioSocketAudio(reader, SocketWriter())
        await audio.read_uuid()
        await audio.start()
        frames = audio.frames()
        reader.feed_data(audiosocket_packet(0x13, partial) + audiosocket_packet(0x00))
        assert await frames.__anext__() == partial.ljust(FRAME_BYTES, b"\0")
        with pytest.raises(AudioSocketHangup):
            await frames.__anext__()

    asyncio.run(scenario())


def test_audiosocket_connection_close_is_a_clean_hangup_and_flushes_partial_audio():
    async def scenario():
        reader = asyncio.StreamReader()
        partial = struct.pack("<240h", *([1000] * 240))
        reader.feed_data(audiosocket_packet(0x01, uuid.uuid4().bytes)
                         + audiosocket_packet(0x13, b"\0\0"))
        audio = AudioSocketAudio(reader, SocketWriter())
        await audio.read_uuid()
        await audio.start()
        frames = audio.frames()
        reader.feed_data(audiosocket_packet(0x13, partial))
        reader.feed_eof()
        assert await frames.__anext__() == partial.ljust(FRAME_BYTES, b"\0")
        with pytest.raises(AudioSocketHangup):
            await frames.__anext__()

    asyncio.run(scenario())


@pytest.mark.parametrize(
    ("trailing", "message"),
    [(b"\x13\x00", "truncated AudioSocket packet header"),
     (b"\x13\x00\x02\x00", "truncated AudioSocket packet payload")],
)
def test_audiosocket_reports_truncated_packets_instead_of_clean_hangup(trailing, message):
    async def scenario():
        reader = asyncio.StreamReader()
        reader.feed_data(audiosocket_packet(0x01, uuid.uuid4().bytes) + trailing)
        reader.feed_eof()
        audio = AudioSocketAudio(reader, SocketWriter())
        await audio.read_uuid()
        with pytest.raises(AudioSocketError, match=message):
            await audio.start()

    asyncio.run(scenario())


@pytest.mark.parametrize(("length", "message"), [
    (15, "must contain 16 bytes"),
])
def test_audiosocket_uuid_rejects_invalid_packet_length_before_payload(length, message):
    async def scenario():
        reader = asyncio.StreamReader()
        reader.feed_data(struct.pack("!BH", 0x01, length))
        audio = AudioSocketAudio(reader, SocketWriter())
        with pytest.raises(AudioSocketError, match=message):
            await audio.read_uuid()

    asyncio.run(scenario())


def test_audiosocket_bounds_output_when_peer_stops_reading():
    async def scenario():
        reader = asyncio.StreamReader()
        reader.feed_data(audiosocket_packet(0x01, uuid.uuid4().bytes) + audiosocket_packet(0x13, b"\0\0"))
        writer = SocketWriter()
        audio = AudioSocketAudio(reader, writer)
        await audio.read_uuid()
        await audio.start()
        writer.transport.get_write_buffer_size = lambda: 8 * (FRAME_BYTES + 3)
        with pytest.raises(OSError, match="output buffer full or closed"):
            audio.write(b"\0" * FRAME_BYTES)

    asyncio.run(scenario())


def test_audiosocket_drops_pre_ready_audio_and_bounds_ready_queue():
    async def scenario():
        reader = asyncio.StreamReader()
        writer = SocketWriter()
        stream_id = uuid.uuid4()
        pcm = lambda value: struct.pack("<960h", *([value] * 960))
        reader.feed_data(audiosocket_packet(0x01, stream_id.bytes)
                         + audiosocket_packet(0x13, pcm(100)))
        audio = AudioSocketAudio(reader, writer)
        await audio.read_uuid()
        await audio.start()
        assert audio.backlog_bytes == 0
        frames = audio.frames()
        for value in range(12):
            reader.feed_data(audiosocket_packet(0x13, pcm(value)))
        first = await frames.__anext__()
        second = await frames.__anext__()
        assert len(first) == FRAME_BYTES
        assert struct.unpack("<h", first[:2])[0] == 4
        assert struct.unpack("<h", second[:2])[0] == 5
        assert audio.backlog_bytes <= 8 * FRAME_BYTES

    asyncio.run(scenario())


def test_playback_preserves_pcm(audio):
    pcm = struct.pack("<hhhh", 32767, -32768, 1000, -1000) * 240
    audio.write(pcm)
    audio.write(pcm)
    assert playback(audio) == pcm
    assert playback(audio) == pcm
    assert audio._playback_bytes == 0


def test_partial_pcm_fragments_fill_callback_and_preserve_remainder(audio):
    first = struct.pack("<h", 1000) * 480
    second = struct.pack("<h", 2000) * 480
    audio.write(first)
    audio.write(second)
    assert playback(audio) == first + second  # no inserted half-frame silence
    assert audio._playback_bytes == 0

    first = struct.pack("<h", 1000) * 720
    second = struct.pack("<h", 2000) * 720
    audio.write(first)
    audio.write(second)
    assert playback(audio) == first + second[:480]
    assert playback(audio) == second[480:] + b"\0" * 960
    assert audio._playback_bytes == 0


def test_fragmented_playback_is_byte_bounded_and_flushable(audio):
    half = struct.pack("<h", 500) * 480
    for _ in range(16):
        audio.write(half)
    assert audio._playback_bytes == 8 * FRAME_BYTES
    with pytest.raises(OSError):
        audio.write(half)
    for _ in range(8):
        assert playback(audio) == half * 2
    assert audio._playback_bytes == 0
    audio.write(half)
    audio.flush()
    assert playback(audio) == b"\0" * FRAME_BYTES
    assert audio._playback_bytes == 0


@pytest.mark.parametrize("failure", ["duplex_start", "output_open", "input_start", "output_start"])
def test_initialization_failure_closes_opened_streams(monkeypatch, failure):
    streams = []

    class InputStream(FakeStream):
        def __init__(self, **options):
            super().__init__(**options)
            streams.append(self)

        def start(self):
            if failure == "input_start":
                raise PortAudioError("input start failed")
            super().start()

    class OutputStream(InputStream):
        def __init__(self, **options):
            if failure == "output_open":
                raise PortAudioError("output open failed")
            super().__init__(**options)

        def start(self):
            if failure == "output_start":
                raise PortAudioError("output start failed")
            super().start()

    class DuplexStream(InputStream):
        def start(self):
            raise PortAudioError("duplex start failed")

    def check_input_settings(**options):
        if failure != "duplex_start" and options["samplerate"] == 24000:
            raise PortAudioError("Invalid sample rate")

    def check_output_settings(**options):
        if failure != "duplex_start" and options["samplerate"] == 24000:
            raise PortAudioError("Invalid sample rate")

    monkeypatch.setitem(sys.modules, "sounddevice", SimpleNamespace(
        RawStream=DuplexStream, RawInputStream=InputStream, RawOutputStream=OutputStream,
        PortAudioError=PortAudioError, check_input_settings=check_input_settings,
        check_output_settings=check_output_settings))
    with pytest.raises(PortAudioError):
        LiveAudio()
    assert len(streams) == (1 if failure in ("duplex_start", "output_open") else 2)
    assert all(stream.closed and not stream.active for stream in streams)
    assert all(stream.calls.count("close") == 1 for stream in streams)


def test_playback_falls_back_to_48k_with_interpolation(monkeypatch):
    audio = open_audio(monkeypatch, (48000, 44100), (48000,))
    try:
        assert audio._input_stream.options["samplerate"] == 48000
        assert audio._input_stream.options["blocksize"] == 1920
        assert audio._output_stream.options["samplerate"] == 48000
        assert audio._output_stream.options["blocksize"] == 1920
        audio.write(struct.pack("<hh", 1000, 3000))
        out = playback(audio)
        assert len(out) == 2 * FRAME_BYTES
        assert struct.unpack("<6h", out[:12]) == (500, 1000, 2000, 3000, 1500, 0)
        assert audio._playback_bytes == 0
    finally:
        audio.close()


def test_playback_rejects_speaker_without_24k_or_48k(monkeypatch):
    with pytest.raises(OSError, match=r"'USB Speaker' supports neither 24 kHz nor 48 kHz \(native rate: 44100 Hz\)"):
        open_audio(monkeypatch, (48000,), (44100,))


def test_split_streams_for_native_capture_and_resampled_playback(monkeypatch):
    audio = open_audio(monkeypatch, (24000, 48000), (48000,))
    try:
        assert audio._input_stream is not audio._output_stream
        assert audio._input_stream.options["samplerate"] == 24000
        assert audio._decimator is None
        assert audio._output_stream.options["samplerate"] == 48000
        assert audio._output_stream.options["blocksize"] == 1920
        audio.write(struct.pack("<hh", 1000, 3000))
        out = playback(audio)
        assert len(out) == 2 * FRAME_BYTES
        assert struct.unpack("<6h", out[:12]) == (500, 1000, 2000, 3000, 1500, 0)
    finally:
        audio.close()


def test_playback_interpolation_is_continuous_across_callbacks(monkeypatch):
    audio = open_audio(monkeypatch, (48000,), (48000,))
    try:
        ramp = [8 * i for i in range(2 * 960)]
        # Uneven writes also leave a fragment remainder across the boundary.
        for start in range(0, len(ramp), 700):
            chunk = ramp[start:start + 700]
            audio.write(struct.pack(f"<{len(chunk)}h", *chunk))
        out = struct.unpack("<3840h", playback(audio) + playback(audio))
        # One continuous 24 kHz ramp gives one continuous 48 kHz ramp, with no
        # dip where one 40 ms callback ends and the next begins.
        assert out[1:] == tuple(4 * i for i in range(3839))
    finally:
        audio.close()


def test_flush_clears_48k_interpolation_history(monkeypatch):
    audio = open_audio(monkeypatch, (48000,), (48000,))
    try:
        audio.write(struct.pack("<960h", *[1000] * 960))
        audio.write(struct.pack("<960h", *[1000] * 960))
        assert struct.unpack("<1920h", playback(audio))[-1] == 1000
        audio.flush()
        assert audio._playback_bytes == 0
        audio.write(struct.pack("<h", 2000))
        # The next frame starts from silence, not from the discarded audio.
        assert struct.unpack("<4h", playback(audio)[:8]) == (1000, 2000, 1000, 0)
    finally:
        audio.close()
