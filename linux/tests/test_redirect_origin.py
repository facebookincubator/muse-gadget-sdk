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

"""Requests that carry a token follow a redirect only within their origin.

Real HTTPS and HTTP servers on 127.0.0.1 record every request they get, so a
test sees exactly what reached each origin.
"""

from __future__ import annotations

import asyncio
import datetime
import http.server
import ipaddress
import json
import logging
import select
import socket
import socketserver
import ssl
import threading
import time
import urllib.parse
from types import SimpleNamespace

import pytest
from cryptography import x509
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.serialization import Encoding, NoEncryption, PrivateFormat
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID

from musegadget import config, muse_api, tls
from musegadget.executor import Account, Executor
from musegadget.identity import Identity
from musegadget.link_client import DeviceDescription, LinkSession, Outcome
from musegadget.service import TOKEN_RETRY_S, Service

ACCESS = "synthetic-access"
REFRESH = "synthetic-refresh"
SDK_TOKEN = "mgst_" + "A" * 43
VMS = {"vm_list": [{"vm_url": "wss://vm.example", "vm_auth_token": "vm-token", "vm_id": "vm-1",
                    "default": True}]}
TOKENS = {"access_token": "new-a", "refresh_token": "new-r"}
REDIRECTS = (301, 302, 303, 307, 308)


def _cert(subject, key, issuer_name, issuer_key, *, ca):
    now = datetime.datetime.now(datetime.timezone.utc)
    builder = (
        x509.CertificateBuilder()
        .subject_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, subject)]))
        .issuer_name(x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, issuer_name)]))
        .public_key(key.public_key())
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(days=1))
        .not_valid_after(now + datetime.timedelta(days=1))
        .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True)
        .add_extension(x509.SubjectKeyIdentifier.from_public_key(key.public_key()), critical=False)
        .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(issuer_key.public_key()),
                       critical=False)
        .add_extension(x509.KeyUsage(
            digital_signature=not ca, content_commitment=False, key_encipherment=False,
            data_encipherment=False, key_agreement=False, key_cert_sign=ca, crl_sign=ca,
            encipher_only=False, decipher_only=False), critical=True)
    )
    if not ca:
        builder = (
            builder
            .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.SERVER_AUTH]), critical=False)
            .add_extension(x509.SubjectAlternativeName([
                x509.DNSName("localhost"), x509.IPAddress(ipaddress.ip_address("127.0.0.1"))]),
                critical=False)
        )
    return builder.sign(issuer_key, hashes.SHA256())


@pytest.fixture(scope="module")
def tls_pair(tmp_path_factory):
    """A server context for localhost and 127.0.0.1, and a client context that trusts only it."""
    directory = tmp_path_factory.mktemp("tls")
    ca_key, key = ec.generate_private_key(ec.SECP256R1()), ec.generate_private_key(ec.SECP256R1())
    ca = _cert("redirect test CA", ca_key, "redirect test CA", ca_key, ca=True)
    leaf = _cert("localhost", key, "redirect test CA", ca_key, ca=False)
    certfile, keyfile = directory / "leaf.crt", directory / "leaf.key"
    certfile.write_bytes(leaf.public_bytes(Encoding.PEM))
    keyfile.write_bytes(key.private_bytes(Encoding.PEM, PrivateFormat.PKCS8, NoEncryption()))
    server = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    server.load_cert_chain(certfile, keyfile)
    client = ssl.create_default_context(cadata=ca.public_bytes(Encoding.PEM).decode())
    return SimpleNamespace(server=server, client=client)


class Origin:
    """An HTTP(S) server on 127.0.0.1 that records each request and answers from ``routes``.

    A path without a route gets a 401, as a server that doesn't know the token would answer.
    """

    def __init__(self, context: ssl.SSLContext | None = None) -> None:
        self.requests: list[dict] = []
        self.routes: dict[str, tuple[int, dict, bytes]] = {}
        origin = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def handle_one(self):
                length = int(self.headers.get("Content-Length") or 0)
                origin.requests.append({
                    "method": self.command, "path": self.path, "host": self.headers.get("Host"),
                    "authorization": self.headers.get("Authorization"),
                    "proxy_authorization": self.headers.get("Proxy-Authorization"),
                    "body": self.rfile.read(length) if length else b"",
                })
                status, headers, body = origin.routes.get(self.path, (401, {}, b""))
                self.send_response(status)
                for name, value in headers.items():
                    self.send_header(name, value)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            do_GET = do_POST = handle_one

            def log_message(self, *args):
                pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        if context is not None:
            self.httpd.socket = context.wrap_socket(self.httpd.socket, server_side=True)
        self.scheme = "https" if context is not None else "http"
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, args=(0.05,), daemon=True)
        self.thread.start()

    def url(self, host: str = "127.0.0.1") -> str:
        return f"{self.scheme}://{host}:{self.port}"

    def answer(self, path: str, status: int, body: object = None, **headers: str) -> None:
        self.routes[path] = (status, headers, json.dumps(body).encode() if body is not None else b"")

    def close(self) -> None:
        self.httpd.shutdown()
        self.httpd.server_close()


