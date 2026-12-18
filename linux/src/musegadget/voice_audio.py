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

"""WAV-first voice I/O; sounddevice/PortAudio is an optional live adapter."""

from __future__ import annotations

import asyncio
import math
import queue
import struct
import sys
import threading
import uuid
import wave
from collections import deque
from contextlib import ExitStack
from operator import mul
from pathlib import Path

from musegadget.voice_call import FRAME_BYTES, FRAME_SAMPLES, SAMPLE_RATE


class WavAudio:
    def __init__(self, input_path, output_path) -> None:
        input_file, output_file = Path(input_path), Path(output_path)
        if (input_file.resolve() == output_file.resolve()
                or (output_file.exists() and input_file.samefile(output_file))):
            raise ValueError("input and output WAV paths must differ")
        self._files = ExitStack()
        try:
            self._input = self._files.enter_context(wave.open(str(input_path), "rb"))
            if (self._input.getnchannels(), self._input.getsampwidth(),
                    self._input.getframerate(), self._input.getcomptype()) != (1, 2, SAMPLE_RATE, "NONE"):
                raise ValueError("input WAV must be uncompressed PCM16LE mono 24 kHz")
            self._output = self._files.enter_context(wave.open(str(output_path), "wb"))
            self._output.setparams((1, 2, SAMPLE_RATE, 0, "NONE", "not compressed"))
        except BaseException:
            self._files.close()
            raise

    async def frames(self):
        while True:
            data = self._input.readframes(FRAME_SAMPLES)
            if not data:
                return
            yield data

    def write(self, pcm: bytes) -> None:
        self._output.writeframesraw(pcm)

    def flush(self) -> None:
        # Already-written samples cannot be unplayed. VoiceCall discards the
        # pending playback queue before calling this method.
        pass

    def close(self) -> None:
        self._files.close()


class AudioSocketError(ConnectionError):
    pass


class AudioSocketHangup(AudioSocketError):
    pass


