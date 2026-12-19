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

"""Realtime voice calls: muse_voice_call_core.c (JSON scanner, base64, append
framing, audio decode, lifecycle, half-duplex gate) checked against CPython's
json, base64 and datetime, and the production muse_voice_call.cpp run against
host fakes of FreeRTOS and the session's streams. Every fixture is synthetic:
tones and silence generated here, placeholder ids, and event shapes from the
public field names only."""

import base64
import datetime
import email.utils
import json
import math
import os
import random
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_child import run_child  # noqa: E402 (macOS's pipe deadlock on a driver's input: host_child.py)
from host_cjson import cjson_dir, cjson_source, require_cjson  # noqa: E402
from host_sanitizers import sanitizer_flags  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / 'components/muse'
TESTS = ROOT / 'tests'
FAKES = TESTS / 'voice_call_fakes'
JSON_SRC = cjson_dir()
SANITIZE = ['-O1', '-g', *sanitizer_flags()]
WARN = ['-Wall', '-Wextra', '-Werror']
# cJSON's sprintf calls trip Apple's deprecation warning; they aren't this code's.
JSON_WARN = ['-Wno-deprecated-declarations'] if sys.platform == 'darwin' else []
ENV = {**os.environ,
       # Fill every allocation (not just its first 4 KB) so state read before
       # it's set up shows as garbage rather than zeros.
       'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1:max_malloc_fill_size=1048576',
       'UBSAN_OPTIONS': 'halt_on_error=1:print_stacktrace=1'}
CC = shlex.split(os.environ.get('CC', 'cc'))
CXX = shlex.split(os.environ.get('CXX', 'c++'))


def build(commands):
    for command in commands:
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(' '.join(map(str, command)) + '\n' + result.stdout + result.stderr)


