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

from __future__ import annotations

import http.client
import io
import json
import urllib.request
from types import SimpleNamespace

import pytest

from musegadget import muse_api

TOKENS = {"access_token": "new-a", "refresh_token": "new-r"}


@pytest.fixture
def sent(monkeypatch):
    bodies: list[dict] = []

    def fake_open(req, timeout):
        bodies.append((req.get_header("Authorization"), json.loads(req.data)))
        return io.BytesIO(json.dumps(TOKENS).encode())

    monkeypatch.setattr(muse_api, "_open", fake_open)
    return bodies


def test_refresh_sends_only_the_device_id_without_a_key(sent):
    assert muse_api.refresh_device_token("r", "gadget-abcdef") == (TOKENS, 200)
    assert sent == [("Bearer hatch_refresh:r", {"device_id": "gadget-abcdef"})]


def test_refresh_sends_the_sdk_token(sent):
    muse_api.refresh_device_token("r", "gadget-abcdef", sdk_token="mgst_token")
    assert sent == [("Bearer hatch_refresh:r", {"device_id": "gadget-abcdef", "sdk_token": "mgst_token"})]



def test_refresh_never_presents_the_access_token_or_doubles_the_prefix(sent):
    for stored in ("hatch_refresh:raw-r", "raw-r"):
        sent.clear()
        assert muse_api.refresh_device_token(stored, "gadget-abcdef") == (TOKENS, 200)
        assert [header for header, _ in sent] == ["Bearer hatch_refresh:raw-r"]


def test_a_refresh_that_never_reached_the_api_whole_says_so(monkeypatch):
    # urllib raises URLError only while connecting and sending: nothing used the token, so it can go again.
    calls = []

    def fake_open(req, timeout):
        calls.append(1)
        raise muse_api.urllib.error.URLError(ConnectionRefusedError(61, "refused"))

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.refresh_device_token("r", "gadget-abcdef") == (None, None)
    assert calls == [1]   # one attempt: a refresh is never sent again within a call


@pytest.mark.parametrize("failure", [TimeoutError("timed out"), ConnectionResetError(54, "reset"),
                                     http.client.RemoteDisconnected("closed")])
def test_a_refresh_with_no_answer_after_it_went_may_have_rotated(monkeypatch, failure):
    # Raised while waiting for the answer: the API may have rotated the pair, and its answer is lost.
    calls = []

    def fake_open(req, timeout):
        calls.append(1)
        raise failure

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.refresh_device_token("r", "gadget-abcdef") == (None, muse_api.NO_ANSWER)
    assert calls == [1]


def test_a_200_without_tokens_may_have_rotated(monkeypatch):
    monkeypatch.setattr(muse_api, "_open", lambda req, timeout: io.BytesIO(b'{"payload": {}}'))
    assert muse_api.refresh_device_token("r", "gadget-abcdef") == (None, muse_api.NO_ANSWER)


@pytest.mark.parametrize("status, rotated", [
    (None, False), (307, False), (400, False), (403, False), (429, False), (503, False),
    (muse_api.NO_ANSWER, True), (500, True), (502, True), (504, True),
])
def test_which_failed_refreshes_may_have_rotated_the_pair(status, rotated):
    assert muse_api.may_have_rotated(status) is rotated


def test_a_rejected_refresh_reports_401(monkeypatch):
    def fake_open(req, timeout):
        raise muse_api.urllib.error.HTTPError(req.full_url, 401, "", {}, io.BytesIO(b""))

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.refresh_device_token("r", "gadget-abcdef") == (None, 401)


@pytest.mark.parametrize("operation", ["fetch", "refresh"])
def test_short_http_body_is_a_retryable_failure(monkeypatch, operation):
    def fake_open(req, timeout):
        wire = b'HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n{"partial":'
        sock = SimpleNamespace(makefile=lambda mode: io.BytesIO(wire))
        response = http.client.HTTPResponse(sock)
        response.begin()
        return response

    monkeypatch.setattr(muse_api, "_open", fake_open)
    if operation == "fetch":
        assert muse_api.fetch_vms_with_status("a") == ([], None)
    else:
        # The answer to a refresh that went: the API may have rotated the pair (muse_api.may_have_rotated()).
        assert muse_api.refresh_device_token("r", "gadget-abcdef") == (None, muse_api.NO_ANSWER)


@pytest.mark.parametrize("operation", ["fetch", "refresh"])
def test_invalid_response_encoding_is_a_retryable_failure(monkeypatch, operation):
    def fake_open(req, timeout):
        wire = b'HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n\xff'
        sock = SimpleNamespace(makefile=lambda mode: io.BytesIO(wire))
        response = http.client.HTTPResponse(sock)
        response.begin()
        return response

    monkeypatch.setattr(muse_api, "_open", fake_open)
    if operation == "fetch":
        assert muse_api.fetch_vms_with_status("a") == ([], None)
    else:
        # The answer to a refresh that went: the API may have rotated the pair (muse_api.may_have_rotated()).
        assert muse_api.refresh_device_token("r", "gadget-abcdef") == (None, muse_api.NO_ANSWER)


