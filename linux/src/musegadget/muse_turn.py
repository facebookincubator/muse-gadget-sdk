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

"""One request a gadget sends to Muse, followed through Muse's chat event stream.

Create a :class:`MuseTurn` before sending the request, feed it every event from
``LinkSession.subscribe_chat``, and acknowledge it with the ``send_chat`` or
``send_voice`` response. It returns typed events for this request only:

* :class:`AgentStatus` when Muse reports public progress on the request.
* :class:`Reply` each time one of Muse's answer messages changes.
* :class:`TaskFinished` when Muse reports the request's task terminal.

Events that arrive before the acknowledgement are held and returned by
:meth:`MuseTurn.acknowledge`. Events from other chats, other requests, and
earlier turns (see :class:`ReplayScope`) are dropped. :meth:`MuseTurn.complete`
says when Muse is done answering.
"""

from __future__ import annotations

from collections import deque
from dataclasses import dataclass, replace
import re
import time
from types import MappingProxyType
from typing import Iterable, Mapping, Optional, Union


REPLY_QUIET_S = 3.0
"""Silence after which a turn without a terminal task status counts as answered."""
DETAIL_REPLY_QUIET_S = 30.0
"""Silence after which an unanswered follow-up stops holding the turn open."""
EMPTY_REPLY_GRACE_S = 1.0
"""Wait after a terminal task with blank replies, for reordered text to arrive."""

_ACTIVITY_CODES = frozenset(("working", "responding", "idle", "online", "thinking", "researching",
                             "planning", "listening", "speaking", "processing", "generating", "executing"))
_TERMINAL_TASK_STATUSES = frozenset(("completed", "failed", "errored", "cancelled", "canceled"))
_STATUS_EVENTS = ("agent.status", "task.status")
_MESSAGE_EVENTS = ("delta.message_start", "delta.text_append", "delta.message_done", "message.assistant")
_MAX_ID_BYTES = 512
_MAX_PENDING_EVENTS = 64
_MAX_TEXT_BYTES = 64 * 1024
_MAX_MESSAGES = 32
_MAX_OBSERVED_IDS = 256
_MAX_IGNORED_MESSAGES = 256
# C0 and C1 controls except tab and newline, so reply text cannot drive a terminal,
# and lone surrogates, which a surrogateescape stream would write as raw bytes.
_CONTROL_CHARACTERS = re.compile("[\x00-\x08\x0b-\x1f\x7f-\x9f\ud800-\udfff]")


def _strip_controls(text: str) -> str:
    return _CONTROL_CHARACTERS.sub("", text)


@dataclass(frozen=True)
class AgentStatus:
    """Muse's public status for this request; either field is None when absent.

    ``activity_text`` has its control characters removed, except tab and newline.
    """

    activity_code: Optional[str]
    activity_text: Optional[str]


@dataclass(frozen=True)
class Reply:
    """One assistant message answering the request, as it stands after the latest event.

    ``text`` is the best current text: the streamed deltas, replaced by Muse's final
    text when it sends one. ``streamed`` is the deltas alone, in arrival order.
    ``bound`` is True once the message is proven to answer this request (it arrived
    on the gadget's own chat, or its parent chain reaches the request) rather than
    merely carrying no parent on a shared chat. Both texts have their control
    characters removed, except tab and newline.
    """

    message_id: str
    text: str = ""
    streamed: str = ""
    done: bool = False
    bound: bool = False


@dataclass(frozen=True)
class TaskFinished:
    """Muse reported the request's task terminal."""


TurnEvent = Union[AgentStatus, Reply, TaskFinished]


def _final_text(payload: dict, message_id: str) -> Optional[str]:
    """A finished message's public text, or None when the event doesn't say.

    An empty ``display_text`` or transcript (a transcript string, or the message's own row with no reply text) is
    Muse emptying the message's public view on purpose: "", never other text in its place. Without ``display_text``,
    the transcript; ``content`` only when the transcript has no row for the message.
    """
    display = payload.get("display_text")
    if isinstance(display, str):
        return display
    text = _own_transcript_text(payload.get("transcript"), message_id)
    if text is not None:
        return text
    content = payload.get("content")
    return content if isinstance(content, str) and content else None


