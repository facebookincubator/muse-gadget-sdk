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

"""Client for the Muse device API: leased VM lookup and wake."""

from __future__ import annotations

import http.client
import ipaddress
import json
import logging
import platform
import re
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import timezone
from email.utils import parsedate_to_datetime
from pathlib import Path
from typing import NamedTuple

from musegadget import __version__, server_hosts, tls

log = logging.getLogger(__name__)

API_BASE = "https://api.muse.ai"
FETCH_PATH = "/fetch_vms"
REFRESH_PATH = "/device_token/refresh"
WAKE_PATH = "/vm/wake"
FETCH_TIMEOUT_S = 15   # the VM lookup's socket timeout (callers may bound the whole lookup by it)
WAKE_TIMEOUT_S = 10
RETRY_AFTER_MAX_S = 86400        # the longest Retry-After taken (retry_after_s())
CLOCK_SET_AFTER_S = 1704067200   # 2024-01-01: a clock earlier than this isn't set
MAX_REDIRECTS = 5      # followed within the origin, as on the ESP32
# refresh_device_token()'s status when the request went but no answer it could use came back (a timeout or a cut
# connection while waiting, or a 200 it couldn't read): the API may have rotated the pair. None is for a request
# that never reached it whole.
NO_ANSWER = 0
_DEFAULT_PORTS = {"http": 80, "ws": 80, "https": 443, "wss": 443}


def api_root(api_url_v2: str = "") -> str:
    """The URL that API paths are appended to: ``api_url_v2``, or the Muse API.

    ``api_url`` is ignored. Only older firmware reads it, adding ``/hatch``.
    A base this client doesn't allow (``server_hosts``) gives the Muse API.
    """
    if not server_hosts.api_allowed(api_url_v2):
        log.warning("saved Muse API server not allowed; using the default")
        api_url_v2 = ""
    return (api_url_v2 or API_BASE).rstrip("/")


# A URL's host and port as written: an IPv6 literal in brackets, or a name with
# no brackets, colons or user name; then an optional port.
_NETLOC = re.compile(r"(?:\[([^\[\]@]*)\]|([^\[\]:@]+))(?::[0-9]*)?")


def _origin(url: str) -> tuple[str, str, int] | None:
    """``url``'s scheme, host and port, normalized, or None if it has no origin.

    The host is read from the URL itself, not from ``urlsplit``'s ``hostname``:
    Pythons before the bracketed-host check take ``api.muse.ai`` as the host
    of ``https://[api.muse.ai].evil.example``. Brackets hold only an IPv6
    address. A URL with a user name, or without a host, has no origin.
    """
    try:
        parts = urllib.parse.urlsplit(url)
        port = parts.port
    except ValueError:
        return None
    scheme = parts.scheme.lower()
    m = _NETLOC.fullmatch(parts.netloc)
    if scheme not in _DEFAULT_PORTS or not m:
        return None
    if m.group(1) is not None:
        try:
            host = ipaddress.IPv6Address(m.group(1)).compressed
        except ValueError:
            return None
    else:
        host = m.group(2).lower()
    return scheme, host, port if port is not None else _DEFAULT_PORTS[scheme]


def same_origin(url: str, target: str) -> bool:
    """True when ``target`` has ``url``'s scheme, host and port.

    Every request that carries a token follows a redirect only this far, as
    the ESP32 does (``vm_api.c``): never to another host or port, nor from
    https to http.
    """
    here = _origin(url)
    return here is not None and here == _origin(target)