class AudioSocketAudio:
    """24 kHz voice-call audio adapted to Asterisk's AudioSocket TCP protocol."""

    _AUDIO_TYPE = 0x13
    _MAX_PENDING_BYTES = 8 * FRAME_BYTES

    def __init__(self, reader, writer) -> None:
        self._reader, self._writer = reader, writer
        self.uuid: uuid.UUID | None = None
        self._audio_type: int | None = None
        self._pending_audio = bytearray()
        self._ready = False
        self._setup_done = asyncio.Event()
        self._frame_event = asyncio.Event()
        self._hangup: BaseException | None = None
        self._hangup_event = asyncio.Event()
        self._pump_task: asyncio.Task | None = None

    async def read_uuid(self) -> uuid.UUID:
        try:
            header = await self._reader.readexactly(3)
        except asyncio.IncompleteReadError as exc:
            if not exc.partial:
                raise AudioSocketHangup("Asterisk closed the AudioSocket connection") from None
            raise AudioSocketError("truncated AudioSocket UUID packet header") from None
        kind, length = struct.unpack("!BH", header)
        if kind != 0x01:
            raise AudioSocketError("expected an AudioSocket UUID packet")
        if length != 16:
            raise AudioSocketError("AudioSocket UUID packet must contain 16 bytes")
        try:
            payload = await self._reader.readexactly(length)
        except asyncio.IncompleteReadError:
            raise AudioSocketError("truncated AudioSocket UUID packet payload") from None
        self.uuid = uuid.UUID(bytes=payload)
        return self.uuid

    async def start(self) -> None:
        if self.uuid is None:
            raise AudioSocketError("read the AudioSocket UUID before audio")
        self._pump_task = asyncio.create_task(self._pump())
        await self._setup_done.wait()
        if self._hangup is not None:
            raise self._hangup

    async def wait_hangup(self) -> None:
        await self._hangup_event.wait()
        if isinstance(self._hangup, BaseException):
            raise self._hangup

    def cancel_setup(self) -> None:
        if self._pump_task is not None and not self._pump_task.done():
            self._pump_task.cancel()

    @property
    def backlog_bytes(self) -> int:
        return len(self._pending_audio)

    async def _pump(self) -> None:
        try:
            while True:
                kind, payload = await self._read_packet()
                if kind == self._AUDIO_TYPE:
                    if len(payload) % 2:
                        raise AudioSocketError("AudioSocket PCM payload has an incomplete sample")
                    self._audio_type = kind
                    self._setup_done.set()
                    if self._ready:
                        self._pending_audio.extend(payload)
                        if len(self._pending_audio) > self._MAX_PENDING_BYTES:
                            excess = len(self._pending_audio) - self._MAX_PENDING_BYTES
                            del self._pending_audio[:excess]
                        self._frame_event.set()
                else:
                    self._non_audio(kind, payload)
        except asyncio.CancelledError:
            raise
        except BaseException as exc:
            self._hangup = exc
            self._setup_done.set()
            self._hangup_event.set()
            self._frame_event.set()

    async def frames(self):
        if self._pump_task is None:
            raise AudioSocketError("start the AudioSocket stream before reading audio")
        self._ready = True
        while True:
            while len(self._pending_audio) >= FRAME_BYTES:
                frame = bytes(self._pending_audio[:FRAME_BYTES])
                del self._pending_audio[:FRAME_BYTES]
                yield frame
            if self._hangup is not None:
                if self._pending_audio:
                    frame = bytes(self._pending_audio).ljust(FRAME_BYTES, b"\0")
                    self._pending_audio.clear()
                    yield frame
                raise self._hangup
            self._frame_event.clear()
            if self._hangup is not None:
                continue
            await self._frame_event.wait()

    async def _read_packet(self) -> tuple[int, bytes]:
        try:
            header = await self._reader.readexactly(3)
        except asyncio.IncompleteReadError as exc:
            if not exc.partial:
                raise AudioSocketHangup("Asterisk closed the AudioSocket connection") from None
            raise AudioSocketError("truncated AudioSocket packet header") from None
        kind, length = struct.unpack("!BH", header)
        try:
            payload = await self._reader.readexactly(length)
        except asyncio.IncompleteReadError:
            raise AudioSocketError("truncated AudioSocket packet payload") from None
        return kind, payload

    @staticmethod
    def _non_audio(kind: int, payload: bytes) -> None:
        if kind == 0x00 and not payload:
            raise AudioSocketHangup("Asterisk hung up")
        if kind == 0x03 and len(payload) == 1:
            return
        if kind == 0xFF:
            raise AudioSocketError("Asterisk reported an AudioSocket error")
        if 0x10 <= kind <= 0x18:
            raise AudioSocketError("only 24 kHz AudioSocket PCM is supported")
        raise AudioSocketError("unexpected AudioSocket packet")

    def write(self, pcm: bytes) -> None:
        if len(pcm) % 2:
            raise ValueError("AudioSocket output must contain whole PCM16LE samples")
        if self._audio_type is None:
            raise AudioSocketError("AudioSocket sample rate is not available yet")
        if len(pcm) > 65535:
            raise ValueError("AudioSocket output packet is too large")
        if pcm:
            packet = struct.pack("!BH", self._audio_type, len(pcm)) + pcm
            limit = 8 * (FRAME_BYTES + 3)
            if (self._writer.is_closing()
                    or self._writer.transport.get_write_buffer_size() + len(packet) > limit):
                raise OSError("AudioSocket output buffer full or closed")
            self._writer.write(packet)

    def flush(self) -> None:
        pass

    def terminate(self) -> None:
        self._writer.write(b"\x00\x00\x00")


# PortAudio opens hardware devices directly and never resamples, so each
# stream must run at a rate its device actually offers. Prefer the call's
# native 24 kHz; fall back to 48 kHz with software resampling on a
# microphone or speaker with no 24 kHz mode.
_RESAMPLED_RATE = 48000


def _choose_capture_rate(sounddevice):
    """Pick the first candidate rate the default microphone supports.

    Probes with Pa_IsFormatSupported via sounddevice. Any probe failure
    (unsupported rate, missing device) rejects that rate. Returns None if
    no candidate passes.
    """
    for rate in (SAMPLE_RATE, _RESAMPLED_RATE):
        try:
            sounddevice.check_input_settings(
                device=None, channels=1, dtype="int16", samplerate=rate)
        except (sounddevice.PortAudioError, ValueError):
            continue
        return rate
    return None


def _choose_playback_rate(sounddevice):
    """Pick the first candidate rate the default speaker supports.

    Probes with Pa_IsFormatSupported via sounddevice. Any probe failure
    (unsupported rate, missing device) rejects that rate. Returns None if
    no candidate passes.
    """
    for rate in (SAMPLE_RATE, _RESAMPLED_RATE):
        try:
            sounddevice.check_output_settings(
                device=None, channels=1, dtype="int16", samplerate=rate)
        except (sounddevice.PortAudioError, ValueError):
            continue
        return rate
    return None