@pytest.fixture
def origins(tls_pair, monkeypatch):
    """``api``: the API origin; ``other``: another HTTPS port; ``plain``: an http:// server."""
    monkeypatch.setattr(tls, "client_context", lambda: tls_pair.client)
    monkeypatch.setattr(muse_api, "_opener", None)
    servers = SimpleNamespace(api=Origin(tls_pair.server), other=Origin(tls_pair.server), plain=Origin())
    yield servers
    for server in vars(servers).values():
        server.close()


def elsewhere(origins, kind: str) -> str:
    """A URL in another origin than ``origins.api.url()``."""
    return {
        "host": origins.api.url("localhost"),       # the same server, under another name
        "port": origins.other.url(),
        "host and port": origins.other.url("localhost"),
        "http": origins.plain.url(),                # https to http
    }[kind]


def only_the_first_request_was_sent(origins, path):
    assert [(r["path"], r["host"]) for r in origins.api.requests] == [(path, f"127.0.0.1:{origins.api.port}")]
    assert origins.other.requests == [] and origins.plain.requests == []


# --- The origin rule -----------------------------------------------------------

@pytest.mark.parametrize("url, target, same", [
    ("https://api.muse.ai", "https://api.muse.ai/fetch_vms?x=1", True),
    ("https://api.muse.ai/a", "https://API.Muse.AI:443/b", True),
    ("wss://hatch.metaaivm.com/v1/noise", "wss://hatch.metaaivm.com:443/v2/noise", True),
    ("http://127.0.0.1:8080/a", "http://127.0.0.1:8080/b", True),
    ("https://api.muse.ai", "http://api.muse.ai", False),
    ("https://api.muse.ai", "http://api.muse.ai:443", False),
    ("https://api.muse.ai", "https://api.muse.ai:8443", False),
    ("https://api.muse.ai", "https://api.muse.ai.example", False),
    ("https://api.muse.ai", "https://user@api.muse.ai", False),
    ("https://api.muse.ai", "https://evil.example\\@api.muse.ai", False),
    ("https://api.muse.ai", "https://api.muse.ai:99999", False),
    ("https://api.muse.ai", "ftp://api.muse.ai", False),
    ("https://api.muse.ai", "/relative", False),
    ("wss://hatch.metaaivm.com", "https://hatch.metaaivm.com", False),
    ("https://api.muse.ai", "https://[api.muse.ai].evil.example", False),
    ("https://api.muse.ai", "https://[api.muse.ai]", False),
    ("https://api.muse.ai", "https://api.muse.ai]", False),
    ("https://[::1]:8443/a", "https://[0:0:0:0:0:0:0:1]:8443/b", True),
    ("https://[::1]", "https://[::1].evil.example", False),
    ("https://[::1]", "https://[::2]", False),
])
def test_same_origin_means_the_same_scheme_host_and_port(url, target, same):
    assert muse_api.same_origin(url, target) is same


def test_a_bracketed_name_is_never_the_host(monkeypatch):
    # Pythons before urlsplit's bracketed-host checks read api.muse.ai as the
    # host of https://[api.muse.ai].evil.example; with the checks turned off,
    # this one does too.
    for check in ("_check_bracketed_netloc", "_check_bracketed_host"):
        monkeypatch.setattr(urllib.parse, check, lambda value: None, raising=False)
    cache_clear = getattr(urllib.parse.urlsplit, "cache_clear", lambda: None)   # cached since 3.11
    cache_clear()
    try:
        target = "https://[api.muse.ai].evil.example/fetch_vms"
        try:
            old_parse = urllib.parse.urlsplit(target).hostname == "api.muse.ai"
        except ValueError:
            old_parse = False
        if not old_parse:
            pytest.skip("this Python's urlsplit can't be made to parse as the older ones do")
        assert not muse_api.same_origin("https://api.muse.ai/fetch_vms", target)
        assert not muse_api.same_origin("https://api.muse.ai/x", "https://[api.muse.ai]:443/x")
    finally:
        cache_clear()