class _RedirectWithinOrigin(urllib.request.HTTPRedirectHandler):
    """Repeats a request at a redirect's target only within its origin.

    A GET follows any redirect there, and a POST only a 307 or 308, which
    repeat it with its body, for at most five redirects in all. Any other
    redirect, or one urllib can't parse, ends as an ``HTTPError`` with its
    3xx status before anything goes to the target: a failure worth retrying,
    never a rejected token.
    """

    def http_error_302(self, req, fp, code, msg, headers):
        # urllib parses Location before redirect_request sees it. A ValueError
        # there, or while following, is a redirect not followed, not a crash.
        try:
            return super().http_error_302(req, fp, code, msg, headers)
        except ValueError as exc:
            log.warning("HTTP %d: couldn't follow the redirect: %s", code, type(exc).__name__)
            return None

    http_error_301 = http_error_303 = http_error_307 = http_error_308 = http_error_302

    def redirect_request(self, req, fp, code, msg, headers, newurl):
        method = req.get_method()
        followed = getattr(req, "redirects_followed", 0)
        if not same_origin(req.full_url, newurl):
            log.warning("HTTP %d: not following a redirect to another origin", code)
            return None
        if method != "GET" and code not in (307, 308):
            log.warning("HTTP %d: not following a redirect of a %s", code, method)
            return None
        if followed >= MAX_REDIRECTS:
            log.warning("HTTP %d: not following more than %d redirects", code, MAX_REDIRECTS)
            return None
        # A proxy's credential belongs to the proxy: the proxy handler adds it
        # again if the new request goes through one.
        headers = {k: v for k, v in req.headers.items() if k.lower() != "proxy-authorization"}
        new = urllib.request.Request(newurl, data=req.data, headers=headers, method=method,
                                     origin_req_host=req.origin_req_host, unverifiable=True)
        new.redirects_followed = followed + 1
        return new


_opener: urllib.request.OpenerDirector | None = None
_opener_lock = threading.Lock()


def _open(req: urllib.request.Request, timeout: float):
    """Send ``req`` through the one opener every API request uses: the pinned
    TLS context (``tls.server_context()``), and redirects only within the
    origin. It reads the proxy settings once, when it is built."""
    global _opener
    with _opener_lock:
        if _opener is None:
            _opener = urllib.request.build_opener(
                urllib.request.HTTPSHandler(context=tls.server_context()), _RedirectWithinOrigin())
    return _opener.open(req, timeout=timeout)


def user_agent() -> str:
    details = []
    try:
        model = Path("/proc/device-tree/model").read_text(errors="replace")
        model = model.replace("\x00", "").strip()
        if model:
            details.append(model)
    except OSError:
        pass
    details.append(f"{platform.system()} {platform.machine()}".strip())
    return (
        f"musegadget/{__version__} ({'; '.join(d for d in details if d)}) "
        f"Python/{platform.python_version()}"
    )


_VM_LABEL = re.compile(r"[A-Za-z0-9-]+")


def vm_session_id(vm: dict) -> str:
    """The VM id a session names for this fetch_vms entry: its vm_id, else the first host label of its vm_url
    (wss://<id>.<domain>/: letters, digits and dashes only), as the ESP32 derives it (esp32/main/vm_connect.h). A
    VM's name is never an id. "": none to take, so no session can name it."""
    vm_id = vm.get("vm_id")
    if isinstance(vm_id, str) and vm_id:
        return vm_id
    url = vm.get("vm_url")
    if not isinstance(url, str) or "://" not in url:
        return ""
    host = url.split("://", 1)[1]
    label, dot, _ = host.partition(".")
    return label if dot and _VM_LABEL.fullmatch(label) else ""