def _lowpass_taps(count, cutoff):
    """Hann-windowed sinc low-pass; cutoff as a fraction of input Nyquist."""
    taps = []
    mid = (count - 1) / 2
    for k in range(count):
        offset = k - mid
        sinc = 1.0 if offset == 0 else math.sin(math.pi * cutoff * offset) / (math.pi * cutoff * offset)
        taps.append(sinc * (0.5 - 0.5 * math.cos(2 * math.pi * k / (count - 1))))
    total = sum(taps)
    return tuple(tap / total for tap in taps)


def _clamp16(value):
    return max(-32768, min(32767, value))


class Pcm48To24:
    """Streaming 2:1 FIR decimator; independent of input chunk boundaries."""

    def __init__(self):
        # 64 taps, cutoff 10.8 kHz (0.45 of the 24 kHz input Nyquist), just
        # below the 12 kHz Nyquist of the 24 kHz output. Reversed so each
        # oldest-first window lines up with taps[0] on its newest sample.
        self._taps = _lowpass_taps(64, 0.45)[::-1]
        self._history = [0] * 63  # previous 63 input samples, oldest first
        self._phase = 1  # every second input sample completes an output

    def feed(self, pcm: bytes) -> bytes:
        if len(pcm) % 2:
            raise ValueError("48 kHz audio must contain whole PCM16LE samples")
        # This runs in the audio callback: map/sum over slices keeps the
        # multiply-accumulate loop in C, about half the cost of a Python
        # generator per output sample.
        samples = self._history + list(struct.unpack(f"<{len(pcm) // 2}h", pcm))
        taps = self._taps
        output = [_clamp16(round(sum(map(mul, taps, samples[i:i + 64]))))
                  for i in range(self._phase, len(samples) - 63, 2)]
        self._phase = (self._phase - (len(samples) - 63)) % 2
        self._history = samples[-63:]
        return struct.pack(f"<{len(output)}h", *output)


def _upsample24_to_48(samples, previous):
    """Linear 1:2 interpolation, continuous across calls.

    Each 24 kHz sample is preceded by its midpoint with the one before it,
    `previous` being the last sample of the prior call, so frame boundaries
    interpolate like any other pair (a half-sample delay). Enough for
    speech: about -2.5 dB at 8 kHz, with images above 12 kHz attenuated.
    """
    output = [0] * (2 * len(samples))
    output[0::2] = [(a + b) >> 1 for a, b in zip([previous] + samples[:-1], samples)]
    output[1::2] = samples
    return output