def _update_reply(reply: Reply, name: str, payload: dict) -> Reply:
    text, streamed, done = reply.text, reply.streamed, reply.done
    if name == "delta.text_append" and payload.get("text") and not done:
        if isinstance(payload["text"], str):
            delta = _strip_controls(payload["text"])
            text += delta
            streamed += delta
    # Once a reply is done, only its row (message.assistant, upserted by id) changes it: a live done event after
    # that is a stale copy, so it neither restores text a row emptied nor empties text a row gave. A row not ready
    # yet says nothing final: it can show a draft of a reply under way, never empty one or change one that's done.
    if name == "message.assistant" or (name == "delta.message_done" and not done):
        ready = name == "delta.message_done" or payload.get("display_text_ready") is not False
        completed_text = _final_text(payload, reply.message_id)
        if completed_text is not None and (ready or (completed_text and not done)):
            text = _strip_controls(completed_text)
        if ready:
            done = True
    reply = Reply(reply.message_id, text, streamed, done, reply.bound)
    if (len(text.encode("utf-8")) > _MAX_TEXT_BYTES
            or len(streamed.encode("utf-8")) > _MAX_TEXT_BYTES):
        raise ValueError("Muse returned more than 64 KiB of reply text")
    return reply


class ReplayScope:
    """Chat IDs retired by earlier turns on one connection, bounded to ``limit`` entries.

    Share one scope across the turns of a gadget that owns its chat: events carrying
    a retired ID are replays and never reach a later turn.
    """

    def __init__(self, limit: int = 2048):
        self.limit = limit
        self.ids: set[tuple[str, str]] = set()
        self.order: deque[tuple[str, str]] = deque()

    @staticmethod
    def event_ids(event: dict, *, include_parents: bool = True) -> set[tuple[str, str]]:
        payload = event.get("payload")
        if not isinstance(payload, dict):
            return set()
        result = set()
        keys = ("message_id", "id", "task_id")
        if include_parents:
            keys += ("reply_to_message_id", "parent_message_id")
        values = [(key, payload.get(key)) for key in keys] + [("message_id", event.get("message_id"))]
        for key, value in values:
            if isinstance(value, str) and value:
                if len(value) > _MAX_ID_BYTES:
                    raise ValueError("Muse returned an oversized chat identifier")
                # A message is one id whichever form names it (the canonical rows' "assistant-msg-" prefix or not).
                result.add(("task", value) if key == "task_id" else ("message", _bare_message_id(value) or value))
        return result

    def retire(self, ids: Iterable[tuple[str, str]]) -> None:
        for identifier in ids:
            if identifier not in self.ids:
                self.ids.add(identifier)
                self.order.append(identifier)
        while len(self.order) > self.limit:
            self.ids.discard(self.order.popleft())

    def retire_request(self, response: dict) -> None:
        """Retire the user message of a request no turn will follow, such as a stop request."""
        self.retire(("message", value) for value in _acknowledged_message_ids(response))

    def observe_idle(self, event: dict, session_id: Optional[str]) -> None:
        """Retire the IDs of an event seen on ``session_id`` while no turn was open."""
        payload = event.get("payload")
        if (event.get("type") == "event" and isinstance(payload, dict) and session_id
                and (payload.get("session_id") or event.get("session_id")) == session_id
                and event.get("event") in _STATUS_EVENTS + _MESSAGE_EVENTS):
            self.retire(self.event_ids(event))


def _acknowledged_message_ids(response: dict) -> set[str]:
    result = response.get("result", response)
    if not isinstance(result, dict):
        raise ValueError("Muse returned an invalid chat acknowledgement")
    user_ids = {result[k] for k in ("message_id", "reply_to_message_id")
                if isinstance(result.get(k), str) and result[k]}
    if not user_ids:
        raise ValueError("Muse chat acknowledgement omitted the user message ID")
    return user_ids