def fetch_vms_with_status(
    access_token: str, root: str = api_root()
) -> tuple[list[dict], int | None]:
    """Leased VMs for the device token, plus the HTTP status if one arrived.

    Returns ``(vms, status)``; ``status`` is ``None`` when no HTTP response
    was obtained. A 401 means the device token was rejected, which a retry
    won't fix; a ``None`` status is a transport failure worth retrying.
    """
    req = urllib.request.Request(root + FETCH_PATH, method="GET")
    req.add_header("Authorization", f"Bearer {access_token}")
    req.add_header("X-API-Version", "1.0.0")
    req.add_header("User-Agent", user_agent())
    try:
        with _open(req, FETCH_TIMEOUT_S) as resp:
            status = resp.getcode()
            data = json.loads(resp.read())
    except urllib.error.HTTPError as exc:
        log.error("VM fetch failed: HTTP %d", exc.code)
        return [], exc.code
    except (urllib.error.URLError, http.client.HTTPException, json.JSONDecodeError, UnicodeError, OSError) as exc:
        log.error("VM fetch failed: %s", exc)
        return [], None

    if not isinstance(data, dict):
        log.error("VM fetch: unexpected response type %s", type(data).__name__)
        return [], status
    if data.get("error_title") or data.get("backend_error_code"):
        log.error("VM fetch error: %s %s",
                  data.get("error_title") or "", data.get("backend_error_code") or "")
        return [], status
    vm_list = data.get("vm_list")
    if not isinstance(vm_list, list):
        log.error("VM fetch: missing vm_list")
        return [], status

    vms = []
    for entry in vm_list:
        if not isinstance(entry, dict):
            continue
        vm_url = entry.get("vm_ws_url") or entry.get("vm_url")
        vm_token = entry.get("vm_auth_token")
        if vm_url and vm_token:
            vms.append({
                "vm_url": vm_url,
                "vm_auth_token": vm_token,
                "vm_name": entry.get("vm_name", ""),
                "vm_id": entry.get("vm_id", ""),
                "is_default": bool(entry.get("default", False)),
            })
    log.info("VM fetch: %d VMs", len(vms))
    return vms, status


def _http_date_s(value: str) -> float:
    """An HTTP-date as a Unix time. One without a zone (the obsolete asctime form) is GMT, as RFC 9110 has it."""
    at = parsedate_to_datetime(value)
    return (at.replace(tzinfo=timezone.utc) if at.tzinfo is None else at).timestamp()


def retry_after_s(value: str | None, date: str | None = None, now: float | None = None) -> float | None:
    """A Retry-After header in either form, as seconds from now (capped at a day).

    Delta-seconds, or an HTTP-date counted from the response's own ``date``
    header when it has one, else from ``now`` (this clock). ``None`` for no
    header or anything else; 0 for a time already passed.
    """
    value = (value or "").strip()
    if not value:
        return None
    if value.isascii() and value.isdigit():
        digits = value.lstrip("0") or "0"   # never more than a few digits through int(): a huge one could raise
        return float(RETRY_AFTER_MAX_S if len(digits) > 6 else min(int(digits), RETRY_AFTER_MAX_S))
    try:
        at = _http_date_s(value)
    except (TypeError, ValueError, IndexError, OverflowError):
        return None
    base = None
    if date:
        try:
            base = _http_date_s(date)
        except (TypeError, ValueError, IndexError, OverflowError):
            base = None
    if base is None:
        base = time.time() if now is None else now
        if base < CLOCK_SET_AFTER_S:
            return None   # this clock isn't set (a board without a clock, before its first sync): nothing to count from
    return float(min(max(at - base, 0.0), RETRY_AFTER_MAX_S))


class WakeAnswer(NamedTuple):
    """What ``wake_vm`` heard: the HTTP status (``None``: no response) and, on a 429 or a 503, its Retry-After
    in seconds (``retry_after_s``; ``None`` without one)."""
    status: int | None
    retry_after: float | None = None


def wake_vm(access_token: str, vm_id: str, root: str = api_root()) -> WakeAnswer:
    """Ask the Muse API to start a suspended VM, as the Muse app does before it connects.

    Returns the HTTP status (``None`` when no response arrived; 200 also
    answers for a VM that is already up) and, on a 429 or a 503, its Retry-After. Never
    raises. No answer says anything about the device token: only
    ``fetch_vms`` decides whether it still works.
    """
    req = urllib.request.Request(
        root + WAKE_PATH,
        data=json.dumps({"vm_id": vm_id}).encode(),
        method="POST",
    )
    req.add_header("Authorization", f"Bearer {access_token}")
    req.add_header("X-API-Version", "1.0.0")
    req.add_header("Content-Type", "application/json")
    req.add_header("User-Agent", user_agent())
    try:
        with _open(req, WAKE_TIMEOUT_S) as resp:
            return WakeAnswer(resp.getcode())
    except urllib.error.HTTPError as exc:
        if exc.code not in (429, 503):
            return WakeAnswer(exc.code)
        headers = exc.headers if exc.headers is not None else {}
        return WakeAnswer(exc.code, retry_after_s(headers.get("Retry-After"), headers.get("Date")))
    except (urllib.error.URLError, http.client.HTTPException, OSError) as exc:
        log.warning("VM wake failed: %s", exc)
        return WakeAnswer(None)