class LiveAudio:
    """40 ms callback I/O with bounded capture and playback queues.

    Never schedule one asyncio callback per captured frame: that would leave
    an unbounded event-loop queue when it stalls. Capture retains only the
    newest 320 ms; a gated mic is consumed and discarded by VoiceCall.

    Native 24 kHz capture and playback share a duplex stream. Otherwise,
    capture and playback use separate streams at their probed rates, with
    FIR decimation on 48 kHz capture and linear interpolation on 48 kHz
    playback. frames() and write() always speak 24 kHz.
    """

    def __init__(self) -> None:
        try:
            import sounddevice
        except ImportError as exc:
            raise RuntimeError("live audio requires musegadget[voice] and PortAudio") from exc
        if sys.byteorder != "little":
            raise RuntimeError("live audio requires a little-endian host")
        self._capture = queue.Queue(maxsize=8)
        self._playback = deque()
        self._playback_bytes = 0
        self._playback_lock = threading.Lock()
        capture_rate = _choose_capture_rate(sounddevice)
        if capture_rate is None:
            device = sounddevice.query_devices(kind="input")
            raise OSError(
                f"microphone {device['name']!r} supports neither 24 kHz nor 48 kHz "
                f"(native rate: {device['default_samplerate']:.0f} Hz)"
            )
        playback_rate = _choose_playback_rate(sounddevice)
        if playback_rate is None:
            device = sounddevice.query_devices(kind="output")
            raise OSError(
                f"speaker {device['name']!r} supports neither 24 kHz nor 48 kHz "
                f"(native rate: {device['default_samplerate']:.0f} Hz)"
            )
        self._decimator = Pcm48To24() if capture_rate != SAMPLE_RATE else None
        self._interpolate = playback_rate != SAMPLE_RATE
        self._upsample_previous = 0
        self._streams = ExitStack()
        try:
            if capture_rate == SAMPLE_RATE and playback_rate == SAMPLE_RATE:
                self._input_stream = sounddevice.RawStream(
                    samplerate=SAMPLE_RATE, blocksize=FRAME_SAMPLES, channels=1,
                    dtype="int16", callback=self._callback,
                )
                self._streams.callback(self._input_stream.close)
                self._output_stream = self._input_stream
            else:
                self._input_stream = sounddevice.RawInputStream(
                    samplerate=capture_rate, blocksize=FRAME_SAMPLES * capture_rate // SAMPLE_RATE, channels=1,
                    dtype="int16", callback=self._capture_callback,
                )
                self._streams.callback(self._input_stream.close)
                self._output_stream = sounddevice.RawOutputStream(
                    samplerate=playback_rate, blocksize=FRAME_SAMPLES * playback_rate // SAMPLE_RATE, channels=1,
                    dtype="int16", callback=self._playback_callback,
                )
                self._streams.callback(self._output_stream.close)
            self._input_stream.start()
            if self._output_stream is not self._input_stream:
                self._output_stream.start()
        except BaseException:
            self._streams.close()
            raise

    def _callback(self, indata, outdata, frames, timing, status) -> None:
        self._capture_callback(indata, frames, timing, status)
        self._playback_callback(outdata, frames, timing, status)

    def _capture_callback(self, indata, frames, timing, status) -> None:
        data = bytes(indata)
        if self._decimator is not None:
            data = self._decimator.feed(data)
        try:
            self._capture.put_nowait(data)
        except queue.Full:
            try:
                self._capture.get_nowait()
            except queue.Empty:
                pass
            try:
                self._capture.put_nowait(data)
            except queue.Full:
                pass

    def _playback_callback(self, outdata, frames, timing, status) -> None:
        if self._interpolate:
            # Gather one 24 kHz frame, then interpolate it to the output
            # stream's 48 kHz frame; padding at 24 kHz keeps fragment
            # boundaries silent instead of inserting audible gaps.
            samples = []
            with self._playback_lock:
                while self._playback and len(samples) < FRAME_SAMPLES:
                    pcm = self._playback[0]
                    if not pcm:
                        self._playback.popleft()
                        continue
                    take = min(len(pcm) // 2, FRAME_SAMPLES - len(samples))
                    samples.extend(struct.unpack_from(f"<{take}h", pcm))
                    consumed = take * 2
                    self._playback_bytes -= consumed
                    if consumed == len(pcm):
                        self._playback.popleft()
                    else:
                        self._playback[0] = pcm[consumed:]
                samples.extend([0] * (FRAME_SAMPLES - len(samples)))
                previous, self._upsample_previous = self._upsample_previous, samples[-1]
            output = _upsample24_to_48(samples, previous)
            outdata[:] = struct.pack(f"<{len(output)}h", *output)
            return
        # The server may emit short PCM fragments. Fill the callback's whole
        # frame across fragment boundaries, retaining any remainder for next
        # time; padding every fragment separately inserts audible gaps.
        outdata[:] = b"\0" * len(outdata)
        offset = 0
        with self._playback_lock:
            while self._playback and offset < len(outdata):
                pcm = self._playback[0]
                count = min(len(pcm), len(outdata) - offset)
                outdata[offset:offset + count] = pcm[:count]
                offset += count
                self._playback_bytes -= count
                if count == len(pcm):
                    self._playback.popleft()
                else:
                    self._playback[0] = pcm[count:]

    async def frames(self):
        # Admission can take seconds: do not replay pre-call capture.
        self._clear(self._capture)
        while True:
            if not self._input_stream.active or not self._output_stream.active:
                raise OSError("audio device stopped")
            try:
                yield self._capture.get_nowait()
            except queue.Empty:
                await asyncio.sleep(0.01)

    def write(self, pcm: bytes) -> int:
        """Queue PCM and return the number of bytes awaiting the device callback."""
        if not pcm or len(pcm) > FRAME_BYTES or len(pcm) % 2:
            raise ValueError("playback needs 1–960 PCM16 samples")
        if not self._output_stream.active:
            raise OSError("audio device stopped")
        with self._playback_lock:
            if self._playback_bytes + len(pcm) > 8 * FRAME_BYTES:
                raise OSError("audio device playback queue full")
            self._playback.append(pcm)
            self._playback_bytes += len(pcm)
            return self._playback_bytes

    @staticmethod
    def _clear(q) -> None:
        while True:
            try:
                q.get_nowait()
            except queue.Empty:
                return

    def flush(self) -> int:
        """Discard queued PCM and return the number of bytes removed."""
        with self._playback_lock:
            discarded = self._playback_bytes
            self._playback.clear()
            self._playback_bytes = 0
            self._upsample_previous = 0
            return discarded

    def close(self) -> None:
        try:
            try:
                self._input_stream.abort()
            finally:
                if self._output_stream is not self._input_stream:
                    self._output_stream.abort()
        finally:
            self._streams.close()