def resample(samples, in_rate, out_rate):
    """The firmware's Q16 linear resampler, as a reference (step rounded up)."""
    step = -((-in_rate << 16) // out_rate)
    pos, prev, out = 0, 0, []
    n = len(samples)
    while (pos >> 16) < n:
        i = pos >> 16
        a = samples[i - 1] if i else prev
        b = samples[i]
        out.append(max(-32768, min(32767, a + (((b - a) * (pos & 0xffff)) >> 16))))
        pos += step
    return out


def tone(n, rate, hz=440.0, amplitude=8000.0, phase=0.0):
    return [int(round(amplitude * math.sin(phase + 2 * math.pi * hz * i / rate))) for i in range(n)]


def pcm_bytes(samples):
    return struct.pack('<%dh' % len(samples), *samples)


def rfc3339(value):
    assert value.endswith('Z') and len(value) == 24, value
    return datetime.datetime.strptime(value, '%Y-%m-%dT%H:%M:%S.%fZ').replace(tzinfo=datetime.timezone.utc)


def random_json(rng, depth=0):
    kind = rng.randrange(7 if depth < 5 else 4)
    if kind == 0:
        return rng.choice([True, False, None])
    if kind == 1:
        return rng.choice([0, -1, 3.25, 1e-7, 123456789012, -0.5])
    if kind in (2, 3):
        return ''.join(rng.choice('ab"\\/\n\t\u00e9\u2019\U0001f600{}[]:, ') for _ in range(rng.randrange(8)))
    if kind == 4:
        return [random_json(rng, depth + 1) for _ in range(rng.randrange(4))]
    return {''.join(rng.choice('abc_.') for _ in range(rng.randrange(1, 5))): random_json(rng, depth + 1)
            for _ in range(rng.randrange(4))}


class VoiceCallCore(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.out = Path(cls.tmp.name)
        cls.binary = cls.out / 'core'
        build([[*CC, '-std=c11', *SANITIZE, *WARN, '-I', str(MUSE),
                str(TESTS / 'muse_voice_call_core_harness.c'), str(MUSE / 'muse_voice_call_core.c'),
                '-lm', '-o', str(cls.binary)]])

    def run_raw(self, *args, data=b''):
        result = run_child([str(self.binary), *map(str, args)], input=data, capture_output=True, env=ENV)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        return result.stdout

    def run_mode(self, *args, data=b''):
        result = run_child([str(self.binary), *map(str, args)], input=data, capture_output=True, env=ENV)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        return result.stdout.decode()

    def test_lifecycle_gate_and_line_bounds(self):
        self.assertEqual(self.run_mode('unit').strip(), 'ok')

    def test_scanner_agrees_with_python_on_validity(self):
        rng = random.Random(7)
        docs = [json.dumps(random_json(rng), ensure_ascii=rng.random() < 0.5) for _ in range(400)]
        bad = ['', '{', '}', '{"a":}', '{"a":1,}', '[1,]', '{"a" 1}', '{a:1}', '"\\x"', '"\\u12"', '01', '1.',
               '-', '1e', 'tru', 'nul', '{"a":1}}', '[[[[', '"\x01"', '{"a":"b"', '{}{}', '{"a":[1,2}',
               '[' * 40 + ']' * 40]
        lines = docs + bad
        got = self.run_mode('valid', data='\n'.join(lines).encode() + b'\n').split()
        for line, flag in zip(lines, got):
            try:
                json.loads(line)
                expected = '1'
            except ValueError:
                expected = '0'
            if line.startswith('[' * 40):
                expected = '0'   # deeper than MUSE_VC_JSON_DEPTH: refused, bounded
            self.assertEqual(flag, expected, line)

    def test_keys_only_match_their_own_path(self):
        frames = base64.b64encode(b'\x01\x00\x02\x00').decode()
        cases = [
            ({'type': 't', 'audio_delta': {'audio_frames': frames}}, 'string ' + frames.encode().hex()),
            # The key's text inside another string, escaped, is not a key.
            ({'type': 't', 'note': '{"audio_delta":{"audio_frames":"AAAA"}}'}, 'none '),
            ({'type': 't', 'k': 'audio_delta.audio_frames'}, 'none '),
            # Nor is the same key under another object, or in an array.
            ({'type': 't', 'other': {'audio_frames': frames}}, 'none '),
            ({'type': 't', 'audio_delta': [{'audio_frames': frames}]}, 'none '),
            ({'type': 't', 'audio_delta': {'inner': {'audio_frames': frames}}}, 'none '),
            ({'type': 't', 'audio_delta': {'audio_frames': 7}}, 'number 7'),
            ({'audio_delta': {'format': {'type': ''}, 'num_frames': 1, 'audio_frames': frames}, 'type': 't'},
             'string ' + frames.encode().hex()),
        ]
        lines = '\n'.join(json.dumps(doc) for doc, _ in cases) + '\n'
        got = self.run_mode('get', 'audio_delta.audio_frames', data=lines.encode()).splitlines()
        for (doc, expected), line in zip(cases, got):
            self.assertEqual(line, expected, doc)

    def test_unescape_matches_python_and_truncates_whole_characters(self):
        rng = random.Random(3)
        texts = [''.join(rng.choice('az"\\/\b\f\n\r\t\u00e9\u2019\U0001f600') for _ in range(rng.randrange(30)))
                 for _ in range(200)]
        raws = [json.dumps(t, ensure_ascii=rng.random() < 0.5)[1:-1] for t in texts]
        got = self.run_mode('unescape', 4096, data='\n'.join(raws).encode() + b'\n').splitlines()
        for text, line in zip(texts, got):
            self.assertEqual(bytes.fromhex(line).decode(), text)
        # A small cap never ends inside a character.
        got = self.run_mode('unescape', 6, data=b'ab\\u00e9\\u00e9\nabc\xe2\x80\x99d\n\\ud83d\\ude00x\n\\q\n').splitlines()
        self.assertEqual(got, ['ab\u00e9'.encode().hex(), b'abc'.hex(), '\U0001f600x'.encode().hex(), '!bad'])

    def test_base64_is_strict(self):
        rng = random.Random(5)
        blobs = [rng.randbytes(rng.randrange(0, 40)) for _ in range(200)]
        good = [base64.b64encode(b).decode() for b in blobs]
        got = self.run_mode('b64', data='\n'.join(good).encode() + b'\n').splitlines()
        for blob, line in zip(blobs, got):
            self.assertEqual(line, blob.hex())
        bad = ['A', 'AB', 'ABC', 'AB=A', '=AAA', 'A===', 'AAAA=', 'AA-A', 'AA A', 'AAA=AAAA', 'AA\\nA']
        self.assertEqual(self.run_mode('b64', data='\n'.join(bad).encode() + b'\n').split(), ['-1'] * len(bad))
        # A JSON "\/" escape is a slash.
        self.assertEqual(self.run_mode('b64', data=b'\\/w==\n').strip(), base64.b64decode('/w==').hex())

    def test_mic_becomes_paced_40ms_appends_of_24khz(self):
        mic = tone(16000, 16000, hz=300.0, amplitude=12000.0)
        expected = resample(mic, 16000, 24000)
        frames = len(expected) // 960
        for piece in (1, 320, 333, 4096):
            out = self.run_mode('uplink', piece, data=pcm_bytes(mic))
            lines = out.splitlines()
            self.assertEqual(len(lines), frames)
            audio = b''
            for line in lines:
                event = json.loads(line)
                self.assertEqual(set(event), {'type', 'audio'})
                self.assertEqual(event['type'], 'input_audio_buffer.append')
                chunk = base64.b64decode(event['audio'], validate=True)
                self.assertEqual(len(chunk), 1920)   # 960 samples, PCM16LE
                audio += chunk
            got = list(struct.unpack('<%dh' % (len(audio) // 2), audio))
            self.assertEqual(got, expected[:frames * 960], piece)

    def test_downlink_audio_and_events(self):
        rng = random.Random(11)
        phase = 0.0
        sent = []
        lines = []
        for i in range(25):
            amplitude = 9000.0 if i < 20 else 0.0
            samples = tone(960, 24000, amplitude=amplitude, phase=phase)
            phase += 2 * math.pi * 440.0 * 960 / 24000
            sent += samples
            frames = base64.b64encode(pcm_bytes(samples)).decode()
            self.assertEqual(len(frames), 2560)
            delta = {'audio_frames': frames, 'format': {'rate': 24000, 'type': ''}, 'num_channels': 1,
                     'num_frames': 1}
            event = {'type': 'continuous_audio_video.delta', 'audio_delta': delta, 'timestamp_ms': i * 40,
                     'response_id': 'resp_0', 'future_field': {'x': [1, 2]}}
            if i % 3:
                event['event_id'] = 'evt_%d' % i   # sometimes absent
            items = list(event.items())
            rng.shuffle(items)   # key order doesn't matter
            lines.append(json.dumps(dict(items)))
        legacy = tone(480, 24000, amplitude=5000.0)
        lines += [
            json.dumps({'type': 'response.output_audio.delta', 'event_id': 'e', 'delta':
                        base64.b64encode(pcm_bytes(legacy)).decode()}),
            json.dumps({'type': 'continuous_audio_video.delta', 'audio_delta': {
                'audio_frames': base64.b64encode(pcm_bytes(legacy)).decode(), 'format': {'rate': 16000}}}),
            json.dumps({'type': 'continuous_audio_video.delta', 'audio_delta': {'audio_frames': 'AA=='}}),
            json.dumps({'type': 'continuous_audio_video.delta', 'audio_delta': {'audio_frames': 'not base64!'}}),
            json.dumps({'type': 'continuous_audio_video.delta', 'video_delta': {'frames': 'AAAA'}}),
            json.dumps({'type': 'hatch.voice.session', 'call_id': 'c', 'session_id': 's-1', 'thread_id': 't'}),
            json.dumps({'type': 'input_audio_buffer.speech_started', 'event_id': 'e', 'item_id': 'i'}),
            json.dumps({'type': 'response.done', 'event_id': 'e', 'response': {'status': 'cancelled'}}),
            json.dumps({'type': 'hatch.voice.switch_input_hold', 'event_id': 'e', 'held': True}),
            json.dumps({'type': 'hatch.voice.switch_input_hold', 'event_id': 'e', 'held': 'yes'}),
            json.dumps({'type': 'response.output_audio_transcript.delta', 'delta': 'Hi \u2019there\u2019'}),
            json.dumps({'type': 'conversation.item.input_audio_transcription.completed', 'transcript': 'weather'}),
            json.dumps({'type': 'conversation.item.added', 'item': {
                'id': 'item_1', 'type': 'session_control', 'role': 'assistant', 'status': 'completed',
                'call_id': 'control-1', 'name': 'stop', 'arguments': '{}'}}),
            json.dumps({'type': 'conversation.item.added', 'item': {'type': 'device_action', 'name': 'stop'}}),
            json.dumps({'type': 'conversation.item.added', 'item': {'type': 'message', 'content': [
                {'type': 'session_control', 'name': 'stop'}]}}),
            json.dumps({'type': 'error', 'error': {'type': 'backend_unavailable', 'message': 'm'}}),
            json.dumps({'type': 'brand.new_event', 'payload': {'audio_delta': {'audio_frames': 'AAAA'}}}),
            '{"type":"continuous_audio_video.delta","audio_delta":{"audio_frames":"' + 'A' * 40000 + '"}}',
            '[1,2,3]',
            '{"no_type":1}',
            '{"type":"truncated',
        ]
        stream = ('\r\n'.join(lines) + '\n').encode()
        expected_events = ['audio'] * 25 + [
            'audio', 'audio', 'audio', 'audio', 'other', 'session s-1', 'speech_started', 'response_done cancelled',
            'hold 1', 'other', 'reply_text Hi \u2019there\u2019', 'user_text weather', 'stop', 'other', 'other',
            'error m', 'other', 'invalid', 'invalid', 'invalid', 'skipped 1']
        for seed in (1, 2, 3):
            pcm_path = self.out / ('down%d.pcm' % seed)
            got = self.run_mode('down', seed, pcm_path, data=stream).splitlines()
            kinds = [' '.join(g.split()[:1] + g.split()[3:]) if g.startswith('audio') else g for g in got]
            self.assertEqual([k.split(' ')[0] if k.startswith('audio') else k for k in kinds], expected_events)
            audio = [g.split() for g in got if g.startswith('audio')]
            self.assertEqual([a[1:] for a in audio[:25]], [['640', 'audible']] * 20 + [['640', 'silent']] * 5)
            self.assertEqual(audio[25][2], 'audible')   # the legacy delta
            self.assertEqual(audio[26][1:], ['-2', 'bad'])   # 16 kHz: not ours
            self.assertEqual(audio[27][1:], ['-1', 'bad'])   # an odd byte count
            self.assertEqual(audio[28][1:], ['-1', 'bad'])
            raw = pcm_path.read_bytes()
            got_pcm = list(struct.unpack('<%dh' % (len(raw) // 2), raw))
            self.assertEqual(got_pcm, resample(sent + legacy, 24000, 16000))

    def test_resampler_takes_any_block_size_within_its_bound(self):
        # Blocks past 65536 samples once wrapped the 32-bit Q16 position, and a
        # rounded-down step let 16->24 kHz outgrow n*out/in + 2 over long blocks.
        rng = random.Random(13)
        for in_rate, out_rate in ((16000, 24000), (24000, 16000), (16000, 16000), (44100, 16000)):
            n = 200000
            pcm = [rng.randrange(-32768, 32768) for _ in range(n)]
            expected = resample(pcm, in_rate, out_rate)
            self.assertLessEqual(len(expected), n * out_rate // in_rate + 2)
            for piece in (0, 65535, 65536, 65537, 131072, 320, 333):
                out = self.run_raw('resample', in_rate, out_rate, piece, data=pcm_bytes(pcm))
                got = list(struct.unpack('<%dh' % (len(out) // 2), out))
                self.assertEqual(got, expected, (in_rate, out_rate, piece))

    # The fields POST /api/gadget/voice/calls takes in its admission record; it refuses a call naming any other.
    GADGET_ADMISSION = {'type', 'call_id', 'call_media_type', 'proactive_greeting_enabled', 'timezone', 'location',
                        'wakeword_verification_config', 'device'}

    def test_admission_record(self):
        # The Gadget API's record: the device is the connection's (its device key), never named in it.
        call_id = '0f0e0d0c-0b0a-4908-8706-050403020100'
        record = self.run_mode('admission', call_id, 1)
        self.assertTrue(record.endswith('\n') and record.count('\n') == 1)
        self.assertEqual(json.loads(record), {
            'type': 'hatch.voice.call.start', 'call_id': call_id, 'call_media_type': 'audio',
            'proactive_greeting_enabled': True})
        self.assertEqual(json.loads(self.run_mode('admission', call_id, 0)), {
            'type': 'hatch.voice.call.start', 'call_id': call_id, 'call_media_type': 'audio',
            'proactive_greeting_enabled': False})
        self.assertEqual(json.loads(self.run_mode('admission', 'a"b', 0))['call_id'], 'a"b')

    def test_the_calls_paths(self):
        call_id = '0f0e0d0c-0b0a-4908-8706-050403020100'
        self.assertEqual(self.run_mode('callpath', call_id, 512).splitlines(), [
            '/api/gadget/voice/calls?call_id=' + call_id, '/api/gadget/voice/calls/end?call_id=' + call_id])
        self.assertEqual(self.run_mode('callpath', 'a b&c', 512).splitlines(), [
            '/api/gadget/voice/calls?call_id=a%20b%26c', '/api/gadget/voice/calls/end?call_id=a%20b%26c'])
        # One byte short of the end-call's path and its NUL: refused, never cut.
        end = '/api/gadget/voice/calls/end?call_id=' + call_id
        self.assertEqual(self.run_mode('callpath', call_id, len(end)).splitlines(),
                         ['/api/gadget/voice/calls?call_id=' + call_id, '!'])

    def test_admission_kind_and_zone(self):
        call_id = '0f0e0d0c-0b0a-4908-8706-050403020100'
        base = {'type': 'hatch.voice.call.start', 'call_id': call_id, 'call_media_type': 'audio',
                'proactive_greeting_enabled': False}

        def run(*sets):
            *oks, record = self.run_mode('admkind', call_id, *sets).splitlines()
            return [ok == '1' for ok in oks], json.loads(record)

        # Set: the record names the kind (the one the Gadget API takes) and the zone.
        oks, record = run('mcu-wearable', 'America/Los_Angeles')
        self.assertEqual((oks, record), ([True], {**base, 'device': 'mcu-wearable', 'timezone': 'America/Los_Angeles'}))
        self.assertEqual(run('mcu-wearable', '-')[1], {**base, 'device': 'mcu-wearable'})
        self.assertEqual(run('-', 'Etc/GMT+8')[1], {**base, 'timezone': 'Etc/GMT+8'})
        # Unset again ("" or NULL): the record is the default one, no kind and no zone.
        self.assertEqual(run('mcu-wearable', 'UTC', '', '')[1], base)
        self.assertEqual(run('mcu-wearable', 'UTC', '-', '-')[1], base)
        # Refused values change nothing: the earlier setting stays. Any other kind is one the Gadget API refuses.
        for kind, zone in (('room-audio', 'UTC'), ('audio-wearable', 'UTC'), ('app', 'UTC'), ('MCU-wearable', 'UTC'),
                           ('a"b', 'UTC'), ('k' * 32, 'UTC'), ('mcu-wearable', 'Europe/Lon"don'),
                           ('mcu-wearable', 'z' * 64), ('mcu-wearable', 'A\\b')):
            oks, record = run('mcu-wearable', 'UTC', kind, zone)
            self.assertEqual((oks, record), ([True, False], {**base, 'device': 'mcu-wearable', 'timezone': 'UTC'}),
                             (kind, zone))
        # The longest zone still fits the record.
        oks, record = run('mcu-wearable', 'Z' * 63)
        self.assertEqual((oks, record['device'], record['timezone']), ([True], 'mcu-wearable', 'Z' * 63))
        self.assertLessEqual(set(record), self.GADGET_ADMISSION)

    def test_every_admission_field_is_in_the_protocol_doc(self):
        # protocols/DEVICE.md, "A voice call's admission", names every field a record can carry.
        call_id = '0f0e0d0c-0b0a-4908-8706-050403020100'
        *_, full = self.run_mode('admkind', call_id, 'mcu-wearable', 'UTC').splitlines()
        fields = (set(json.loads(full)) | set(json.loads(self.run_mode('admission', call_id, 0)))) - {'type'}
        doc = (ROOT.parent / 'protocols/DEVICE.md').read_text()
        self.assertTrue("## A voice call's admission" in doc, 'protocols/DEVICE.md has no admission section')
        section = doc.split("## A voice call's admission", 1)[1].split('\n## ', 1)[0]
        self.assertIn('hatch.voice.call.start', section)
        for field in sorted(fields):
            self.assertIn('`%s`' % field, section, field)

    def test_end_call_body(self):
        wall = 1791527758123
        body = json.loads(self.run_mode('endcall', 'call-1', 'thread-1', wall, 61500))
        self.assertEqual(set(body), {'call_id', 'call_started_at', 'call_ended_at', 'thread_id'})
        self.assertEqual((body['call_id'], body['thread_id']), ('call-1', 'thread-1'))
        started, ended = rfc3339(body['call_started_at']), rfc3339(body['call_ended_at'])
        self.assertEqual(ended, datetime.datetime.fromtimestamp(wall / 1000, datetime.timezone.utc))
        self.assertEqual(ended - started, datetime.timedelta(milliseconds=61500))
        # Ended within the same millisecond: still after the start; no thread, no field.
        body = json.loads(self.run_mode('endcall', 'call-2', '', wall, 0))
        self.assertNotIn('thread_id', body)
        self.assertEqual(rfc3339(body['call_ended_at']) - rfc3339(body['call_started_at']),
                         datetime.timedelta(milliseconds=1))

    def test_saved_call_record(self):
        call_id, thread = '0f0e0d0c-0b0a-4908-8706-050403020100', '00000000-0000-4000-8000-000000000002'
        rec = self.run_mode('saved', call_id, 1791527700000, thread)
        self.assertEqual(json.loads(rec), {'call_id': call_id, 'started_ms': 1791527700000, 'thread_id': thread})
        self.assertEqual(self.run_mode('saved', '', 1, ''), '!toolong\n')
        got_id, body = self.run_mode('savedend', 1791527761500, data=rec.encode()).splitlines()
        body = json.loads(body)
        self.assertEqual((got_id, body['call_id'], body['thread_id']), (call_id, call_id, thread))
        self.assertEqual(rfc3339(body['call_ended_at']) - rfc3339(body['call_started_at']),
                         datetime.timedelta(milliseconds=61500))
        # No thread yet: no field. A clock behind the start still ends after it.
        _, body = self.run_mode('savedend', 5, data=self.run_mode('saved', 'c"1', 1791527700000, '').encode()).splitlines()
        body = json.loads(body)
        self.assertEqual(body['call_id'], 'c"1')
        self.assertNotIn('thread_id', body)
        self.assertGreater(rfc3339(body['call_ended_at']), rfc3339(body['call_started_at']))
        for bad in [b'', b'{}', b'not json', b'{"call_id":"x"}', b'{"call_id":"x","started_ms":-1}',
                    b'{"call_id":"x","started_ms":1.5}', b'{"call_id":"","started_ms":1}',
                    b'{"call_id":"x\\u0001","started_ms":1}', b'{"call_id":7,"started_ms":1}',
                    b'{"call_id":"x","started_ms":1,"thread_id":3}', b'{"call_id":"x","started_ms":1}{',
                    b'{"call_id":"x","started_ms":9999999999999999999}',
                    b'{"call_id":"x","started_ms":1000000000000000}']:
            self.assertEqual(self.run_mode('savedend', 1, data=bad), '!bad \n', bad)
        got_id, _ = self.run_mode('savedend', 1, data=b'{"call_id":"x","started_ms":999999999999999}').splitlines()
        self.assertEqual(got_id, 'x')

    def test_time_helpers(self):
        rng = random.Random(9)
        stamps = [0, 951782400000, 1791527758123] + [rng.randrange(0, 4102444800000) for _ in range(300)]
        got = self.run_mode('time', data=''.join('ms %d\n' % s for s in stamps).encode()).split()
        for ms, text in zip(stamps, got):
            self.assertEqual(rfc3339(text), datetime.datetime.fromtimestamp(ms / 1000, datetime.timezone.utc))
        dates = [email.utils.formatdate(s / 1000, usegmt=True) for s in stamps[:100]]
        bad = ['Fri, 9 Oct 2026 06:35:58 GMT', 'Fri, 09 Oct 2026 06:35:58 UTC', 'Fri, 09 Foo 2026 06:35:58 GMT',
               'Fri, 09 Oct 2026 24:35:58 GMT', 'Friday, 09-Oct-26 06:35:58 GMT', '']
        got = self.run_mode('time', data=''.join('date %s\n' % d for d in dates + bad).encode()).split('\n')
        for date, ms in zip(dates, got):
            self.assertEqual(int(ms), int(email.utils.parsedate_to_datetime(date).timestamp()) * 1000)
        self.assertEqual(got[len(dates):len(dates) + len(bad)], ['-1'] * len(bad))


class VoiceCallSession(unittest.TestCase):
    """The production muse_voice_call.cpp between a fake voice task and a fake session."""

    CASES = ['happy', 'barge_in', 'hold', 'rejected', 'dropped_before_head', 'post_head_error', 'connection_lost',
             'send_fails', 'no_answer', 'idle', 'stop', 'remote_end', 'generations', 'unreachable',
             'hang_up_before_start', 'long_line', 'backpressure', 'end_call_unconfirmed', 'hold_race',
             'long_speech', 'pre_ready_identity', 'mute_partial', 'cleanup_before_new_call',
             'cleanup_stale_answer', 'cleanup_bounded', 'cleanup_expires', 'cleanup_gate_inflight',
             'cleanup_4xx_then_lost', 'ptt_startup', 'ptt_overflow', 'ptt_press_during_reply',
             'ptt_silent_press', 'ptt_rapid_edges', 'ptt_edges_while_opening', 'ptt_disconnect',
             'ptt_end_and_generations', 'ptt_waiting', 'ptt_server_hold', 'ptt_gate_capacity',
             'ptt_gate_latest_item', 'ptt_gate_follow_up', 'ptt_stale_completion', 'ptt_hold_clock_gap', 'ptt_abandoned_start',
             'ptt_quiet_after_early_audio', 'ptt_cutover', 'ptt_many_edges_while_connecting',
             'ptt_bad_turn_identity', 'ptt_playing_while_waiting', 'ptt_captions', 'ptt_end_while_held_reply',
             'ptt_end_mid_pump', 'barge_resync', 'ptt_stop_drains_deferred', 'ptt_stop_discards_ineligible',
             'ptt_stop_paced_ack_only', 'ptt_stop_paced_ack_eof', 'ptt_stop_paced_eof_ack', 'ptt_stop_paced_output_only',
             'ptt_stop_no_progress_deadline', 'ptt_stop_paced_interrupts', 'hands_free_working',
             'hands_free_interrupted_settle', 'hands_free_early_media_and_keep_cap', 'long_call_captions', 'hands_free_playout', 'caption_waits_for_speaker',
             'caption_not_utf8', 'hang_up_while_connecting', 'saved_lifecycle', 'quit_open_call', 'quit_unanswered',
             'quit_idle', 'saved_crash', 'saved_restart', 'saved_restart_bounded', 'saved_nothing', 'device_barge_in',
             'device_barge_in_resync', 'device_barge_in_late_done', 'quit_pending_start', 'quit_while_connecting',
             'quit_unconfirmed', 'saved_overlong', 'quit_while_saving', 'quit_after_restore', 'hang_up_while_saving',
             'device_barge_in_send_fails', 'saved_earlier_outlives_a_later_start',
             'device_barge_in_before_audio', 'device_barge_in_stale_stop', 'quit_refused',
             'saved_earlier_kept_when_later_drops', 'quit_after_cleanup_gives_up', 'quit_budget',
             'quit_while_a_start_waits', 'device_barge_in_turn_then_stop',
             'register_gate', 'register_hang_up', 'hook_max', 'hook_idle', 'register_off',
             'saved_replaced_in_one_write', 'device_barge_in_hold', 'quit_mid_pump', 'saved_hooks_link',
             'quit_mid_append', 'device_barge_in_hold_then_stop', 'device_barge_in_hold_stale_stop',
             'device_barge_in_hold_unnamed', 'ptt_input_suppressed', 'ptt_input_suppressed_other',
             'hands_free_input_suppressed', 'ptt_gate_dropped', 'suppressed_turns',
             'suppressed_before_turn', 'ptt_stale_say_again', 'suppressed_flood_keeps_alias']

    INC = ['-I', str(FAKES), '-I', str(TESTS), '-I', str(MUSE)]

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.out = out = Path(cls.tmp.name)
        build([
            [*CC, '-std=c11', *SANITIZE, *WARN, *cls.INC, '-c', str(MUSE / 'muse_voice_call_core.c'), '-o',
             str(out / 'core.o')],
            [*CXX, '-std=gnu++17', *SANITIZE, *WARN, *cls.INC, '-c', str(TESTS / 'muse_voice_call_harness.cpp'),
             '-o', str(out / 'harness.o')],
        ])
        # A Muse build: the full UI draws on the board's screen.
        cls.binary = cls.build_call('call', '-DCONFIG_MUSE_ENABLED=1')

    @classmethod
    def compile_call(cls, name, *config):
        """muse_voice_call.cpp as one build configures it: its object."""
        build([[*CXX, '-std=gnu++17', *SANITIZE, *WARN, *config, *cls.INC, '-include', str(TESTS / 'host_compat.h'),
                '-include', str(FAKES / 'wall_clock.h'), '-c', str(MUSE / 'muse_voice_call.cpp'), '-o',
                str(cls.out / (name + '.o'))]])
        return cls.out / (name + '.o')

    @classmethod
    def build_call(cls, name, *config):
        """muse_voice_call.cpp as one build configures it, between the fakes."""
        out = cls.out
        build([[*CXX, *SANITIZE, str(out / 'core.o'), str(cls.compile_call(name, *config)), str(out / 'harness.o'),
                '-lm', '-o', str(out / name)]])
        return out / name

    def run_case(self, name, binary=None, env=None):
        result = subprocess.run([str(binary or self.binary), str(self.CASES.index(name))], capture_output=True,
                                text=True, env={**ENV, **(env or {})})
        self.assertEqual(result.returncode, 0, result.stdout[-4000:] + result.stderr[-4000:])
        return [json.loads(line) for line in result.stdout.splitlines()]

    def check_end_call(self, ops, call_id):
        ends = [o for o in ops if o['op'] == 'end_call']
        self.assertEqual(len(ends), 1)
        self.assertEqual(ends[0]['path'], '/api/gadget/voice/calls/end?call_id=' + call_id)
        self.assertTrue(ends[0]['end'])
        body = json.loads(ends[0]['body'])
        self.assertEqual(body['call_id'], call_id)
        self.assertLess(rfc3339(body['call_started_at']), rfc3339(body['call_ended_at']))
        return ends[0], body

    def test_ptt_held_audio_waits_for_the_call_and_only_it_goes_up(self):
        ops = self.run_case('ptt_startup')
        media = ops[0]
        self.assertEqual(media['op'], 'media')
        appends = [o for o in ops if o['op'] == 'send' and 'input_audio_buffer.append' in o['body']]
        bodies = {json.loads(o['body'])['type'] for o in ops if o['op'] == 'send' and o['body']}
        self.assertEqual(bodies, {'input_audio_buffer.append'})   # no commit, clear or response.create
        self.assertGreater(len(appends), 70)

    def test_ptt_start_buffer_overflow_is_reported_not_silent(self):
        self.run_case('ptt_overflow')

    def test_ptt_press_stops_the_reply_for_good(self):
        self.run_case('ptt_press_during_reply')

    def test_ptt_silent_press_never_resumes_the_old_reply(self):
        self.run_case('ptt_silent_press')

    def test_ptt_rapid_edges(self):
        self.run_case('ptt_rapid_edges')

    def test_ptt_edges_while_the_call_opens(self):
        self.run_case('ptt_edges_while_opening')

    def test_ptt_disconnect_replays_nothing_and_cleans_up(self):
        self.run_case('ptt_disconnect')

    def test_ptt_end_and_generations(self):
        self.run_case('ptt_end_and_generations')

    def test_ptt_reply_waiting_for_its_turn(self):
        self.run_case('ptt_waiting')

    def test_ptt_dropped_input_asks_once_and_the_call_goes_on(self):
        self.run_case('ptt_input_suppressed')

    def test_suppression_before_its_turn_never_shows_working(self):
        self.run_case('suppressed_before_turn')

    def test_ptt_new_press_outruns_a_queued_say_again_cue(self):
        self.run_case('ptt_stale_say_again')

    def test_unrelated_drops_never_cost_alias_protection(self):
        self.run_case('suppressed_flood_keeps_alias')

    def test_ptt_only_the_latest_holds_item_asks_again(self):
        self.run_case('ptt_input_suppressed_other')

    def test_hands_free_side_speech_suppression_is_silent(self):
        self.run_case('hands_free_input_suppressed')

    def test_ptt_gate_reports_a_dropped_hold_once(self):
        self.run_case('ptt_gate_dropped')

    def test_suppression_retires_only_that_items_caller_turn(self):
        self.run_case('suppressed_turns')

    def test_ptt_server_hold_and_hands_free_status(self):
        self.run_case('ptt_server_hold')

    def test_ptt_old_ids_stay_stale_and_a_full_table_ends_the_call(self):
        self.run_case('ptt_gate_capacity')

    def test_ptt_only_the_latest_items_turn_opens_a_reply(self):
        self.run_case('ptt_gate_latest_item')

    def test_ptt_older_work_reports_back_after_the_current_reply(self):
        self.run_case('ptt_gate_follow_up')

    def test_hands_free_shows_working_while_muse_is_on_it(self):
        self.run_case('hands_free_working')

    def test_an_interrupted_reply_settling_late_keeps_the_new_turn_unanswered(self):
        self.run_case('hands_free_interrupted_settle')

    def test_words_wait_for_the_speaker_to_drain_earlier_audio(self):
        self.run_case('caption_waits_for_speaker')

    def test_hands_free_playback_is_ordered_and_cushioned(self):
        self.run_case('hands_free_playout')

    def test_long_streamed_and_final_only_captions(self):
        self.run_case('long_call_captions')

    def test_captions_that_arent_utf8_stay_within_a_page(self):
        self.run_case('caption_not_utf8')

    def test_early_media_answers_its_turn_and_a_lost_reply_keeps_it_once(self):
        self.run_case('hands_free_early_media_and_keep_cap')

    def test_ptt_reply_done_is_the_current_replys_own(self):
        self.run_case('ptt_stale_completion')

    def test_ptt_quiet_does_not_catch_up_after_a_gap(self):
        self.run_case('ptt_hold_clock_gap')

    def test_ptt_start_replaced_before_the_session_takes_it(self):
        self.run_case('ptt_abandoned_start')

    def test_ptt_quiet_follows_early_held_audio_at_once(self):
        self.run_case('ptt_quiet_after_early_audio')

    def test_ptt_old_call_never_takes_the_new_calls_audio(self):
        self.run_case('ptt_cutover')

    def test_ptt_many_edges_while_connecting_last_wins(self):
        self.run_case('ptt_many_edges_while_connecting')

    def test_ptt_bad_turn_identity_plays_nothing(self):
        self.run_case('ptt_bad_turn_identity')

    def test_ptt_newest_reply_takes_over_and_press_cancels(self):
        self.run_case('ptt_playing_while_waiting')

    def test_hands_free_device_barge_in_cancels_and_drops_the_reply(self):
        self.run_case('device_barge_in')

    def test_device_barge_in_flushes_even_if_the_cancel_cannot_be_sent(self):
        self.run_case('device_barge_in_send_fails')

    def test_hang_up_while_the_record_is_saved_places_no_call(self):
        self.run_case('hang_up_while_saving')

    def test_device_barge_in_before_the_reply_speaks_keeps_all_of_it_quiet(self):
        self.run_case('device_barge_in_before_audio')

    def test_device_barge_in_fence_lifts_only_on_the_callers_own_stop(self):
        self.run_case('device_barge_in_stale_stop')

    def test_an_earlier_call_keeps_the_record_when_a_later_one_drops_before_it_is_up(self):
        self.run_case('saved_earlier_kept_when_later_drops')

    def test_quit_is_false_once_an_unconfirmed_end_call_is_given_up(self):
        self.run_case('quit_after_cleanup_gives_up')

    def test_quit_while_a_start_waits_tells_only_that_starts_end(self):
        self.run_case('quit_while_a_start_waits')

    def test_device_barge_in_fence_lifts_at_the_callers_turn(self):
        self.run_case('device_barge_in_turn_then_stop')

    def test_a_server_hold_after_a_device_barge_in_lets_no_reply_audio_through(self):
        self.run_case('device_barge_in_hold')

    def test_quit_mid_pump_stops_the_mic_at_once(self):
        self.run_case('quit_mid_pump')

    def test_quit_while_an_append_is_assembled_sends_none_of_it(self):
        self.run_case('quit_mid_append')

    def test_the_speechs_own_stop_after_a_server_hold_lifts_the_barge_in_fence(self):
        self.run_case('device_barge_in_hold_then_stop')

    def test_an_older_items_late_stop_after_a_server_hold_lifts_no_fence(self):
        self.run_case('device_barge_in_hold_stale_stop')

    def test_unnamed_speechs_stop_after_a_server_hold_lifts_the_barge_in_fence(self):
        self.run_case('device_barge_in_hold_unnamed')

    def test_a_later_call_replaces_the_earlier_calls_record_in_one_write(self):
        self.run_case('saved_replaced_in_one_write')

    def test_the_platforms_call_record_hooks_link_from_any_of_its_files(self):
        # The call object as the image links it: then the platform's library. With
        # CONFIG_MUSE_REALTIME_VOICE_SAVED_CALL there are no defaults: the platform's save and load, alone in an
        # archive member nothing else needs, are the ones the call uses, and without them the link fails. Off, the
        # weak defaults satisfy the link and the platform's are left out (RAM only, as on every board here).
        out = self.out
        hooks = out / 'platform_hooks.c'
        hooks.write_text('#include <stdbool.h>\n#include <stddef.h>\n#include <stdio.h>\n'
                         'bool muse_voice_call_save(const char *rec)\n'
                         '{ fprintf(stderr, "platform save%s\\n", rec ? "" : " (forget)"); return true; }\n'
                         'size_t muse_voice_call_load(char *out, size_t cap)\n'
                         '{ (void)out; (void)cap; fputs("platform load\\n", stderr); return 0; }\n')
        build([
            [*CC, '-std=c11', *SANITIZE, *WARN, '-c', str(hooks), '-o', str(out / 'platform_hooks.o')],
            ['ar', 'rcs', str(out / 'libplatform.a'), str(out / 'platform_hooks.o')],
            [*CXX, '-std=gnu++17', *SANITIZE, *WARN, '-DMUSE_VC_HOOKS_ELSEWHERE', *self.INC, '-c',
             str(TESTS / 'muse_voice_call_harness.cpp'), '-o', str(out / 'harness_elsewhere.o')],
        ])
        # (the option, the platform's library linked, links, the platform's hooks ran)
        for saved, platform, links, ran in ((True, True, True, True), (True, False, False, None),
                                            (False, True, True, False), (False, False, True, False)):
            with self.subTest(saved=saved, platform=platform):
                name = 'linkage_%d%d' % (saved, platform)
                obj = self.compile_call(name, '-DCONFIG_MUSE_ENABLED=1',
                                        f'-DCONFIG_MUSE_REALTIME_VOICE_SAVED_CALL={int(saved)}')
                linked = subprocess.run([*CXX, *SANITIZE, str(out / 'core.o'), str(obj),
                                         str(out / 'harness_elsewhere.o'),
                                         *([str(out / 'libplatform.a')] if platform else []), '-lm', '-o',
                                         str(out / name)], capture_output=True, text=True)
                self.assertEqual(linked.returncode == 0, links, linked.stdout + linked.stderr)
                if not links:   # for the missing hooks, not some other link error
                    self.assertIn('muse_voice_call_save', linked.stdout + linked.stderr)
                    continue
                result = subprocess.run([str(out / name), str(self.CASES.index('saved_hooks_link'))],
                                        capture_output=True, text=True, env=ENV)
                self.assertEqual(result.returncode, 0, result.stdout[-2000:] + result.stderr[-2000:])
                self.assertEqual('platform load' in result.stderr, ran, result.stderr[-2000:])
                self.assertEqual('platform save\n' in result.stderr, ran, result.stderr[-2000:])

    def test_quit_never_waits_past_its_budget(self):
        self.run_case('quit_budget')

    def test_quit_is_false_when_muse_refuses_the_end_call(self):
        self.run_case('quit_refused')

    def test_device_barge_in_resyncs_the_downlink(self):
        self.run_case('device_barge_in_resync')

    def test_device_barge_in_cancels_the_open_response_after_a_late_done(self):
        self.run_case('device_barge_in_late_done')

    def test_ptt_reply_captions_follow_the_gate(self):
        self.run_case('ptt_captions')

    def test_ptt_end_while_a_reply_waits_plays_nothing(self):
        self.run_case('ptt_end_while_held_reply')

    def test_ptt_hang_up_mid_pump_stops_the_mic_at_once(self):
        self.run_case('ptt_end_mid_pump')

    def test_ptt_server_stop_drains_confirmed_deferred_reply(self):
        self.run_case('ptt_stop_drains_deferred')

    def test_ptt_server_stop_never_promotes_ineligible_reply(self):
        self.run_case('ptt_stop_discards_ineligible')

    def test_ptt_stop_paces_deferred_reply_after_ack(self):
        self.run_case('ptt_stop_paced_ack_only')

    def test_ptt_stop_paces_reply_after_ack_then_media_eof(self):
        self.run_case('ptt_stop_paced_ack_eof')

    def test_ptt_stop_paces_reply_after_media_eof_then_ack(self):
        self.run_case('ptt_stop_paced_eof_ack')

    def test_ptt_stop_paces_output_only_reply_longer_than_consumer_tail(self):
        self.run_case('ptt_stop_paced_output_only')

    def test_ptt_stop_without_playback_progress_ends_at_existing_deadline(self):
        self.run_case('ptt_stop_no_progress_deadline')

    def test_ptt_stop_queued_playback_keeps_all_interruption_fences(self):
        self.run_case('ptt_stop_paced_interrupts')

    def test_greeting_hook(self):
        # A firmware's muse_voice_call_greeting() decides each call's greeting at its admission.
        for env, want in (({}, False), ({'HARNESS_GREETING': '1'}, True)):
            media = self.run_case('happy', env=env)[0]
            record = json.loads(media['body'].splitlines()[0])
            self.assertEqual(record['proactive_greeting_enabled'], want)

    def test_the_firmwares_call_hooks_link_from_any_of_its_files(self):
        # With MUSE_REALTIME_VOICE_CALL_HOOKS there are no defaults: the firmware's hooks, alone in an archive member
        # nothing else needs, are linked and asked at the call's admission; without them the image doesn't link.
        # Off, nothing asks for them.
        out = self.out
        hooks = {'greeting': 'bool muse_voice_call_greeting(void) { fputs("firmware greeting\\n", stderr); '
                             'return false; }\n',
                 'idle': 'int muse_voice_call_idle_s(void) { fputs("firmware idle\\n", stderr); return 0; }\n',
                 'max': 'int muse_voice_call_max_s(void) { fputs("firmware max\\n", stderr); return 0; }\n'}
        steps = []
        for hook, body in hooks.items():   # one archive member each: none is pulled in by another
            (out / f'firmware_{hook}.c').write_text('#include <stdbool.h>\n#include <stdio.h>\n' + body)
            steps.append([*CC, '-std=c11', *SANITIZE, *WARN, '-c', str(out / f'firmware_{hook}.c'), '-o',
                          str(out / f'firmware_{hook}.o')])
        build([*steps,
               ['ar', 'rcs', str(out / 'libfirmware.a'), *(str(out / f'firmware_{hook}.o') for hook in hooks)],
               [*CXX, '-std=gnu++17', *SANITIZE, *WARN, '-DMUSE_VC_CALL_HOOKS_ELSEWHERE', *self.INC, '-c',
                str(TESTS / 'muse_voice_call_harness.cpp'), '-o', str(out / 'harness_hooks_elsewhere.o')]])
        for hooks in (True, False):
            name = 'hooks_link_%d' % hooks
            build([[*CXX, '-std=gnu++17', *SANITIZE, *WARN, '-DCONFIG_MUSE_ENABLED=1',
                    f'-DCONFIG_MUSE_REALTIME_VOICE_CALL_HOOKS={int(hooks)}', *self.INC, '-include',
                    str(TESTS / 'host_compat.h'), '-include', str(FAKES / 'wall_clock.h'), '-c',
                    str(MUSE / 'muse_voice_call.cpp'), '-o', str(out / (name + '.o'))]])
            for firmware in (True, False):
                with self.subTest(hooks=hooks, firmware=firmware):
                    binary = out / ('%s_%d' % (name, firmware))
                    linked = subprocess.run([*CXX, *SANITIZE, str(out / 'core.o'), str(out / (name + '.o')),
                                             str(out / 'harness_hooks_elsewhere.o'),
                                             *([str(out / 'libfirmware.a')] if firmware else []), '-lm', '-o',
                                             str(binary)], capture_output=True, text=True)
                    if hooks and not firmware:
                        self.assertNotEqual(linked.returncode, 0, 'linked without the firmware\'s hooks')
                        for symbol in ('muse_voice_call_greeting', 'muse_voice_call_idle_s', 'muse_voice_call_max_s'):
                            self.assertIn(symbol, linked.stderr)
                        continue
                    self.assertEqual(linked.returncode, 0, linked.stderr[-2000:])
                    result = subprocess.run([str(binary), str(self.CASES.index('happy'))], capture_output=True,
                                            text=True, env=ENV)
                    self.assertEqual(result.returncode, 0, result.stdout[-2000:] + result.stderr[-2000:])
                    asked = hooks and firmware
                    for hook in ('greeting', 'idle', 'max'):
                        self.assertEqual('firmware %s\n' % hook in result.stderr, asked, (hook, result.stderr[-2000:]))

    def test_happy_path_and_hang_up(self):
        ops = self.run_case('happy')
        media = ops[0]
        self.assertEqual(media['op'], 'media')
        self.assertTrue(media['path'].startswith('/api/gadget/voice/calls?call_id='))
        call_id = media['path'].split('=', 1)[1]
        self.assertFalse(media['end'])   # the body stays open
        # The admission record, then the capability offer: end_call_stop.
        self.assertTrue(media['body'].endswith('\n') and media['body'].count('\n') == 2)
        first, offer = media['body'].splitlines()
        self.assertEqual(json.loads(offer), {'type': 'hatch.voice.capability.offer', 'end_call_stop': 1})
        # The whole record: no device class, on every board, and no device: the connection names it.
        self.assertEqual(json.loads(first), {
            'type': 'hatch.voice.call.start', 'call_id': call_id, 'call_media_type': 'audio',
            'proactive_greeting_enabled': False})
        appends = [o for o in ops if o['op'] == 'send' and o['body']]
        self.assertEqual(len(appends), 25)
        for op in appends:
            self.assertEqual(op['id'], media['id'])
            event = json.loads(op['body'])
            self.assertEqual(event['type'], 'input_audio_buffer.append')
            self.assertEqual(len(base64.b64decode(event['audio'], validate=True)), 1920)
        end, body = self.check_end_call(ops, call_id)
        self.assertEqual(body['thread_id'], '00000000-0000-4000-8000-000000000002')
        # The call's start comes from the response's Date header (no clock on the gadget).
        self.assertEqual(rfc3339(body['call_started_at']).date(), datetime.date(2026, 10, 9))
        # End-call first, then the half-close (an empty, final body chunk), then nothing.
        half = ops.index(end) + 1
        self.assertEqual(ops[half], {**ops[half], 'op': 'send', 'id': media['id'], 'end': True, 'body': ''})
        self.assertEqual(len(ops), half + 1)

    def test_every_build_admits_its_call_with_the_gadget_apis_fields(self):
        # The Voice PE's build draws on no screen; Link's voice build with a display backend (the e-paper 1.54G's)
        # has one, as the full UI does. The Gadget API's admission has no screen field: every build's record is the
        # same, and the call goes on the Gadget API (SERVICE_GADGET, muse_chat_session.cpp).
        voice_pe = ['-I', str(FAKES / 'voice_pe')]
        for name, config in (('call_voice_pe', voice_pe),
                             ('call_link_display', [*voice_pe, '-DCONFIG_HOMEHUB_DISPLAY=1'])):
            with self.subTest(name):
                media = self.run_case('happy', self.build_call(name, *config))[0]
                call_id = media['path'].split('=', 1)[1]
                self.assertEqual(json.loads(media['body'].splitlines()[0]), {
                    'type': 'hatch.voice.call.start', 'call_id': call_id, 'call_media_type': 'audio',
                    'proactive_greeting_enabled': False})
        session = (MUSE / 'muse_chat_session.cpp').read_text()
        opened = session[session.index('extern "C" int64_t muse_session_call_open('):]
        self.assertIn('open_stream_on(true, media ? K_CALL : K_END_CALL, "POST", path,', opened[:opened.index('\n}\n')])

    def test_the_call_waits_for_the_devices_registration_on_its_connection(self):
        ops = self.run_case('register_gate')
        self.assertEqual([o['op'] for o in ops[:2]], ['register', 'media'])
        self.assertEqual([o['op'] for o in ops].count('register'), 1)

    def test_a_hang_up_while_registering_places_no_call(self):
        self.run_case('register_hang_up')

    def test_without_the_registration_option_a_call_goes_as_with_no_platform(self):
        # CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER off (as on every board here, and when a build doesn't define it):
        # a call is the same, op for op, as one with the option on and no platform to register; and a platform's
        # registration isn't asked for at all.
        for name, flag in (('call_register_off', '-DCONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER=0'),
                           ('call_register_undefined', '-DMUSE_TEST_CALL_REGISTER_UNDEFINED')):
            off = self.build_call(name, '-DCONFIG_MUSE_ENABLED=1', flag)
            for case in ('happy', 'rejected', 'connection_lost', 'stop', 'ptt_startup', 'quit_open_call'):
                with self.subTest(build=name, case=case):
                    self.assertEqual(self.run_case(case, off), self.run_case(case))
            with self.subTest(build=name, case='register_off'):
                self.run_case('register_off', off)

    def test_session_control_stop_hangs_up_gracefully(self):
        ops = self.run_case('stop')
        call_id = ops[0]['path'].split('=', 1)[1]
        end, _ = self.check_end_call(ops, call_id)
        self.assertNotIn('reset', [o['op'] for o in ops])
        self.assertEqual(ops[ops.index(end) + 1]['end'], True)

    def test_rejection_still_sends_end_call(self):
        ops = self.run_case('rejected')
        self.check_end_call(ops, ops[0]['path'].split('=', 1)[1])

    def test_barge_in_flush_is_fenced(self):
        self.run_case('barge_in')

    def test_barge_in_resyncs_the_downlink(self):
        # After a hands-free barge-in the next reply's speaker samples are
        # bit-identical to the same reply on a fresh call (no resampler edge or phase from the reply talked over).
        self.run_case('barge_resync')

    def test_switch_input_hold(self):
        self.run_case('hold')

    def test_stream_dropped_before_head_leaves_no_call(self):
        self.run_case('dropped_before_head')

    def test_error_before_session(self):
        self.run_case('post_head_error')

    def test_lost_call_is_ended_on_the_next_connection(self):
        ops = self.run_case('connection_lost')
        call_id = ops[0]['path'].split('=', 1)[1]
        end, body = self.check_end_call(ops, call_id)
        self.assertEqual(body['thread_id'], '00000000-0000-4000-8000-000000000002')
        self.assertEqual([o['op'] for o in ops].count('media'), 1)   # nothing of the call replayed

    def test_new_call_waits_for_the_old_end_call(self):
        self.run_case('cleanup_before_new_call')

    def test_late_old_answer_leaves_the_new_call_alone(self):
        self.run_case('cleanup_stale_answer')

    def test_cleanup_tries_are_bounded(self):
        self.run_case('cleanup_bounded')

    def test_cleanup_expires(self):
        self.run_case('cleanup_expires')

    def test_start_during_background_try_waits_for_that_try_only(self):
        self.run_case('cleanup_gate_inflight')

    def test_refused_end_call_isnt_kept_when_the_connection_drops(self):
        self.run_case('cleanup_4xx_then_lost')

    def test_a_call_is_kept_until_its_end_is_confirmed(self):
        self.run_case('saved_lifecycle')

    def test_quit_ends_the_open_call(self):
        ops = self.run_case('quit_open_call')
        self.check_end_call(ops, ops[0]['path'].split('=', 1)[1])
        self.run_case('quit_unanswered')
        self.run_case('quit_idle')

    def test_quit_is_false_while_an_unconfirmed_call_is_kept(self):
        self.run_case('quit_unconfirmed')

    def test_quit_ends_a_start_not_taken_yet(self):
        self.run_case('quit_pending_start')

    def test_quit_during_a_blocked_connect_places_no_call(self):
        self.run_case('quit_while_connecting')

    def test_quit_while_the_record_is_saved_places_no_call(self):
        self.run_case('quit_while_saving')

    def test_an_earlier_unconfirmed_call_keeps_the_record_until_a_later_call_is_up(self):
        self.run_case('saved_earlier_outlives_a_later_start')

    def test_quit_right_after_a_restore_ends_the_kept_call(self):
        saved = Path(self.tmp.name) / 'saved-quit.json'
        env = {'MUSE_VC_SAVED': str(saved)}
        self.run_case('saved_crash', env=env)
        self.run_case('quit_after_restore', env=env)
        self.assertFalse(saved.exists())

    def test_a_crash_leaves_the_call_and_the_next_start_ends_it(self):
        saved = Path(self.tmp.name) / 'saved.json'
        saved.unlink(missing_ok=True)
        env = {'MUSE_VC_SAVED': str(saved)}
        call_id = self.run_case('saved_crash', env=env)[0]['call_id']
        rec = json.loads(saved.read_text())
        self.assertEqual((rec['call_id'], rec['thread_id']), (call_id, '00000000-0000-4000-8000-000000000002'))
        self.assertEqual(set(rec), {'call_id', 'started_ms', 'thread_id'})
        ops = self.run_case('saved_restart', env=env)
        end, body = self.check_end_call([o for o in ops if o['op'] == 'end_call'][:1], call_id)
        self.assertEqual(body['thread_id'], rec['thread_id'])
        self.assertLess(ops.index(end), [o['op'] for o in ops].index('media'))
        self.assertFalse(saved.exists())
        # Never confirmed: bounded tries, then forgotten.
        call_id = self.run_case('saved_crash', env=env)[0]['call_id']
        self.run_case('saved_restart_bounded', env=env)
        self.assertFalse(saved.exists())
        # Nothing kept: nothing sent.
        self.run_case('saved_nothing', env=env)

    def test_a_saved_call_longer_than_its_room_is_forgotten(self):
        saved = Path(self.tmp.name) / 'saved-overlong.json'
        env = {'MUSE_VC_SAVED': str(saved)}
        self.run_case('saved_crash', env=env)
        self.assertTrue(saved.exists())
        self.run_case('saved_overlong', env={**env, 'MUSE_VC_LOAD_EXTRA': '256'})
        self.assertFalse(saved.exists())

    def test_send_failure(self):
        self.run_case('send_fails')

    def test_no_answer_deadlines(self):
        self.run_case('no_answer')

    def test_idle_ignores_keepalive_silence(self):
        self.run_case('idle')

    def test_max_hook(self):
        # A firmware's muse_voice_call_max_s() sets the call's length limit: at 120 s the caller's ongoing call ends
        # on its time limit, not the setting's 900 s.
        self.run_case('hook_max', env={'HARNESS_MAX_S': '120', 'HARNESS_END_S': '120'})

    def test_idle_hook(self):
        # A firmware's muse_voice_call_idle_s() sets the call's quiet limit: at 90 s the call stays up through the
        # setting's 45 s of keepalive silence and ends all quiet at 90 s.
        self.run_case('hook_idle', env={'HARNESS_IDLE_S': '90', 'HARNESS_END_S': '90'})

    def test_hook_limits_stay_within_the_settings_ranges(self):
        # The hooks' limits are kept within the settings' ranges (quiet 15-1800 s, length 60-7200 s).
        self.run_case('hook_idle', env={'HARNESS_IDLE_S': '5', 'HARNESS_END_S': '15'})
        self.run_case('hook_idle', env={'HARNESS_IDLE_S': '4000', 'HARNESS_MAX_S': '7200', 'HARNESS_END_S': '1800',
                                        'HARNESS_STEP_MS': '1000'})
        self.run_case('hook_max', env={'HARNESS_MAX_S': '30', 'HARNESS_END_S': '60'})
        self.run_case('hook_max', env={'HARNESS_MAX_S': '86400', 'HARNESS_END_S': '7200', 'HARNESS_STEP_MS': '1000'})

    def test_server_ends_media(self):
        self.run_case('remote_end')

    def test_generations_fence_calls(self):
        self.run_case('generations')

    def test_unreachable(self):
        self.run_case('unreachable')

    def test_hang_up_before_start(self):
        self.run_case('hang_up_before_start')

    def test_hang_up_while_connecting(self):
        self.run_case('hang_up_while_connecting')

    def test_long_line(self):
        self.run_case('long_line')

    def test_backpressure_takes_a_whole_frame(self):
        self.run_case('backpressure')

    def test_unconfirmed_end_call_drops_the_connection(self):
        self.run_case('end_call_unconfirmed')

    def test_hold_released_before_poll_uploads_nothing_held(self):
        self.run_case('hold_race')

    def test_long_speech_is_not_idle(self):
        self.run_case('long_speech')

    def test_nothing_plays_or_uploads_before_exact_readiness(self):
        self.run_case('pre_ready_identity')

    def test_hang_up_drops_a_partial_append(self):
        self.run_case('mute_partial')


class VoicePeCallLoop(unittest.TestCase):
    """main/voice.c's call loop against board, player and call fakes: the mute
    switch stops captured audio before it's handed on, and no caller text is logged."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.binary = Path(cls.tmp.name) / 'voice_pe'
        build([[*CC, '-std=gnu11', *SANITIZE, *WARN, *JSON_WARN, '-Wno-unused-function', '-Wno-unused-parameter',
                '-Wno-unused-variable', '-I', str(FAKES / 'voice_pe'), '-I', str(FAKES), '-I', str(JSON_SRC),
                '-I', str(TESTS), '-I', str(ROOT / 'main'), '-I', str(MUSE),
                str(TESTS / 'voice_pe_call_harness.c'), str(MUSE / 'muse_voice_call_core.c'),
                *cjson_source(JSON_SRC), '-lm', '-o', str(cls.binary)]])

        # With musegadgets BLE audio: a press goes to the phone or to Muse by route.
        mg = ROOT / 'components/muse_gadget_ble'
        cls.ble_binary = Path(cls.tmp.name) / 'voice_pe_ble'
        build([[*CC, '-std=gnu11', *SANITIZE, *WARN, *JSON_WARN, '-Wno-unused-function', '-Wno-unused-parameter',
                '-Wno-unused-variable', '-DCONFIG_MUSE_GADGET_BLE_AUDIO=1', '-I', str(FAKES / 'voice_pe'),
                '-I', str(FAKES), '-I', str(JSON_SRC), '-I', str(TESTS), '-I', str(ROOT / 'main'), '-I', str(MUSE),
                '-I', str(mg / 'include'), '-I', str(ROOT.parent / 'protocols'),
                str(TESTS / 'voice_pe_call_harness.c'), str(MUSE / 'muse_voice_call_core.c'), str(mg / 'mg_route.c'),
                str(JSON_SRC / 'cJSON.c'), '-lm', '-o', str(cls.ble_binary)]])

        # With "Hey Muse" (the reSpeaker XVF3800's build): main/wake_word.c and the listen around it, with a
        # 2 s hands-free limit.
        ww = ROOT / 'components/muse_wakeword'
        cls.wake_binary = Path(cls.tmp.name) / 'voice_pe_wake'
        build([[*CC, '-std=gnu11', *SANITIZE, *WARN, *JSON_WARN, '-Wno-unused-function', '-Wno-unused-parameter',
                '-Wno-unused-variable', '-DCONFIG_MUSE_WAKEWORD_ENABLE=1',
                '-DCONFIG_MUSE_WAKEWORD_START_TIMEOUT_MS=2500', '-DCONFIG_MUSE_WAKEWORD_END_SILENCE_MS=700',
                '-DCONFIG_MUSE_WAKEWORD_MAX_CAPTURE_MS=2000', '-DCONFIG_HOMEHUB_WAKE_SPEECH_RMS=512',
                '-DCONFIG_MUSE_DEVICE_MODEL_NAME="Test board"',
                '-I', str(FAKES / 'voice_pe'), '-I', str(FAKES / 'wake'), '-I', str(FAKES), '-I', str(JSON_SRC),
                '-I', str(TESTS), '-I', str(ROOT / 'main'), '-I', str(MUSE), '-I', str(ww / 'include'),
                str(TESTS / 'voice_pe_call_harness.c'), str(ROOT / 'main/wake_word.c'), str(ww / 'muse_wakeword_core.c'),
                str(MUSE / 'muse_voice_call_core.c'), *cjson_source(JSON_SRC), '-lm', '-o', str(cls.wake_binary)]])

    def run_case(self, case, binary=None):
        result = subprocess.run([str(binary or self.binary), str(case)], capture_output=True, text=True, env=ENV)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_hands_free_wait_with_no_press_is_idle_and_a_failed_mic_backs_off(self):
        # A 1 s wait with nothing in it came back as an error, and the voice task slept 200 ms
        # before the next one, holding up a push-to-talk press.
        self.run_case(20, self.wake_binary)

    def test_turning_listening_off_drops_the_note_at_once_even_if_on_again(self):
        self.run_case(21, self.wake_binary)
        self.run_case(22, self.wake_binary)
        self.run_case(28, self.wake_binary)   # after its end was queued: the note's guard says no

    def test_a_press_while_the_wake_waits_for_speech_is_a_turn_of_its_own(self):
        self.run_case(29, self.wake_binary)
        self.run_case(30, self.wake_binary)   # a tap there is still a tap: none of the wake's audio
        self.run_case(31, self.wake_binary)   # a press during the read that hears speech wins too

    def test_a_press_during_a_hands_free_note_holds_it_until_the_release(self):
        self.run_case(23, self.wake_binary)

    def test_a_hands_free_note_stops_at_its_own_limit(self):
        self.run_case(24, self.wake_binary)

    def test_the_ring_shows_listening_only_while_it_listens(self):
        self.run_case(25, self.wake_binary)

    def test_wake_off_that_isnt_saved_says_so_and_status_reads_the_saved_setting(self):
        out = self.run_case(26, self.wake_binary)
        self.assertIn("@wake error: the setting couldn't be saved\n", out)
        # Listening is off now, but the saved setting (what the next boot does) is still on: status says so.
        self.assertIn('@status {"board":"Test board","device":{"fw":"test"},"wake_word":true}\n', out)
        out = self.run_case(27, self.wake_binary)
        self.assertIn('@status {"board":"Test board","device":{"fw":"test"},"wake_word":true}\n', out)

    def test_ble_press_goes_to_the_phone_wifi_press_is_a_call(self):
        self.run_case(0, self.ble_binary)   # the call loop is unchanged with BLE built in
        self.run_case(2, self.ble_binary)   # a phone is up: BLE
        self.run_case(3, self.ble_binary)   # Wi-Fi only: a realtime call
        self.run_case(4, self.ble_binary)   # Wi-Fi-only policy with a phone up: still the call

    def test_the_mute_switch_wins_over_ble_and_wifi_captures(self):
        self.run_case(5, self.ble_binary)   # a client's start_mic while muted: the mic never opens
        self.run_case(6, self.ble_binary)   # a press to the phone: the capture stops at the switch, unsent
        self.run_case(7, self.ble_binary)   # a client's start_mic: the same
        self.run_case(8, self.ble_binary)   # a Wi-Fi press: the turn is cancelled at the switch

    def test_the_hold_contract_on_the_phone_route(self):
        self.run_case(11, self.ble_binary)   # a tap: nothing reaches the client
        self.run_case(12, self.ble_binary)   # held: button_down at the threshold, the pre-roll first, kept
        self.run_case(13, self.ble_binary)   # 280 ms held: the release tail doesn't count toward the minimum

    def test_a_client_gone_mid_turn_leaves_the_ring_idle(self):
        self.run_case(9, self.ble_binary)    # the link drops as the press ends: idle, not 60 s of thinking
        self.run_case(10, self.ble_binary)   # still linked: thinking

    def test_only_audio_before_the_release_decides_tap_or_note(self):
        self.run_case(14)   # 280 ms held: a call, though the tail makes the capture longer than 300 ms
        self.run_case(15)   # 500 ms held: a voice note, not a call
        self.run_case(14, self.ble_binary)
        self.run_case(15, self.ble_binary)

    def test_a_capture_cut_short_before_the_release_is_no_tap(self):
        self.run_case(16)
        self.run_case(16, self.ble_binary)

    def test_mute_during_capture_drops_that_chunk(self):
        self.run_case(0)

    def test_mute_between_captures_drops_the_next(self):
        self.run_case(1)


class VoiceCallWiring(unittest.TestCase):
    """muse_chat_session.cpp compiles with calls on and off, and with them off
    it neither names an app ID nor calls into the call."""

    def compile_session(self, calls, *extra):
        require_cjson(JSON_SRC)
        inc = ['-I', str(FAKES / 'session'), '-I', str(FAKES), '-I', str(JSON_SRC), '-I', str(TESTS / 'link_fakes'),
               '-I', str(TESTS), '-I', str(MUSE), '-I', str(ROOT / 'components/noise_core/include'),
               '-I', str(ROOT / 'components/noise_device_key_auth/include'),
               '-I', str(ROOT / 'components/minimp3/include')]
        command = [*CXX, '-std=gnu++17', *WARN, *([] if calls else ['-DMUSE_TEST_CALLS_OFF']), *inc,
                   '-include', str(TESTS / 'host_compat.h'), *extra, str(MUSE / 'muse_chat_session.cpp')]
        result = subprocess.run(command, capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr[-4000:])
        return result.stdout

    def test_session_compiles_with_calls_on(self):
        self.compile_session(True, '-fsyntax-only')

    def test_calls_on_without_registration_leave_no_registration_in_the_session(self):
        # Live calls on, CONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER off or undefined (every board here): the session
        # compiles, and none of the registration glue is in it.
        for flag in ('-DCONFIG_MUSE_REALTIME_VOICE_CALL_REGISTER=0', '-DMUSE_TEST_CALL_REGISTER_UNDEFINED'):
            with self.subTest(flag=flag):
                self.compile_session(True, '-fsyntax-only', flag)
                source = self.compile_session(True, '-E', '-P', flag)
                body = source[source.index('static const char *TAG = "muse_chat_session"'):]
                for name in ('s_cr', 'cr_poll', 'cr_handback_poll', 'muse_session_call_register', 'muse_cr_'):
                    self.assertNotIn(name, body)
                self.assertIn('muse_voice_call_poll', body)

    def test_calls_off_leaves_the_session_as_it_was(self):
        self.compile_session(False, '-fsyntax-only')
        source = self.compile_session(False, '-E', '-P')
        body = source[source.index('static const char *TAG = "muse_chat_session"'):]
        self.assertNotIn('app_id', body)
        self.assertNotIn('muse_voice_call', body)
        self.assertNotIn('muse_session_call', body)


if __name__ == '__main__':
    unittest.main()