def _post_refresh(
    auth_header: str, device_id: str, root: str, sdk_token: str | None,
) -> dict | None:
    body = {"device_id": device_id}
    if sdk_token:
        body["sdk_token"] = sdk_token
    req = urllib.request.Request(
        root + REFRESH_PATH,
        data=json.dumps(body).encode(),
        method="POST",
    )
    req.add_header("Authorization", auth_header)
    req.add_header("Content-Type", "application/json")
    req.add_header("User-Agent", user_agent())
    with _open(req, 15) as resp:
        data = json.loads(resp.read())
    if isinstance(data, dict) and isinstance(data.get("payload"), dict):
        data = data["payload"]
    if isinstance(data, dict) and data.get("access_token") and data.get("refresh_token"):
        return data
    log.warning("token refresh response missing tokens")
    return None


def may_have_rotated(status: int | None) -> bool:
    """Whether a refresh that ended with ``status`` and no tokens may still have rotated the pair on the server, so
    its refresh token may now be one behind (the server takes one behind, never two). A request that never reached
    the API whole (None), a redirect not followed, a 4xx and a 503 (the API says it didn't use the token) can't have;
    a missing or unreadable answer (NO_ANSWER) and any other 5xx (a gateway's timeout, a failure after the rotation)
    can."""
    if status is None or 300 <= status < 500 or status == 503:
        return False
    return status == NO_ANSWER or status >= 500


def refresh_device_token(
    refresh_token: str, device_id: str, root: str = api_root(),
    sdk_token: str | None = None,
) -> tuple[dict | None, int | None]:
    """Rotate the device token pair with the refresh token.

    Returns ``(tokens, status)``: ``tokens`` is None on failure, and
    ``status`` is the HTTP status that ended the attempt, None when the request
    never reached the API whole (connecting, the TLS handshake, a proxy, or
    sending failed), or NO_ANSWER when it went and no usable answer came back.
    A 401 means the refresh token was refused (``may_have_rotated()`` says
    whether the others may have used it). It makes one attempt: a request that
    may have reached the API is never sent again here, as each one the server
    takes rotates the pair.

    The access token is never presented, as on the ESP32: the server can
    accept it and answer 200 with replacement tokens that every endpoint then
    rejects, which would overwrite working credentials.
    """
    # Apps now hand over refresh tokens that already carry the hatch_refresh:
    # prefix; doubling it makes the server reject it. Same rule as the ESP32.
    raw_refresh = refresh_token.rsplit(":", 1)[-1]
    try:
        tokens = _post_refresh(f"Bearer hatch_refresh:{raw_refresh}", device_id, root, sdk_token)
    except urllib.error.HTTPError as exc:
        if exc.code == 401:
            log.warning("token refresh rejected: device must be paired again")
        else:
            log.warning("token refresh failed: HTTP %d", exc.code)
        return None, exc.code
    except urllib.error.URLError as exc:
        # urllib raises this only while it connects and sends: the API never had the whole request.
        log.warning("token refresh failed: %s", exc)
        return None, None
    except (http.client.HTTPException, json.JSONDecodeError, UnicodeError, OSError) as exc:
        # While waiting for the answer or reading it: the request went, and may have rotated the pair.
        log.warning("token refresh got no answer it could use: %s", type(exc).__name__)
        return None, NO_ANSWER
    return (tokens, 200) if tokens else (None, NO_ANSWER)