def test_wake_names_the_vm_with_the_device_token(monkeypatch):
    sent = []

    class Answer(io.BytesIO):
        def getcode(self):
            return 200

    def fake_open(req, timeout):
        sent.append((req.get_method(), req.full_url, req.get_header("Authorization"), json.loads(req.data)))
        return Answer()

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.wake_vm("a", "vm-1", "https://api.example") == muse_api.WakeAnswer(200, None)
    assert sent == [("POST", "https://api.example/vm/wake", "Bearer a", {"vm_id": "vm-1"})]


@pytest.mark.parametrize("failure, status", [
    (lambda req: muse_api.urllib.error.HTTPError(req.full_url, 401, "", {}, io.BytesIO(b"")), 401),
    (lambda req: muse_api.urllib.error.HTTPError(req.full_url, 404, "", {}, io.BytesIO(b"")), 404),
    (lambda req: muse_api.urllib.error.URLError("no route"), None),
    (lambda req: TimeoutError("timed out"), None),
])
def test_a_failed_wake_reports_its_status_and_never_raises(monkeypatch, failure, status):
    def fake_open(req, timeout):
        raise failure(req)

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.wake_vm("a", "vm-1") == muse_api.WakeAnswer(status, None)


def _headers(**fields):
    message = http.client.HTTPMessage()
    for name, value in fields.items():
        message[name.replace("_", "-")] = value
    return message


def test_a_zoneless_http_date_is_gmt_whatever_the_local_zone(monkeypatch):
    # The obsolete asctime form names no zone: it's GMT (RFC 9110), not this machine's local time.
    import time
    monkeypatch.setenv("TZ", "Europe/Paris")
    time.tzset()
    try:
        assert muse_api.retry_after_s("Thu Nov  5 09:50:00 2026", "Thu, 05 Nov 2026 09:40:00 GMT") == 600
    finally:
        monkeypatch.undo()
        time.tzset()


def test_a_503_wake_reports_its_retry_after(monkeypatch):
    def fake_open(req, timeout):
        raise muse_api.urllib.error.HTTPError(req.full_url, 503, "", _headers(Retry_After="120"), io.BytesIO(b""))

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.wake_vm("a", "vm-1") == muse_api.WakeAnswer(503, 120)


@pytest.mark.parametrize("headers, retry_after", [
    (_headers(Retry_After="120"), 120),
    (_headers(Retry_After="0"), 0),
    (_headers(retry_after="45"), 45),   # header names are case-insensitive
    (_headers(Retry_After="Thu, 05 Nov 2026 10:40:00 GMT", Date="Thu, 05 Nov 2026 09:40:00 GMT"), 3600),
    (_headers(Retry_After="Thu, 05 Nov 2026 09:00:00 GMT", Date="Thu, 05 Nov 2026 09:40:00 GMT"), 0),
    (_headers(), None),
    (_headers(Retry_After="soon"), None),
    (_headers(Retry_After="12s"), None),
    (None, None),
])
def test_a_limited_wake_reports_its_retry_after(monkeypatch, headers, retry_after):
    def fake_open(req, timeout):
        raise muse_api.urllib.error.HTTPError(req.full_url, 429, "", headers, io.BytesIO(b""))

    monkeypatch.setattr(muse_api, "_open", fake_open)
    assert muse_api.wake_vm("a", "vm-1") == muse_api.WakeAnswer(429, retry_after)


def test_retry_after_forms():
    assert muse_api.retry_after_s("30") == 30
    assert muse_api.retry_after_s("99999999999999") == 86400            # capped at a day
    at = "Thu, 05 Nov 2026 09:41:00 GMT"
    assert muse_api.retry_after_s(at, now=1793871600) == 60               # from this clock without a Date
    assert muse_api.retry_after_s(at, "Thu, 05 Nov 2026 09:40:30 GMT", now=1) == 30   # the server's Date first
    assert muse_api.retry_after_s(at, "garbage", now=1793871600) == 60   # an unreadable Date: this clock
    assert muse_api.retry_after_s("Fri, 06 Nov 2026 09:41:00 GMT", now=1793871600) == 86400
    assert muse_api.retry_after_s(at, now=1000) is None                  # no Date and this clock isn't set
    assert muse_api.retry_after_s(at, "Thu, 05 Nov 2026 09:40:00 GMT", now=1000) == 60   # the Date still counts
    assert muse_api.retry_after_s("9" * 5000) == 86400                  # never through int() whole
    assert muse_api.retry_after_s("0000000120") == 120
    for value in (None, "", " ", "-5", "1.5", "١٢"):
        assert muse_api.retry_after_s(value) is None, value


def test_api_requests_use_the_pinned_context(monkeypatch):
    contexts = []

    def build_opener(*handlers):
        contexts.extend(h._context for h in handlers if isinstance(h, urllib.request.HTTPSHandler))
        return SimpleNamespace(open=lambda req, timeout: None)

    monkeypatch.setattr(muse_api.urllib.request, "build_opener", build_opener)
    monkeypatch.setattr(muse_api, "_opener", None)
    monkeypatch.delenv("MUSEGADGET_CUSTOM_SERVER_HOSTS", raising=False)
    muse_api._open(urllib.request.Request("https://api.muse.ai/fetch_vms"), 5)
    assert contexts == [muse_api.tls.pinned_context()]