# --- fetch_vms and the token refresh -------------------------------------------

@pytest.mark.parametrize("kind", ["host", "port", "host and port", "http"])
@pytest.mark.parametrize("code", REDIRECTS)
def test_fetch_vms_sends_nothing_to_another_origin(origins, code, kind):
    origins.api.answer("/fetch_vms", code, Location=elsewhere(origins, kind) + "/fetch_vms")
    vms, status = muse_api.fetch_vms_with_status(ACCESS, origins.api.url())
    assert (vms, status) == ([], code)          # a failure worth retrying, not a rejected token
    only_the_first_request_was_sent(origins, "/fetch_vms")
    assert origins.api.requests[0]["authorization"] == f"Bearer {ACCESS}"


@pytest.mark.parametrize("kind", ["host", "port", "host and port", "http"])
@pytest.mark.parametrize("code", REDIRECTS)
def test_token_refresh_sends_nothing_to_another_origin(origins, code, kind):
    origins.api.answer("/device_token/refresh", code,
                       Location=elsewhere(origins, kind) + "/device_token/refresh")
    tokens, status = muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url(), SDK_TOKEN)
    assert (tokens, status) == (None, code)
    only_the_first_request_was_sent(origins, "/device_token/refresh")
    assert origins.api.requests[0]["authorization"] == f"Bearer hatch_refresh:{REFRESH}"


@pytest.mark.parametrize("absolute", [False, True])
@pytest.mark.parametrize("code", REDIRECTS)
def test_fetch_vms_follows_a_redirect_within_the_origin(origins, code, absolute):
    target = (origins.api.url() if absolute else "") + "/v2/fetch_vms"
    origins.api.answer("/fetch_vms", code, {"moved": True}, Location=target)
    origins.api.answer("/v2/fetch_vms", 200, VMS)
    vms, status = muse_api.fetch_vms_with_status(ACCESS, origins.api.url())
    assert status == 200 and [vm["vm_id"] for vm in vms] == ["vm-1"]
    assert [(r["method"], r["path"], r["authorization"]) for r in origins.api.requests] == [
        ("GET", "/fetch_vms", f"Bearer {ACCESS}"), ("GET", "/v2/fetch_vms", f"Bearer {ACCESS}")]


@pytest.mark.parametrize("code", [307, 308])
def test_token_refresh_repeats_itself_on_a_307_or_308_within_the_origin(origins, code):
    origins.api.answer("/device_token/refresh", code, Location="/v2/device_token/refresh")
    origins.api.answer("/v2/device_token/refresh", 200, TOKENS)
    tokens, status = muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url(), SDK_TOKEN)
    assert (tokens, status) == (TOKENS, 200)
    first, second = origins.api.requests
    assert second["path"] == "/v2/device_token/refresh"
    for key in ("method", "authorization", "body"):
        assert second[key] == first[key]
    assert json.loads(second["body"]) == {"device_id": "gadget-abcdef", "sdk_token": SDK_TOKEN}


@pytest.mark.parametrize("code", [301, 302, 303])
def test_token_refresh_never_turns_into_a_get(origins, code):
    origins.api.answer("/device_token/refresh", code, Location="/v2/device_token/refresh")
    origins.api.answer("/v2/device_token/refresh", 200, TOKENS)
    assert muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url()) == (None, code)
    assert [r["path"] for r in origins.api.requests] == ["/device_token/refresh"]


def test_a_redirect_chain_stops_after_five_hops(origins):
    for hop in range(7):
        origins.api.answer(f"/hop{hop}", 302, Location=f"/hop{hop + 1}")
    origins.api.answer("/fetch_vms", 302, Location="/hop0")
    assert muse_api.fetch_vms_with_status(ACCESS, origins.api.url()) == ([], 302)
    assert [r["path"] for r in origins.api.requests] == ["/fetch_vms"] + [f"/hop{i}" for i in range(5)]