_CANONICAL_ROW_PREFIX = "assistant-msg-"   # how Muse's canonical transcript rows name the message they hold


def _bare_message_id(message_id) -> Optional[str]:
    """The id a message is known by, whichever form names it: without the canonical rows' prefix, which an event's own
    id may carry too. None if it isn't one (the prefix alone names no message)."""
    if not isinstance(message_id, str) or not message_id:
        return None
    if message_id.startswith(_CANONICAL_ROW_PREFIX):
        return message_id[len(_CANONICAL_ROW_PREFIX):] or None
    return message_id


def _reply_texts(content) -> list:
    """A row's reply text: its non-empty text blocks, never commentary (a hidden aside isn't shown)."""
    if not isinstance(content, list):
        return []
    return [item["text"] for item in content
            if isinstance(item, dict) and item.get("type") == "text" and isinstance(item.get("text"), str)
            and item["text"]
            and not (isinstance(item.get("recipient"), str) and item["recipient"].strip().lower() == "commentary")]


def _assistant_rows(value) -> list:
    messages = value.get("messages", []) if isinstance(value, dict) else []
    if not isinstance(messages, list):
        return []
    return [message for message in messages if isinstance(message, dict) and message.get("role") == "assistant"]


def _own_transcript_text(value, message_id: str) -> Optional[str]:
    """The transcript's text for ``message_id``: a transcript string as it is, else its own row's reply text ("" for a
    row with none); None when there's no row of the message it can read (rows without an id never are)."""
    if isinstance(value, str):
        return value
    wanted = _bare_message_id(message_id)
    own = [message for message in _assistant_rows(value)
           if wanted is not None and _bare_message_id(message.get("id")) == wanted]
    if not own or not isinstance(own[-1].get("content"), list):
        return None
    return "\n".join(_reply_texts(own[-1]["content"]))


def transcript_text(value, message_id: Optional[str] = None) -> str:
    """Read only assistant reply text from Muse's structured transcript.

    With ``message_id``, only that message's own row counts (rows without an id never do), even one with no reply
    text, so another message's text is never read in its place; without, the last assistant row with reply text."""
    if isinstance(value, str):
        return value
    if message_id is not None:
        return _own_transcript_text(value, message_id) or ""
    replies = [texts for texts in (_reply_texts(message.get("content")) for message in _assistant_rows(value))
               if texts]
    return "\n".join(replies[-1]) if replies else ""