@pytest.mark.parametrize("operation", ["fetch", "refresh"])
def test_a_redirect_loop_sends_at_most_five_more_requests(origins, operation):
    path = "/fetch_vms" if operation == "fetch" else "/device_token/refresh"
    origins.api.answer(path, 307, Location="/a")
    origins.api.answer("/a", 307, Location="/b")
    origins.api.answer("/b", 307, Location="/a")
    if operation == "fetch":
        assert muse_api.fetch_vms_with_status(ACCESS, origins.api.url()) == ([], 307)
    else:
        assert muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url()) == (None, 307)
    assert [r["path"] for r in origins.api.requests] == [path, "/a", "/b", "/a", "/b", "/a"]


@pytest.mark.parametrize("code", REDIRECTS)
def test_a_redirect_urllib_cannot_parse_is_a_failure_to_retry(origins, code):
    origins.api.answer("/fetch_vms", code, Location="https://[::1/fetch_vms")
    origins.api.answer("/device_token/refresh", code, Location="https://[::1/device_token/refresh")
    assert muse_api.fetch_vms_with_status(ACCESS, origins.api.url()) == ([], code)
    assert muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url()) == (None, code)
    assert len(origins.api.requests) == 2


class ConnectProxy(socketserver.ThreadingTCPServer):
    """An HTTP CONNECT proxy on 127.0.0.1 that records each request's Proxy-Authorization."""

    daemon_threads = True
    allow_reuse_address = True

    def __init__(self) -> None:
        self.connects: list[tuple[str, str | None]] = []
        proxy = self

        class Handler(socketserver.StreamRequestHandler):
            def handle(self):
                head = self.rfile.readline().decode()
                headers = {}
                while (line := self.rfile.readline()) not in (b"\r\n", b"\n", b""):
                    name, _, value = line.decode().partition(":")
                    headers[name.strip().lower()] = value.strip()
                target = head.split()[1]
                proxy.connects.append((target, headers.get("proxy-authorization")))
                host, port = target.rsplit(":", 1)
                with socket.create_connection((host, int(port))) as upstream:
                    self.wfile.write(b"HTTP/1.1 200 Connection established\r\n\r\n")
                    self.wfile.flush()
                    sockets = [self.connection, upstream]
                    while True:
                        ready, _, _ = select.select(sockets, [], [], 5)
                        if not ready:
                            return
                        for sock in ready:
                            data = sock.recv(65536)
                            if not data:
                                return
                            (upstream if sock is self.connection else self.connection).sendall(data)

        super().__init__(("127.0.0.1", 0), Handler)
        self.port = self.server_address[1]
        threading.Thread(target=self.serve_forever, args=(0.05,), daemon=True).start()

    def close(self) -> None:
        self.shutdown()
        self.server_close()


@pytest.mark.parametrize("operation", ["fetch", "refresh"])
def test_a_redirect_never_hands_the_proxy_credential_to_the_api(origins, monkeypatch, operation):
    """The first request goes through an authenticated proxy; the redirect's target, the same
    origin spelt with a zero-padded port, is in no_proxy, so the follow-up goes direct."""
    proxy = ConnectProxy()
    try:
        monkeypatch.setenv("https_proxy", f"http://u:p@127.0.0.1:{proxy.port}")
        monkeypatch.setenv("no_proxy", f"127.0.0.1:0{origins.api.port}")
        path = "/fetch_vms" if operation == "fetch" else "/device_token/refresh"
        origins.api.answer(path, 307, Location=f"https://127.0.0.1:0{origins.api.port}/v2{path}")
        origins.api.answer("/v2" + path, 200, VMS if operation == "fetch" else TOKENS)
        if operation == "fetch":
            assert muse_api.fetch_vms_with_status(ACCESS, origins.api.url())[1] == 200
        else:
            assert muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url()) == (TOKENS, 200)
        assert proxy.connects == [(f"127.0.0.1:{origins.api.port}", "Basic dTpw")]
        assert [r["path"] for r in origins.api.requests] == [path, "/v2" + path]
        assert [r["proxy_authorization"] for r in origins.api.requests] == [None, None]
    finally:
        proxy.close()


def test_api_requests_use_the_filtered_tls_context(origins, tls_pair):
    origins.api.answer("/fetch_vms", 200, VMS)
    origins.api.answer("/device_token/refresh", 200, TOKENS)
    assert muse_api.fetch_vms_with_status(ACCESS, origins.api.url())[1] == 200
    assert muse_api.refresh_device_token(REFRESH, "gadget-abcdef", origins.api.url())[1] == 200
    # The servers' CA is only in the test's context, so these succeeded through it.
    assert [r["path"] for r in origins.api.requests] == ["/fetch_vms", "/device_token/refresh"]


# --- The service keeps its pairing ----------------------------------------------

@pytest.mark.parametrize("fetch", ["redirected", "rejected"])
@pytest.mark.parametrize("code", [301, 302, 307])
def test_a_redirect_to_another_origin_never_unpairs_the_device(origins, tmp_path, monkeypatch, code, fetch):
    """A redirected VM lookup or refresh is a transient failure: pairing.json stays.

    "rejected": the API itself turns the access token down (401), so the
    service forces a refresh, which the API redirects to an origin that would
    answer 401 to anything.
    """
    monkeypatch.setenv(config.STATE_DIR_ENV, str(tmp_path))
    monkeypatch.setenv(config.CUSTOM_SERVER_HOSTS_ENV, "1")
    pairing = {"access_token": ACCESS, "refresh_token": REFRESH, "api_url_v2": origins.api.url(),
               "node_id": "gadget-abcdef",
               "access_token_saved_at": 0 if fetch == "redirected" else int(time.time())}
    config.save_json(config.PAIRING_FILE, pairing)
    saved = (tmp_path / config.PAIRING_FILE).read_bytes()
    if fetch == "redirected":
        origins.api.answer("/fetch_vms", code, Location=origins.other.url() + "/fetch_vms")
    else:
        origins.api.answer("/fetch_vms", 401)
    origins.api.answer("/device_token/refresh", code, Location=origins.other.url() + "/device_token/refresh")
    delays = []

    async def scenario():
        service = Service(identity=Identity("02:00:00:00:00:01"), executor=Executor(Account.current()))

        async def sleep(delay):
            delays.append(delay)
            service.stop()

        monkeypatch.setattr(service, "_sleep", sleep)
        await asyncio.wait_for(service.run(), 10)

    asyncio.run(scenario())
    assert origins.other.requests == []
    assert (tmp_path / config.PAIRING_FILE).read_bytes() == saved
    if fetch == "redirected":   # the due refresh fails, so the saved token is tried
        assert [r["path"] for r in origins.api.requests] == ["/device_token/refresh", "/fetch_vms"]
    else:
        assert [r["path"] for r in origins.api.requests] == ["/fetch_vms", "/device_token/refresh"]
        assert delays == [TOKEN_RETRY_S]


# --- The Noise upgrade -----------------------------------------------------------

class WsOrigin:
    """A WSS server that records each upgrade request and answers ``answer(path)``: a status
    and headers."""

    def __init__(self, answer) -> None:
        self.requests: list[dict] = []
        self._answer = answer

    async def start(self, context: ssl.SSLContext) -> None:
        from websockets.asyncio.server import serve

        def process_request(connection, request):
            self.requests.append({"path": request.path, "host": request.headers.get("Host"),
                                  "authorization": request.headers.get("Authorization")})
            status, headers = self._answer(request.path)
            response = connection.respond(status, "")
            for name, value in headers.items():
                response.headers[name] = value
            return response

        async def handler(connection):
            await connection.close()

        self.server = await serve(handler, "127.0.0.1", 0, ssl=context, process_request=process_request)
        self.port = self.server.sockets[0].getsockname()[1]

    async def close(self) -> None:
        self.server.close()
        await self.server.wait_closed()


def upgrade(tls_pair, monkeypatch, answer_api, answer_other=lambda path: (401, {})):
    """Run one LinkSession against a redirecting API origin; return its result and both servers."""
    monkeypatch.setattr(tls, "client_context", lambda: tls_pair.client)
    monkeypatch.setenv("no_proxy", "*")     # websockets also reads wss_proxy and socks_proxy

    async def scenario():
        api, other = WsOrigin(None), WsOrigin(answer_other)
        await other.start(tls_pair.server)
        api._answer = lambda path: answer_api(path, api.port, other.port)
        await api.start(tls_pair.server)
        session = LinkSession(
            noise_host=f"127.0.0.1:{api.port}", vm_id="vm-1", vm_auth_token="vm-token",
            device=DeviceDescription("gadget-abcdef", "Test", "0", {}),
            run_command=lambda *args: {"ok": False, "error": "unused"},
        )
        try:
            try:
                result = await asyncio.wait_for(session.run(asyncio.Event()), 10)
            except Exception as exc:    # noqa: BLE001 - the test inspects it
                result = exc
            return result, api, other
        finally:
            await api.close()
            await other.close()

    return asyncio.run(scenario())