class MuseTurn:
    """Muse's work on one request, bound to the request's acknowledged user message.

    ``session_id`` is the chat the request goes to; None learns it from the
    acknowledgement. ``owns_chat`` means the gadget owns that chat, so every event on
    it belongs to the current turn, and the acknowledgement must confirm the chat as
    a thread; ``replay_scope`` then filters replays of earlier turns. Assistant
    messages without a parent that first appear before ``ignore_parentless_until``
    (a ``time.monotonic()`` value) are ignored, for example answers to a stop request.

    Raises ValueError when Muse's events exceed this turn's size bounds.

    Read-only state:

    * ``acknowledged``: the request's user message is known, so events bind as they arrive.
    * ``busy``: Muse reports work in progress on the request.
    * ``task_finished``: Muse reported the request's task terminal, and no other task of it runs.
    * ``activity_code``: Muse's latest agent activity code, or ``"other"`` for an unknown code.
    * ``last_activity``: the ``time.monotonic()`` of the last event that changed this turn.
    """

    def __init__(self, session_id: Optional[str] = None, *, owns_chat: bool = False,
                 replay_scope: Optional[ReplayScope] = None, ignore_parentless_until: float = 0.0):
        self.session_id = session_id
        self.owns_chat = owns_chat
        self.acknowledged = False
        self.busy = False
        self.task_finished = False
        self.activity_code: Optional[str] = None
        self.last_activity = time.monotonic()
        self._replay_scope = replay_scope
        self._ignore_parentless_until = ignore_parentless_until
        self._user_ids: set[str] = set()
        self._replies: dict[str, Reply] = {}
        self._pending: list[dict] = []
        self._pending_text_bytes = 0
        self._observed_ids: set[tuple[str, str]] = set()
        self._running_task_ids: set[str] = set()
        self._unanswered_follow_up_ids: set[str] = set()
        self._follow_up_task_ids: set[str] = set()
        self._ignored_messages: dict[str, None] = {}
        self._reply_keys: dict[str, str] = {}   # each reply's message, whichever form names it -> its key in _replies
        self._reply_parents: dict[str, str] = {}   # a reply taken as an answer to another reply -> that reply's key

    @property
    def replies(self) -> Mapping[str, Reply]:
        """Every assistant message bound to the request, by message ID, in arrival order."""
        return MappingProxyType(self._replies)

    def acknowledge(self, response: dict, *, follow_up: bool = False) -> list[TurnEvent]:
        """Bind the turn to the user message in Muse's acknowledgement; returns the held events.

        With ``follow_up``, the acknowledged message joins the earlier ones, and the
        turn stays open until a reply to it is done, a task started after it finishes,
        or ``DETAIL_REPLY_QUIET_S`` passes quietly.
        """
        user_ids = _acknowledged_message_ids(response)
        if self.owns_chat and any(len(value) > _MAX_ID_BYTES for value in user_ids):
            raise ValueError("Muse returned an oversized chat identifier")
        result = response.get("result", response)
        if follow_up:
            self._user_ids = self._user_ids | user_ids
            self._unanswered_follow_up_ids |= user_ids
            self.task_finished = False
            self.last_activity = time.monotonic()
        else:
            self._user_ids = user_ids
        acknowledged_session = result.get("session_id")
        if self.owns_chat and (not self.session_id or acknowledged_session != self.session_id
                               or result.get("is_thread") is not True):
            raise ValueError("Muse did not acknowledge the gadget's dedicated side chat")
        if self.session_id is None and isinstance(acknowledged_session, str):
            self.session_id = acknowledged_session
        self.acknowledged = True
        held = []
        pending, self._pending = self._pending, []
        self._pending_text_bytes = 0
        for event in pending:
            held.extend(self.feed(event))
        return held

    def expect_follow_up(self) -> None:
        """Hold events until :meth:`acknowledge` binds one more user message to this request.

        Until then the turn is neither complete nor settled.
        """
        self.acknowledged = False

    def feed(self, event: dict) -> list[TurnEvent]:
        """Read one raw chat event; returns what it means for this request, often nothing."""
        if event.get("type") != "event":
            return []
        payload = event.get("payload")
        if not isinstance(payload, dict):
            return []
        event_session = payload.get("session_id") or event.get("session_id")
        if self.owns_chat:
            if not self.session_id or event_session != self.session_id:
                return []
            identifiers = ReplayScope.event_ids(event)
            if self._replay_scope is not None:
                own_ids = ReplayScope.event_ids(event, include_parents=False)
                if own_ids & self._replay_scope.ids:
                    return []
                parents = identifiers - own_ids
                authorized_parents = {("message", value) for value in self._user_ids}
                if self.acknowledged and (parents - authorized_parents) & self._replay_scope.ids:
                    return []
            self._observed_ids.update(identifiers)
            if len(self._observed_ids) > _MAX_OBSERVED_IDS:
                raise ValueError("Muse returned too many activity identifiers for one turn")
        if event_session and self.session_id and event_session != self.session_id:
            return []
        if not self.acknowledged:
            if len(self._pending) >= _MAX_PENDING_EVENTS:
                raise ValueError("too many chat events before Muse acknowledged the turn")
            self._pending_text_bytes += sum(len(payload[key].encode("utf-8", errors="surrogatepass")) for key in
                                            ("text", "display_text", "content", "transcript")
                                            if isinstance(payload.get(key), str))
            if self._pending_text_bytes > _MAX_TEXT_BYTES:
                raise ValueError("Muse returned more than 64 KiB of pending reply text")
            self._pending.append(event)
            return []
        scoped = bool(self.owns_chat and self.session_id and event_session == self.session_id)
        name = event.get("event")
        if name in _STATUS_EVENTS:
            return self._status(name, payload, scoped)
        if name in _MESSAGE_EVENTS:
            return self._message(name, event, payload, scoped)
        return []

    def abandon_reply(self, message_id: str) -> None:
        """Stop waiting for one reply, such as one the gadget cannot read: it counts as done."""
        key = self._reply_key(message_id) or message_id
        self._replies[key] = replace(self._replies[key], done=True)

    def _reply_key(self, message_id) -> Optional[str]:
        """The key in ``replies`` of the message ``message_id`` names, in either of its forms; None if none."""
        return self._reply_keys.get(_bare_message_id(message_id))

    def complete(self, now: float) -> bool:
        """Muse is done answering: every reply is done and Muse is idle, finished or quiet.

        Never true while an acknowledgement is outstanding.
        """
        return (self.acknowledged and not self.busy
                and (not self._unanswered_follow_up_ids or now - self.last_activity >= DETAIL_REPLY_QUIET_S)
                and all(reply.done for reply in self._replies.values())
                and (self.task_finished or now - self.last_activity >= REPLY_QUIET_S))

    def settled(self, now: float) -> bool:
        """Muse finished the task, every reply is done, and no late text arrived within the grace period.

        A settled turn whose replies hold nothing to present is an empty answer. Never true
        while an acknowledgement is outstanding.
        """
        return (self.acknowledged and self.task_finished and not self.busy and not self._unanswered_follow_up_ids
                and all(reply.done for reply in self._replies.values())
                and now - self.last_activity >= (EMPTY_REPLY_GRACE_S if self._replies else REPLY_QUIET_S))

    def retire(self) -> None:
        """Retire every ID this turn saw into its replay scope, once the turn is over."""
        if self.owns_chat and self._replay_scope is not None:
            self._replay_scope.retire(self._observed_ids)
            self._replay_scope.retire(("message", value) for value in self._user_ids)
            for event in self._pending:
                self._replay_scope.retire(ReplayScope.event_ids(event))

    def _status(self, name: str, payload: dict, scoped: bool) -> list[TurnEvent]:
        activity = payload.get("activity_code")
        status = payload.get("status")
        parent = payload.get("reply_to_message_id") or payload.get("parent_message_id")
        message_id = payload.get("message_id")
        reply = self._replies.get(self._reply_key(message_id))
        parent_reply = self._replies.get(self._reply_key(parent))
        parent_linked = parent in self._user_ids or (parent_reply is not None and parent_reply.bound)
        # Shared chats also carry statuses for other requests. Reject an explicit
        # foreign parent before it can change completion, activity or follow-ups.
        # Parentless statuses retain the existing compatibility behavior.
        if not scoped and parent and not parent_linked:
            return []
        explicitly_linked = parent_linked or (reply is not None and reply.bound)
        terminal = isinstance(status, str) and status in _TERMINAL_TASK_STATUSES
        was_finished = self.task_finished
        task_id = payload.get("task_id")
        if not isinstance(task_id, str):
            task_id = None
        if self.owns_chat and name == "task.status":
            if terminal and task_id not in self._running_task_ids and not explicitly_linked:
                return []
            if status == "running" and task_id:
                if self._unanswered_follow_up_ids and task_id not in self._running_task_ids:
                    self._follow_up_task_ids.add(task_id)
                self._running_task_ids.add(task_id)
            if terminal:
                self._running_task_ids.discard(task_id)
        if terminal and (parent in self._unanswered_follow_up_ids or task_id in self._follow_up_task_ids):
            self._unanswered_follow_up_ids.discard(parent)
            if task_id in self._follow_up_task_ids:
                self._unanswered_follow_up_ids.clear()
        if name == "task.status" and isinstance(status, str):
            self.task_finished = terminal and not (self.owns_chat and self._running_task_ids)
        if isinstance(activity, str):
            self.busy = activity not in ("", "online", "idle") and activity not in _TERMINAL_TASK_STATUSES
            if name == "agent.status":
                self.activity_code = activity if activity in _ACTIVITY_CODES else "other"
        elif isinstance(status, str):
            self.busy = status not in ("", "idle") and not terminal
        if self.owns_chat and self._running_task_ids:
            self.task_finished = False
            self.busy = True
        elif name == "task.status" and self.task_finished:
            self.busy = False
        self.last_activity = time.monotonic()
        if name == "agent.status" and (scoped or explicitly_linked) and not self.task_finished:
            text = payload.get("activity_text")
            return [AgentStatus(activity if isinstance(activity, str) else None,
                                _strip_controls(text) if isinstance(text, str) else None)]
        return [TaskFinished()] if self.task_finished and not was_finished else []

    def _message(self, name: str, event: dict, payload: dict, scoped: bool) -> list[TurnEvent]:
        message_id = payload.get("message_id") or event.get("message_id") or payload.get("id")
        # One identity per message: the live events' bare id and the canonical rows' "assistant-msg-" form are one
        # message, for finding, binding, finishing, ignoring and emptying it. The reply keeps the id first seen.
        identity = _bare_message_id(message_id)
        if identity is None or payload.get("role") == "user":
            return []
        parent = payload.get("reply_to_message_id") or payload.get("parent_message_id")
        key = self._reply_keys.get(identity, message_id)
        reply = self._replies.get(key)
        if _bare_message_id(parent) == identity:
            # A piece naming its own message as its parent continues a reply already taken (or any on the gadget's own
            # chat); otherwise it's skipped, and the message's later events decide whose it is.
            if reply is None and not scoped:
                return []
            parent = None
        parent_key = self._reply_key(parent)
        if parent and parent not in self._user_ids and parent_key is None:
            # Another request's: never the answer. One taken before (it named no request then) goes, with the replies
            # taken as answers to it, and so do their later events.
            if reply is not None:
                self._drop(key)
            self._ignore(identity)
            return []
        if reply is None:
            if identity in self._ignored_messages or (
                    not parent and time.monotonic() < self._ignore_parentless_until):
                self._ignore(identity)
                return []
            if len(self._replies) >= _MAX_MESSAGES:
                raise ValueError("Muse returned too many messages for one request")
            reply = Reply(message_id)
        bound = reply.bound or scoped
        if parent:
            parent_reply = self._replies.get(parent_key)
            bound = scoped or parent in self._user_ids or (parent_reply is not None and parent_reply.bound)
        self.last_activity = time.monotonic()
        reply = _update_reply(replace(reply, bound=bound), name, payload)
        self._replies[key] = reply
        self._reply_keys[identity] = key
        if parent in self._user_ids:
            self._reply_parents.pop(key, None)   # answers the request itself now, whatever it answered before
        elif parent_key is not None and parent_key != key:
            self._reply_parents[key] = parent_key
        if name == "delta.message_done" or (
                name == "message.assistant" and payload.get("display_text_ready") is not False):
            self._unanswered_follow_up_ids.discard(parent)
        return [reply]

    def _drop(self, key: str) -> None:
        """Drop the reply under ``key`` and every reply taken as an answer to it, and ignore their later events."""
        doomed, pending = set(), [key]
        while pending:   # the replies answering it, theirs too, each once (answers can name each other)
            current = pending.pop()
            if current not in doomed:
                doomed.add(current)
                pending.extend(child for child, parent in self._reply_parents.items() if parent == current)
        for current in doomed:
            self._reply_parents.pop(current, None)
            reply = self._replies.pop(current, None)
            identity = _bare_message_id(reply.message_id) if reply is not None else None
            if identity is not None:
                self._reply_keys.pop(identity, None)
                self._ignore(identity)

    def _ignore(self, message_id: str) -> None:
        """Drop every later event of the message ``message_id`` (its bare id), even one that names no parent."""
        self._ignored_messages.pop(message_id, None)
        self._ignored_messages[message_id] = None
        if len(self._ignored_messages) > _MAX_IGNORED_MESSAGES:
            del self._ignored_messages[next(iter(self._ignored_messages))]