@pytest.mark.parametrize("kind", ["host", "port", "host and port", "ws", "https"])
@pytest.mark.parametrize("code", REDIRECTS)
def test_the_noise_upgrade_sends_nothing_to_another_origin(tls_pair, monkeypatch, caplog, code, kind):
    from websockets.exceptions import InvalidStatus

    def answer_api(path, api_port, other_port):
        scheme = {"ws": "ws", "https": "https"}.get(kind, "wss")
        host = "localhost" if kind in ("host", "host and port") else "127.0.0.1"
        port = api_port if kind == "host" else other_port   # "host": the same server, under another name
        return code, {"Location": f"{scheme}://{host}:{port}/v1/noise?vm_id=vm-1&state=marker"}

    result, api, other = upgrade(tls_pair, monkeypatch, answer_api)
    assert isinstance(result, InvalidStatus) and result.response.status_code == code
    assert "marker" not in caplog.text + str(result)    # the target isn't logged
    assert other.requests == []
    assert [(r["path"], r["host"], r["authorization"]) for r in api.requests] == [
        ("/v1/noise?vm_id=vm-1", f"127.0.0.1:{api.port}", "Bearer vm-token")]


def test_the_noise_upgrade_follows_at_most_five_redirects(tls_pair, monkeypatch):
    from websockets.exceptions import InvalidStatus

    def answer_api(path, api_port, other_port):
        return 302, {"Location": "/v2/noise" if path.startswith("/v1/") else "/v1/noise"}

    result, api, other = upgrade(tls_pair, monkeypatch, answer_api)
    assert isinstance(result, InvalidStatus) and result.response.status_code == 302
    assert len(api.requests) == 6


def test_the_noise_upgrade_follows_a_redirect_within_the_origin(tls_pair, monkeypatch):
    def answer_api(path, api_port, other_port):
        if path.startswith("/v1/"):
            return 307, {"Location": "/v2/noise?vm_id=vm-1"}
        return 401, {}

    result, api, other = upgrade(tls_pair, monkeypatch, answer_api)
    # The API origin's own 401 on the new path is a real rejection of the bearer.
    assert result is Outcome.AUTH_REJECTED
    assert [(r["path"], r["authorization"]) for r in api.requests] == [
        ("/v1/noise?vm_id=vm-1", "Bearer vm-token"), ("/v2/noise?vm_id=vm-1", "Bearer vm-token")]
    assert other.requests == []


class _Lines(logging.Handler):
    def __init__(self) -> None:
        super().__init__(logging.DEBUG)
        self.lines: list[str] = []

    def emit(self, record: logging.LogRecord) -> None:
        if not record.name.startswith("websockets.server"):   # the test's own server
            self.lines.append(f"{record.name}: {record.getMessage()}")


def test_the_noise_upgrade_never_logs_the_bearer(tls_pair, monkeypatch):
    # `musegadget -v`, or a gadget's own logging.basicConfig(level=DEBUG), turns DEBUG on
    # everywhere, where websockets would log each upgrade header, Authorization included.
    lines = _Lines()
    loggers = [logging.getLogger(name) for name in ("", "websockets", "websockets.client")]
    levels = [logger.level for logger in loggers]
    for logger in loggers:
        logger.setLevel(logging.DEBUG)
        logger.addHandler(lines)

    def answer_api(path, api_port, other_port):
        return (307, {"Location": "/v2/noise?vm_id=vm-1"}) if path.startswith("/v1/") else (401, {})

    try:
        result, api, other = upgrade(tls_pair, monkeypatch, answer_api)
    finally:
        for logger, level in zip(loggers, levels):
            logger.removeHandler(lines)
            logger.setLevel(level)
    assert result is Outcome.AUTH_REJECTED
    assert [r["authorization"] for r in api.requests] == ["Bearer vm-token"] * 2
    assert [line for line in lines.lines if "vm-token" in line] == []


def test_websocket_info_lines_keep_their_connection(caplog):
    # websockets wraps the logger it is given and attaches its connection to
    # each record; the quiet logger passes that on with INFO and above.
    from musegadget.link_client import _WEBSOCKET_LOGGER

    connection = object()
    caplog.set_level(logging.DEBUG)
    wrapped = logging.LoggerAdapter(_WEBSOCKET_LOGGER, {"websocket": connection})
    wrapped.debug("> Authorization: Bearer vm-token")
    wrapped.info("connection closed")
    assert [(r.getMessage(), r.websocket) for r in caplog.records] == [("connection closed", connection)]
