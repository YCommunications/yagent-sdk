# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""LLM via the bridge — the y-news side of MCP sampling.

y-news runs **no LLM client and no worker of its own**. Every model need —
significance classification, English translation, multi-source summaries — is a
``sampling/createMessage`` request served over the existing bridge↔ynews MCP
connection: the server borrows its client's model (the MCP spec's exact purpose
for server→client sampling). The llm_bridge stays the single owner of the model
and applies one global concurrency policy.

This module is that side's whole implementation:

* :class:`Sampler` — the one-method seam. Production is :class:`SessionSampler`
  (wraps a live :class:`mcp.server.session.ServerSession` and its
  ``create_message``); tests inject a fake. When no bridge is connected the
  sampler is simply *unavailable* and the pipeline degrades to pre-score-only —
  identical, by design, to the "LLM down" fallback.
* :class:`SamplingDispatcher` — a bounded asyncio queue with **one in-flight
  sampling request at a time** (the McpClient serialization lesson: unbounded
  server→client fan-out melts the bridge's single execution queue), driving the
  cheapest-first pipeline so most articles exit before any model call:

      pre-score → significance gate → cluster assignment → English summary
      (steps 1–4)

The deterministic halves (pre-score, tokenization, clustering) live in
:mod:`y_news.pipeline`; this module owns the async orchestration, the prompts,
the store writes, and the budget/queue policy.
"""

from __future__ import annotations

import asyncio
import inspect
import logging
import time
from collections import deque
from typing import Any, Callable, Optional, Protocol

from . import pipeline
from .sources import SourceSpec, count_source_groups, format_news_time
from .store import Store

log = logging.getLogger("y_news.bridge_llm")

# 48 h clustering window and 1 h corroboration window.
_CLUSTER_WINDOW_SECS = 48 * 3600
_CORROBORATION_WINDOW_SECS = 3600

# How often the worker expires over-age work and refills its in-memory window
# from the store (SamplingDispatcher.resume_pending).
_QUEUE_MAINTAIN_SECS = 30.0

_GATE_SYSTEM = (
    "You are a newsroom significance classifier. You receive one news item in "
    "any language. Reply with ONLY a compact JSON object, no prose, no code "
    "fence, with keys: significant (bool — is this internationally or "
    "regionally consequential, not routine/sports/celebrity filler), severity "
    "(\"info\"|\"warning\"|\"critical\"), topics (array of 1-3 lowercase topic "
    "words e.g. conflict, energy, election), entities (array of up to 6 proper "
    "nouns — people, orgs, places — in English), headline_en (a faithful "
    "English headline, <= 120 chars). "
    # Restated as its own sentence because the failure mode is language
    # mirroring, not misunderstanding: a small model handed German input copies
    # German into headline_en unless the English requirement is unmissable.
    "The input may be in ANY language; headline_en, topics and entities MUST "
    "be written in English every time. Translate the wording — never echo the "
    "source language back. Translate faithfully; never invent facts."
)

_SUMMARY_SYSTEM = (
    "You are a wire editor writing for an English-speaking audience. You "
    "receive several headlines/snippets, possibly in different languages, that "
    "all cover ONE event. Reply with ONLY a compact JSON object, no prose, no "
    "code fence, with keys: headline_en (one English headline, <= 120 chars), "
    "summary_en (2-4 factual English sentences synthesizing what is "
    "corroborated across the sources; attribute nothing not present), severity "
    "(\"info\"|\"warning\"|\"critical\"). "
    # The single most common defect in the wild: every input line is German or
    # French, and the model mirrors that language into summary_en even though
    # the key is named _en. Say it twice, and name the failure.
    "WRITE IN ENGLISH. Even when every input line is German, French, Spanish "
    "or any other language, headline_en and summary_en MUST be English prose — "
    "translate the reporting, do not restate it in the source language. Do not "
    "invent details or numbers beyond the inputs."
)

# watch relevance rides the summary call.
#
# The summarizer is the only place in the pipeline that has read the whole
# story, so it is the cheapest place to ask "does this concern what the user
# subscribed to?". Asking here costs nothing: the matcher used to make its own
# relevance call for every watch the keyword pass missed, which on a live
# archive was 178 of 284 summaries — folding it in REMOVES calls rather than
# adding them, and the bridge caps sampling at 30/minute.
#
# The reply extends the SAME JSON object, exactly as the events array
# does. A missing or unparseable `watches` key means "no subject alerts", never
# "all of them" — but see `_relevance_backstop`: when the subject's own profile
# terms are in the story and the model said nothing, one dedicated call asks
# again rather than leaving the watch silent.
#
# The subjects are rendered from their cached profiles (y_news.subjects), so a
# small model scores against a described subject ("developments in US Iran war
# — military, diplomatic and economic developments in the armed confrontation…
# Counts: strikes on Iranian targets; …") rather than four bare words it has to
# interpret on its own, differently, for every story.
_RELEVANCE_SCALE = (
    "Score by MEANING, not by shared words, on this scale: "
    "1.0 — the story is directly about the subject. "
    "0.7 — a development in it: a move by one of its parties, an ally or proxy "
    "acting within it, or a direct consequence of it. "
    "0.5 — a knock-on effect someone following the subject would want to know "
    "about, such as shipping, energy, diplomacy or markets driven by it. "
    "0.2 — the story merely mentions one of the parties, or is about that "
    "country but on an unrelated matter. "
    "For \"us Iran conflict\": strikes on Isfahan are 1.0 though neither word "
    "appears; Iran's allies attacking shipping is 0.7; oil prices moving "
    "because of the war is 0.5; a US airshow crash or an Iranian film award is "
    "0.2 however often they name the country. A subject line may spell out what "
    "counts and what does not — follow it. Include every subject you would "
    "score 0.2 or higher, so borderline ones are visible, and omit the rest; "
    "return an empty array when none apply. Never invent a connection."
)

_RELEVANCE_PROMPT = (
    " Also judge how relevant this story is to each of the user's alert "
    "subjects listed at the end of the input. Add ONE more key to the same "
    "JSON object: \"watches\": [{\"i\": <subject number>, \"score\": <0.0-1.0>}]. "
    + _RELEVANCE_SCALE
)

# The same judgement asked on its own, for `_relevance_backstop`: the story is
# already summarized, so this call carries two English lines instead of a dozen
# multilingual headlines and has nothing to do but score.
_RELEVANCE_SYSTEM = (
    "You judge how relevant one news story is to each of a user's alert "
    "subjects. Reply with ONLY a compact JSON object, no prose, no code fence: "
    "{\"watches\": [{\"i\": <subject number>, \"score\": <0.0-1.0>}]}. "
    + _RELEVANCE_SCALE
)

# Story members (newest) rendered into one summary call — see _summary_input.
_SUMMARY_MAX_MEMBERS = 12

# Subjects per summary call. The prompt grows with every distinct subject and a
# small local model's judgement degrades as it does, so the list is bounded and
# the truncation is logged rather than silent.
_MAX_RELEVANCE_SUBJECTS = 20

# Completion cap for every sampling call y-news makes, however short the JSON
# it expects: gpt-oss spends part of any budget in its reasoning channel before
# the reply, and a cap sized for the reply alone (48, 64, 160, 256 were in use)
# truncates it inside the reasoning — the call is paid for and nothing parses.
# The bridge clamps to its own `sampling.max_tokens`, which must be >= this.
REPLY_MAX_TOKENS = 600


# One-shot repair when the reply came back in the source language anyway
# (:func:`pipeline.looks_english` said no). Translation is a far easier task for
# a small local model than "summarize these twelve German lines in English", so
# the fix is a second, narrower call rather than a retry of the summary itself.
_TRANSLATE_SYSTEM = (
    "You are a translator. Translate the text below into fluent English. Reply "
    "with ONLY the English translation: no preamble, no notes, no quotes, no "
    "explanation, and never the original text. Keep proper nouns, numbers and "
    "dates exactly as they are. If the text is already English, repeat it "
    "unchanged."
)


class Sampler(Protocol):
    """The single seam between the pipeline and the bridge's model.

    Returns the model's completion text, or ``None`` when sampling is
    unavailable (no bridge connected, over budget, or the request failed).
    ``None`` is a first-class 'degrade to pre-score' signal — never an error to
    raise. ``""`` means the bridge refused this particular request (see
    :func:`_rejected_request`): answered but unusable, exactly like a reply
    that does not parse, so every caller's existing bound applies."""

    def available(self) -> bool:
        ...

    async def sample(self, *, system: str, user: str, max_tokens: int,
                     temperature: float) -> Optional[str]:
        ...


SessionProvider = Callable[[], Any]  # returns a live ServerSession or None

# Consecutive timed-out sampling calls before the live session is dropped as
# dead. Below this the sampler only backs off (see SessionSampler._note_failure).
_INVALIDATE_AFTER_TIMEOUTS = 3

# Deadline for a sampling call on a channel that has never answered. The full
# `request_timeout_secs` is right for a request queued behind a user turn on the
# bridge's exclusive model — but a request the bridge never RECEIVES (its GET SSE
# stream had not opened yet, or was between reconnects) is dropped silently by
# the MCP transport, and then the deadline is pure dead time. The dispatcher runs
# one sampling call at a time, so that dead time stalls the WHOLE pipeline. An
# unproven channel therefore gets a short probe first.
_PROBE_TIMEOUT_SECS = 30.0

# JSON-RPC "invalid params" (mcp.types.INVALID_PARAMS; not imported, so an
# RSS-only deploy never loads mcp).
_INVALID_PARAMS = -32602


def _rejected_request(exc: BaseException) -> bool:
    """True when the bridge refused THIS request rather than failing to serve.

    The bridge answers -32602 when the request itself is the problem — its
    params do not map, or the LLM server returned a 4xx, typically a prompt past
    the model's context (sampling_core.cpp). The same request fails the same
    way every time, while the channel and the model are fine. Every other
    error — model down, busy, timed out, rate limited — is an outage."""
    return getattr(getattr(exc, "error", None), "code", None) == _INVALID_PARAMS


class _DailyBudget:
    """Successful sampling calls per UTC day against a cap (0 = unlimited)."""

    def __init__(self, cap: int, clock: Callable[[], float]):
        self.cap = max(0, int(cap))
        self._clock = clock
        self._day = 0
        self.used = 0

    def _roll(self) -> None:
        day = int(self._clock() // 86400)
        if day != self._day:
            self._day, self.used = day, 0

    def exhausted(self) -> bool:
        self._roll()
        return bool(self.cap) and self.used >= self.cap

    def spend(self) -> None:
        self._roll()
        self.used += 1

    def status(self) -> dict[str, Any]:
        self._roll()
        return {"calls_today": self.used,
                "calls_left_today": (max(0, self.cap - self.used)
                                     if self.cap else None)}


class SessionSampler:
    """Production :class:`Sampler`: sampling over the live MCP session.

    ``session_provider`` returns the currently-connected bridge
    ``ServerSession`` (captured by the MCP server when the bridge is polling /
    calling tools — the alert pump keeps one essentially always live) or None.
    Enforces a per-day call budget and a minimum inter-call spacing so a runaway
    pipeline can never saturate the bridge's shared execution queue.

    A failed call is a *transient* condition, not a dead channel. The bridge
    answers ``sampling/createMessage`` with a JSON-RPC error whenever its LLM
    server is down or restarting, and that error must not cost us the session:
    y-news only ever receives a session from an INBOUND request (the bridge's
    ``prime_tool`` right after the handshake, or a user turn), so dropping it
    left automatic summarization dead until the next user message — long after
    the model was back. Instead the sampler marks itself unavailable for a
    growing backoff window and keeps the session: the pipeline defers its queue
    meanwhile and resumes on its own once the model answers again. Only repeated
    calls that never came back at all (timeouts) still invalidate the session,
    since that is the one failure that says the channel itself is gone.

    That invalidation must not be a dead end, though: a remote LLM (a separate
    machine from the bridge) that is merely slow or unreachable produces the
    exact same silent-drop timeouts as a truly severed bridge<->y-news stream,
    and nothing guarantees a fresh inbound request ever arrives to re-arm the
    channel — the bridge's own connection to y-news never had to reconnect, so
    ``prime_tool`` never re-fires, and no user has to be chatting while the LLM
    is down. So the sampler remembers the last session it was handed and keeps
    retrying THAT one on the usual backoff even after the owner clears its own
    reference, self-healing the moment the same channel answers again.

    Calls are serialized: one ``create_message`` in flight at a time, the
    rest queued FIFO on an asyncio lock. The pipeline, the subject
    profiles and the event/forecast passes all share this sampler from
    different tasks, and the bridge answers sampling one request at a time
    anyway — letting them race only made each queued request burn its own
    deadline (30 s on an unproven channel) waiting on the bridge, where three
    timeouts in a row cost us the session. The deadline starts when a call
    gets the channel, not when it joins the queue. The background passes use
    a :meth:`budgeted` view, so they queue here too but spend their own daily
    budget, never the pipeline's."""

    def __init__(self, session_provider: SessionProvider, *,
                 daily_call_budget: int = 5000,
                 request_timeout_secs: float = 180.0,
                 session_invalidator: Optional[Callable[[Any], None]] = None,
                 retry_backoff_secs: float = 5.0,
                 retry_backoff_max_secs: float = 180.0,
                 probe_timeout_secs: float = _PROBE_TIMEOUT_SECS,
                 clock: Callable[[], float] = time.time):
        self._session_provider = session_provider
        self._budget = _DailyBudget(daily_call_budget, clock)
        # Budgets of the views handed out by budgeted(), by name (news_status).
        self._view_budgets: dict[str, _DailyBudget] = {}
        # One create_message in flight at a time (see class docstring).
        self._call_lock = asyncio.Lock()
        self._request_timeout = max(0.1, float(request_timeout_secs))
        self._session_invalidator = session_invalidator
        self._retry_backoff = max(1.0, float(retry_backoff_secs))
        self._retry_backoff_max = max(self._retry_backoff,
                                      float(retry_backoff_max_secs))
        self._probe_timeout = max(1.0, min(float(probe_timeout_secs),
                                           self._request_timeout))
        self._clock = clock
        # Cool-down after a failed call: unavailable until this timestamp, and
        # doubling per consecutive failure so a long model outage costs a
        # handful of probes instead of one per queue pass.
        self._retry_at = 0.0
        self._consecutive_failures = 0
        self._last_error: Optional[str] = None
        # The session a call last failed on, and the session one last SUCCEEDED
        # on. Identity, not equality: a re-primed or user-driven capture hands us
        # a different ServerSession object, and that is exactly the signal that
        # the previous channel's cool-down no longer applies.
        self._failed_session: Any = None
        self._proven_session: Any = None
        # The last non-None session the provider ever handed us. Falling back to
        # it when the provider now reports None is what lets a timeout-invalidated
        # channel retry and recover on its own (see class docstring) instead of
        # waiting on a fresh inbound request that may never come.
        self._last_session: Any = None

    def budgeted(self, name: str, daily_call_budget: int) -> "BudgetedSampler":
        """A view of this sampler under its own daily budget (0 = unlimited).

        Its calls share this channel, lock and back-off, but count only
        against ``daily_call_budget`` — not against this sampler's."""
        budget = _DailyBudget(daily_call_budget, self._clock)
        self._view_budgets[name] = budget
        return BudgetedSampler(self, budget)

    def _effective_session(self) -> Any:
        """The session to test/act on: the provider's current answer, or — once
        the owner has cleared its own reference — the last one we saw.

        A cleared reference does not by itself prove the underlying bridge
        connection is gone; it only proves the OWNER stopped tracking it (see
        the class docstring). Remembering it here is what lets a channel that
        was invalidated for timing out retry and recover without a new inbound
        request ever arriving."""
        session = self._session_provider()
        if session is not None:
            self._last_session = session
            return session
        return self._last_session

    def _can_sample(self, session: Any) -> bool:
        """True only if the connected client advertised the ``sampling``
        capability. This is the seam with the bridge's sampling: an unmodified bridge (empty
        client capabilities) reports False, so the pipeline stays in
        pre-score-only mode and never blocks on a sampling request no one can
        answer. Once the bridge advertises ``sampling`` in ``initialize``, this
        flips to True and the model comes online — no y-news change needed."""
        if session is None:
            return False
        check = getattr(session, "check_client_capability", None)
        if check is None:
            return True  # non-standard session (tests) — assume capable
        try:
            from mcp import types
            return bool(check(types.ClientCapabilities(
                sampling=types.SamplingCapability())))
        except Exception:  # pragma: no cover - defensive
            return False

    def _sync_channel(self, session: Any) -> None:
        """A different session than the one that failed is a NEW channel.

        Nothing the old one did says anything about it, so it starts clean:
        without this, a freshly captured session — the bridge re-priming after a
        reconnect, or a user turn — would sit out the dead channel's cool-down
        before its first try."""
        if self._failed_session is not None and session is not self._failed_session:
            self._failed_session = None
            self._retry_at = 0.0
            self._consecutive_failures = 0
            self._last_error = None

    def _deadline_for(self, session: Any) -> float:
        """Full deadline for a channel that has answered; a probe for one that
        has not (see _PROBE_TIMEOUT_SECS)."""
        return (self._request_timeout if session is self._proven_session
                else self._probe_timeout)

    def _note_failure(self, exc: BaseException, session: Any) -> None:
        """Back off; keep the session unless the call never came back."""
        self._consecutive_failures += 1
        delay = min(self._retry_backoff_max,
                    self._retry_backoff * (2 ** (self._consecutive_failures - 1)))
        self._retry_at = self._clock() + delay
        self._failed_session = session
        self._last_error = f"{type(exc).__name__}: {exc}"[:200]
        # Name the type: a bare str(exc) on the TimeoutError this raises most
        # often is EMPTY, which turns the log line into "failed ()".
        log.warning("sampling call failed (%s); retrying in %.0fs",
                    self._last_error, delay)
        # A timeout is the only failure that can mean the peer is not answering
        # at all — an error RESPONSE (LLM down, rate limited, bad params) proves
        # the channel is alive and must not cost us the session. Even a timeout
        # needs repeating before we believe it: sampling runs `exclusive` on the
        # bridge, so ONE slow user turn can park a request past the deadline
        # while the channel is perfectly healthy.
        if isinstance(exc, asyncio.TimeoutError) and \
                self._consecutive_failures >= _INVALIDATE_AFTER_TIMEOUTS and \
                self._session_invalidator is not None:
            if self._proven_session is session:
                self._proven_session = None  # re-prove with a short probe first
            try:
                self._session_invalidator(session)
            except Exception:  # pragma: no cover - defensive callback seam
                log.exception("sampling session invalidation failed")

    def _note_success(self, session: Any) -> None:
        self._consecutive_failures = 0
        self._retry_at = 0.0
        self._last_error = None
        self._failed_session = None
        self._proven_session = session

    def status(self) -> dict[str, Any]:
        """What the channel is actually doing, for ``news_status``.

        ``session_live`` is the bridge connection; ``ready`` is whether a call
        would be made right now. They differ exactly when the model behind the
        bridge is the problem — the case that used to read as a healthy channel
        while nothing got summarized."""
        session = self._effective_session()
        out = {
            "session_live": self._can_sample(session),
            "channel_proven": session is not None and session is self._proven_session,
            "ready": self.available(),
            "retry_in_secs": max(0, int(self._retry_at - self._clock())),
            "consecutive_failures": self._consecutive_failures,
            "last_error": self._last_error,
            **self._budget.status(),
        }
        if self._view_budgets:
            out["budgets"] = {name: budget.status()
                              for name, budget in self._view_budgets.items()}
        return out

    def available(self) -> bool:
        return self._channel_ready(self._budget)

    def _channel_ready(self, budget: _DailyBudget) -> bool:
        if budget.exhausted():
            return False
        session = self._effective_session()
        self._sync_channel(session)
        if self._clock() < self._retry_at:
            return False  # cooling down after a failed call
        return self._can_sample(session)

    async def sample(self, *, system: str, user: str, max_tokens: int,
                     temperature: float) -> Optional[str]:
        return await self._sample(self._budget, system=system, user=user,
                                  max_tokens=max_tokens,
                                  temperature=temperature)

    async def _sample(self, budget: _DailyBudget, *, system: str, user: str,
                      max_tokens: int, temperature: float) -> Optional[str]:
        async with self._call_lock:
            # Checked only now that this call has the channel: the budget,
            # cool-down and session may all have changed while it queued.
            if budget.exhausted():
                log.debug("sampling budget exhausted for the day")
                return None
            session = self._effective_session()
            self._sync_channel(session)
            if self._clock() < self._retry_at:
                log.debug("sampling cooling down after a failed call")
                return None
            if not self._can_sample(session):
                return None
            try:
                from mcp import types  # lazy: RSS-only deploys never import this
                result = await asyncio.wait_for(
                    session.create_message(
                        messages=[types.SamplingMessage(
                            role="user",
                            content=types.TextContent(type="text", text=user))],
                        system_prompt=system, max_tokens=max_tokens,
                        temperature=temperature),
                    timeout=self._deadline_for(session))
            except Exception as exc:  # bridge dropped, rejected, or timed out
                if _rejected_request(exc):
                    # Retrying cannot help and the channel is healthy — it
                    # just answered. "" (not None) is "answered, unusable":
                    # the gate counts it against max_gate_attempts, and a
                    # summary falls back to the gate headline. As None it was
                    # re-sent every pass for up to queue_max_age_secs, each
                    # time cooling the whole sampler down for everyone.
                    self._note_success(session)
                    log.warning("bridge refused a sampling request (%s); "
                                "not retrying it", exc)
                    return ""
                self._note_failure(exc, session)
                return None
            budget.spend()
            self._note_success(session)
        content = getattr(result, "content", None)
        text = getattr(content, "text", None)
        return text if isinstance(text, str) else None


class BudgetedSampler:
    """A :class:`SessionSampler` view under its own daily budget.

    For the event-ledger and forecast passes: they sample in the background and in
    bulk (a forecast revision pass is ~500 calls every 30 min), and nothing
    they produce is urgent. On the shared budget, at 5000/day, the revisions
    spent it within ~5 h and left the news pipeline model-less for the rest
    of the day. Through this view they queue on the same channel — still one
    call in flight — but stop at their own cap, and the pipeline's budget
    never sees them. Exhausted, :meth:`available` is False, which every
    background caller already treats as "skip the model this pass"."""

    def __init__(self, base: SessionSampler, budget: _DailyBudget):
        self._base = base
        self._budget = budget

    def available(self) -> bool:
        return self._base._channel_ready(self._budget)

    async def sample(self, *, system: str, user: str, max_tokens: int,
                     temperature: float) -> Optional[str]:
        return await self._base._sample(self._budget, system=system,
                                        user=user, max_tokens=max_tokens,
                                        temperature=temperature)


class SamplingDispatcher:
    """Bounded, single-in-flight queue driving the summary pipeline.

    Enqueue article ids (the collector does this for each newly-stored item);
    the worker processes them one at a time. The in-memory deque is only a
    window onto the real queue, which is the store: an article owed model work
    stays ``new`` (or ``summary_pending``) there until it is processed or ages
    past ``max_age_secs``. On overflow the OLDEST id leaves the window and is
    refilled from the store as the window drains (:meth:`resume_pending`), so a
    long LLM outage delays articles instead of losing them."""

    def __init__(self, store: Store, sampler: Sampler, *,
                 source_weights: Optional[dict[str, float]] = None,
                 significance_floor: float = 0.35,
                 resummarize_secs: int = 900,
                 summary_min_sources: int = 1,
                 queue_max: int = 500,
                 gate_max_tokens: int = 3*REPLY_MAX_TOKENS,
                 summary_max_tokens: int = REPLY_MAX_TOKENS,
                 max_gate_attempts: int = 3,
                 clock: Callable[[], float] = time.time,
                 on_summary: Optional[Callable[[dict[str, Any]], Any]] = None,
                 on_summaries: Optional[list[Callable[[dict[str, Any]], Any]]]
                 = None,
                 source_catalog: Optional[dict[str, SourceSpec]] = None,
                 events_prompt: Optional[str] = None,
                 max_events_per_summary: int = 2,
                 subject_profiles: Optional[Any] = None,
                 relevance_backstop: bool = True,
                 max_age_secs: Optional[int] = None):
        self._store = store
        self._sampler = sampler
        self._weights = dict(source_weights or {})
        self._floor = float(significance_floor)
        self._resummarize = int(resummarize_secs)
        self._summary_min_sources = max(1, int(summary_min_sources))
        self._queue_max = max(1, int(queue_max))
        self._gate_max_tokens = int(gate_max_tokens)
        self._summary_max_tokens = int(summary_max_tokens)
        self._max_gate_attempts = max(1, int(max_gate_attempts))
        self._clock = clock
        # fan-out list so alerts and the event-ledger ingest both
        # see every recorded summary without rewriting the dispatcher. The
        # legacy single ``on_summary`` kwarg still works.
        hooks: list[Callable[[dict[str, Any]], Any]] = []
        if on_summary is not None:
            hooks.append(on_summary)
        if on_summaries:
            hooks.extend(h for h in on_summaries if h is not None)
        self._on_summaries = hooks
        # name → SourceSpec for publisher-group counting.
        self._source_catalog = dict(source_catalog or {})
        # when set, this fragment is appended to the summary system
        # prompt so the reply also carries an optional `events` array — event
        # extraction rides the existing summary call (no new call class). The
        # fragment is injected by `main` when modules.events is on; core never
        # imports the events package. Off (None) = summary prompt unchanged.
        self._events_prompt = events_prompt or None
        self._max_events_per_summary = max(1, int(max_events_per_summary))
        # y_news.subjects.SubjectProfiles (or None). Read-only here: the
        # pipeline never builds or refreshes a profile, it only consults the
        # cache, so nothing in the hot path can block on the bridge.
        self._profiles = subject_profiles
        self._relevance_backstop_on = bool(relevance_backstop)
        # How long an article may wait for the model; None = no limit.
        self._max_age = (max(1, int(max_age_secs))
                         if max_age_secs is not None else None)
        self._queue: deque[str] = deque()
        self._queued: set[str] = set()
        # Ids whose last pass deferred for want of the model. While the sampler
        # stays unavailable they are cycled without being re-processed: the
        # pre-score, store reads and subject-rescue log line would all repeat
        # to the same end every few seconds for the whole outage.
        self._awaiting_model: set[str] = set()
        # Ids whose processing raised. Kept out of refills so one poison row
        # cannot loop; a restart gives each one more try.
        self._errored: set[str] = set()
        self._last_maintain: Optional[float] = None
        self._wake = asyncio.Event()
        self._stop = asyncio.Event()
        # Counters surfaced in news_status for observability.
        self.stats: dict[str, int] = {
            "enqueued": 0, "dropped": 0, "ignored": 0, "scored": 0,
            "summarized": 0, "deferred": 0, "failed": 0,
            "breaking_fallback": 0,
            # English-output guard: how often the reply came back in
            # the source language, and how often the repair call fixed it.
            "not_english": 0, "translated": 0, "translate_failed": 0,
            # Subject awareness: items kept past the subject-blind pre-score
            # or significance gate because a watched subject's profile terms
            # were in them, and summaries whose missing relevance verdict was
            # recovered by the dedicated backstop call.
            "subject_rescued": 0, "relevance_backstop": 0,
            # Durable queue: ids brought back from the store into the window,
            # articles that waited past max_age_secs, and gated articles whose
            # summary had to wait for the model.
            "refilled": 0, "expired": 0, "summary_deferred": 0,
        }

    def _group_count(self, sources: Any) -> int:
        return count_source_groups(sources, self._source_catalog)

    # -- post-construction wiring ----------------------------------
    def add_summary_hook(self, hook: Optional[Callable[[dict[str, Any]], Any]]
                         ) -> None:
        """Append an ``on_summary`` hook after construction (main registers the
        event-ledger ingest here once the module is built). No-op on None."""
        if hook is not None:
            self._on_summaries.append(hook)

    def enable_event_extraction(self, events_prompt: Optional[str],
                                max_events: int) -> None:
        """Turn on the events array in the summary reply (main injects the
        prompt fragment when modules.events is on). Must be called before
        :meth:`run` starts consuming the queue."""
        self._events_prompt = events_prompt or None
        self._max_events_per_summary = max(1, int(max_events))

    # -- queue ------------------------------------------------------------
    def enqueue(self, article_ids: Any) -> int:
        """Add new article ids (skips duplicates already queued). Returns added."""
        added = 0
        for aid in article_ids:
            aid = str(aid)
            if not aid or aid in self._queued:
                continue
            self._queue.append(aid)
            self._queued.add(aid)
            added += 1
            self.stats["enqueued"] += 1
            while len(self._queue) > self._queue_max:
                old = self._queue.popleft()
                self._queued.discard(old)
                self.stats["dropped"] += 1
        if added:
            self._wake.set()
        return added

    def enqueue_headlines(self, headlines: Any) -> int:
        """``on_articles``-shaped helper: enqueue by each item's ``id``."""
        return self.enqueue(h.get("id") for h in headlines if h.get("id"))

    def _requeue(self, article_id: str) -> None:
        """Re-add a deferred id for a later retry without counting it as newly
        enqueued (it was already counted on first arrival)."""
        if article_id in self._queued:
            return
        self._queue.append(article_id)
        self._queued.add(article_id)
        while len(self._queue) > self._queue_max:
            old = self._queue.popleft()
            self._queued.discard(old)
            self.stats["dropped"] += 1

    def pending(self) -> int:
        return len(self._queue)

    def resume_pending(self, *, expire: bool = True) -> int:
        """Expire over-age work (``expire``), then refill the window from the
        store.

        Called at startup (resuming what a restart stranded) and by
        :meth:`run` — expiring every ``_QUEUE_MAINTAIN_SECS``, refilling also
        the moment the window runs dry (bringing back what overflow shed).
        Oldest first, so a recovered backlog drains in arrival order. Returns
        the number of ids added to the window."""
        now = int(self._clock())
        since = now - self._max_age if self._max_age is not None else None
        if expire:
            self._last_maintain = time.monotonic()
            # Only ids still in the window can be waiting in it.
            self._awaiting_model &= self._queued
            if since is not None:
                expired = self._store.expire_pending(before_ts=since)
                if expired:
                    self.stats["expired"] += expired
                    log.info("pipeline queue: %d article(s) waited over %ds "
                             "for the model; expired", expired, self._max_age)
        room = self._queue_max - len(self._queue)
        if room <= 0:
            return 0
        added = 0
        # Asking for a full window guarantees `room` ids not already queued
        # whenever the store has them.
        for aid in self._store.pending_article_ids(limit=self._queue_max,
                                                   since_ts=since):
            if added >= room:
                break
            if aid in self._queued or aid in self._errored:
                continue
            self._queue.append(aid)
            self._queued.add(aid)
            added += 1
        if added:
            self.stats["refilled"] += added
            self._wake.set()
        return added

    def stop(self) -> None:
        self._stop.set()
        self._wake.set()

    # -- worker -----------------------------------------------------------
    async def run(self, *, idle_backoff: float = 5.0) -> None:
        """Process the queue until :meth:`stop`. One item — thus at most one
        sampling call — in flight at a time.

        The LLM-free pre-score runs for every NEW item regardless of the
        bridge: sub-floor items are marked ``ignored`` even when the model is
        gone (so the backlog still drains), while items that clear the floor but
        need the model are re-queued and the loop paces itself; they are not
        re-processed until the sampler is available again. A whole pass that
        makes no non-deferred progress (bridge down, only model-needing items
        left) backs off ``idle_backoff`` seconds instead of hot-spinning."""
        self._stop.clear()
        while not self._stop.is_set():
            due = (self._last_maintain is None or time.monotonic()
                   - self._last_maintain >= _QUEUE_MAINTAIN_SECS)
            if due or not self._queue:
                try:
                    self.resume_pending(expire=due)
                except Exception:  # queue upkeep must never kill the pipeline
                    self._last_maintain = time.monotonic()
                    log.exception("pipeline queue maintenance failed")
            if not self._queue:
                self._wake.clear()
                try:
                    await asyncio.wait_for(self._wake.wait(), timeout=idle_backoff)
                except asyncio.TimeoutError:
                    pass
                continue
            made_progress = False
            model_up = self._sampler.available()
            for _ in range(len(self._queue)):
                if self._stop.is_set() or not self._queue:
                    break
                aid = self._queue.popleft()
                self._queued.discard(aid)
                if not model_up and aid in self._awaiting_model:
                    self._requeue(aid)  # nothing to redo until the model is back
                    continue
                try:
                    tag = await self.process_one(aid)
                except asyncio.CancelledError:
                    raise
                except Exception:  # one bad item must never kill the pipeline
                    log.exception("pipeline failed for article %s", aid)
                    self._errored.add(aid)
                    self._awaiting_model.discard(aid)
                    continue
                if tag == "deferred":
                    self._awaiting_model.add(aid)
                    self._requeue(aid)  # retry when the bridge returns
                else:
                    self._awaiting_model.discard(aid)
                    made_progress = True
            if not made_progress:
                try:
                    await asyncio.wait_for(self._stop.wait(),
                                           timeout=idle_backoff)
                except asyncio.TimeoutError:
                    pass

    async def process_one(self, article_id: str) -> str:
        """Run the full summary pipeline for one article; returns an outcome tag.

        Tags: ``skip`` (gone/already processed), ``expired`` (waited longer
        than ``max_age_secs`` for the model), ``ignored`` (below floor or
        gate said not significant), ``deferred`` (sampler unavailable or a
        retryable failure — the article stays owed in the store), ``failed``
        (bounded malformed-response retries exhausted), ``breaking_fallback``
        (tier-1 archived from the raw title after the model's tries ran out),
        ``scored`` (clustered, no summary this pass), ``summarized`` (English
        summary written)."""
        row = self._store.get_article(article_id)
        if row is None or row["state"] not in ("new", "summary_pending"):
            return "skip"
        now = int(self._clock())
        fetched = int(row["fetched"] or now)
        if self._max_age is not None and fetched < now - self._max_age:
            self._store.update_article_score(article_id, state="expired")
            self.stats["expired"] += 1
            return "expired"
        if row["state"] == "summary_pending":
            return await self._resume_summary(row, now)
        title = row["title"] or ""
        summary = row["raw_summary"]
        language = row["language"] or "und"
        weight = self._weights.get(row["source"], 1.0)

        # --- step 1: deterministic pre-score (no LLM) ---
        # Corroboration is counted around the article's own fetch time, not
        # the processing time: an article that waited out an LLM outage would
        # otherwise have slid past its corroborating reports and been ignored
        # on its first real chance at the model.
        recent = self._store.recent_titles(
            since_ts=fetched - _CORROBORATION_WINDOW_SECS,
            until_ts=fetched + _CORROBORATION_WINDOW_SECS,
            exclude_id=article_id)
        corrob = pipeline.corroboration_count(
            title, recent, this_source=row["source"])
        pre = pipeline.pre_score(title=title, summary=summary,
                                 source_weight=weight, corroboration=corrob,
                                 floor=self._floor)
        # subject rescue. The pre-score is subject-blind by construction:
        # it asks "is this consequential to the world", which a lone report of
        # a development inside the user's own subject routinely is not (no
        # severity word, no second outlet within the hour). That is the single
        # biggest reason a watch goes quiet on news plainly about it. A story
        # carrying a watched subject's profile terms therefore skips the floor
        # — it does not skip anything that decides an alert, it only buys a
        # look from the model, which still has to score it above the watch's
        # own relevance floor.
        subject_hits = self._subject_hits(title, summary)
        if not pre.passed and not subject_hits:
            self._store.update_article_score(
                article_id, state="ignored", significance=pre.score,
                scored_at=now)
            self.stats["ignored"] += 1
            return "ignored"
        if not pre.passed:
            self.stats["subject_rescued"] += 1
            log.info("subject rescue (pre-score %.2f < %.2f): %s [%s]",
                     pre.score, self._floor, title[:90],
                     ",".join(sorted(subject_hits)))

        # --- step 2: significance gate + translation (one sampling call) ---
        attempts = int(_row_get(row, "gate_attempts", 0) or 0)
        if attempts >= self._max_gate_attempts:
            self._store.update_article_score(
                article_id, state="failed", significance=pre.score,
                scored_at=now)
            self.stats["failed"] += 1
            return "failed"

        gate_text = None
        model_answered = False
        if self._sampler.available():
            gate_text = await self._sampler.sample(
                system=_GATE_SYSTEM,
                user=pipeline.gate_input(title, summary, language),
                max_tokens=self._gate_max_tokens, temperature=0.1)
            # Count the attempt only once the MODEL ANSWERED. The cap exists to
            # stop one article from burning the model on a reply we can never
            # parse, so an answer counts even when it is malformed — but an
            # outage (LLM down, timed out, transport gone) must not, or a
            # restarting LLM server would mark the whole queue `failed` in the
            # seconds it takes to come back. Persisted before the parse, so the
            # cap still survives a y-news restart.
            if gate_text is not None:
                attempts = self._store.increment_gate_attempts(article_id)
                model_answered = True
        gate = pipeline.parse_gate_json(gate_text)
        if gate is None:
            # Sampler down or unparseable. Breaking tier-1 is never blocked on
            # the model: it is archived from the raw title (machine_translation
            # none) so it still surfaces. That stand-in is final only once the
            # model has had its tries. While the model is merely away it is
            # posted ONCE (the story_id it leaves marks that) and the article
            # stays queued, so the real gate, summary and subject relevance
            # still run when the model is back — the stand-in carries no
            # relevance, so consuming the article here silenced every watch on
            # exactly the most urgent stories for the length of the outage.
            if model_answered and attempts >= self._max_gate_attempts:
                if pre.is_breaking_tier1:
                    return await self._breaking_fallback(row, pre, now)
                self._store.update_article_score(
                    article_id, state="failed", significance=pre.score,
                    scored_at=now)
                self.stats["failed"] += 1
                log.warning(
                    "pipeline abandoned article %s after %d unsuccessful "
                    "gate sampling attempts", article_id, attempts)
                return "failed"
            if pre.is_breaking_tier1 and not _row_get(row, "story_id"):
                await self._breaking_fallback(row, pre, now, final=False)
            self.stats["deferred"] += 1
            return "deferred"

        if not gate["significant"]:
            # The same subject rescue as above, one stage later and for the
            # same reason: the gate judges newsroom significance, not personal
            # relevance, so "Tehran names a new IRGC commander" is correctly
            # not front-page news and just as correctly something a watcher of
            # the US-Iran conflict asked to hear about. The story is only
            # carried forward — the relevance score still decides the alert.
            if not subject_hits:
                self._store.update_article_score(
                    article_id, state="ignored",
                    significance=max(pre.score, 0.5),
                    severity=gate["severity"],
                    entities=gate["entities"], topics=gate["topics"],
                    headline_en=gate["headline_en"], scored_at=now)
                self.stats["ignored"] += 1
                return "ignored"
            self.stats["subject_rescued"] += 1
            log.info("subject rescue (gate: not significant): %s [%s]",
                     gate["headline_en"] or title[:90],
                     ",".join(sorted(subject_hits)))

        # --- step 3: cluster assignment (no LLM) ---
        significance = max(pre.score, _TIER_FLOOR.get(gate["severity"], 0.5))
        # A breaking stand-in already placed this article in a story; keep it
        # there so the real summary supersedes the raw-title one.
        story_id = (_row_get(row, "story_id")
                    or self._assign_story(row, gate, now))
        self._store.update_article_score(
            article_id, state="scored", significance=significance,
            severity=gate["severity"], entities=gate["entities"],
            topics=gate["topics"], headline_en=gate["headline_en"],
            story_id=story_id, scored_at=now)
        members = self._refresh_story(story_id, now)
        self.stats["scored"] += 1

        # --- step 4: English summary for stories crossing the threshold ---
        outcome = await self._maybe_summarize(story_id, members, gate, now,
                                              subject_hits=subject_hits)
        if outcome == "summarized":
            self.stats["scored"] -= 1
            self.stats["summarized"] += 1
            self._store.update_article_score(
                article_id, state="summarized", scored_at=now)
            return "summarized"
        if outcome == "deferred":
            # Gated but the summary — and with it the story's subject
            # relevance — could not be had. Owed, not skipped: the gate result
            # is on the row, so the retry is the summary call alone.
            self._store.update_article_score(article_id,
                                             state="summary_pending")
            self.stats["summary_deferred"] += 1
            return "deferred"
        return "scored"

    async def _resume_summary(self, row: Any, now: int) -> str:
        """Finish an article whose story summary was deferred for the model.

        Nothing is owed any more when a model summary of the story was written
        after this article was gated — that summary read it (its input is the
        story's newest members)."""
        article_id = row["id"]
        story_id = _row_get(row, "story_id")
        scored_at = _row_get(row, "scored_at")
        last = (self._store.latest_summary_ts(story_id, model_only=True)
                if story_id else None)
        if not story_id or (last is not None and scored_at is not None
                            and last >= int(scored_at)):
            self._store.update_article_score(article_id, state="scored")
            return "scored"
        if not self._sampler.available():
            self.stats["deferred"] += 1
            return "deferred"
        gate = {"headline_en": _row_get(row, "headline_en") or "",
                "severity": _row_get(row, "severity") or "info",
                "topics": _load_json_list(_row_get(row, "topics")),
                "entities": _load_json_list(_row_get(row, "entities"))}
        members = self._store.articles_for_story(story_id)
        outcome = await self._maybe_summarize(
            story_id, members, gate, now,
            subject_hits=self._subject_hits(row["title"], row["raw_summary"]))
        if outcome == "deferred":
            self.stats["deferred"] += 1
            return "deferred"
        state = "summarized" if outcome == "summarized" else "scored"
        self._store.update_article_score(article_id, state=state,
                                         scored_at=now)
        if state == "summarized":
            self.stats["summarized"] += 1
        return state

    # -- clustering + story maintenance -----------------------------------
    def _cluster_candidates(self, now: int) -> list[dict[str, Any]]:
        return [
            {"story_id": s["story_id"],
             "top_entities": s["top_entities"],
             "title_tokens": _load_json_list(_row_get(s, "title_tokens"))}
            for s in self._store.recent_stories(
                since_ts=now - _CLUSTER_WINDOW_SECS)
        ]

    def _assign_story(self, row: Any, gate: dict[str, Any], now: int) -> str:
        match = pipeline.cluster_match(
            entities=gate["entities"],
            title_tokens=pipeline.tokenize(row["title"]),
            stories=self._cluster_candidates(now))
        # New story id is derived from the FIRST article so it is stable and
        # collision-free across restarts.
        return match or f"st_{row['id'][:20]}"

    def _refresh_story(self, story_id: str, now: int) -> list[Any]:
        """Recompute a story's aggregates from its members; returns them."""
        members = self._store.articles_for_story(story_id)
        sources = {m["source"] for m in members if m["source"]}
        entities: list[str] = []
        tokens: set[str] = set()
        for m in members:
            entities = pipeline.merge_entities(entities, _load_json_list(
                _row_get(m, "entities")))
            tokens |= pipeline.tokenize(m["title"])
        times = [m["published"] or m["fetched"] for m in members
                 if (m["published"] or m["fetched"])]
        self._store.upsert_story(
            story_id, first_ts=min(times) if times else now,
            last_ts=max(times) if times else now,
            article_count=len(members), source_count=len(sources),
            top_entities=entities, title_tokens=sorted(tokens)[:40],
            status="developing" if len(sources) < 3 else "stable")
        return members

    async def _maybe_summarize(self, story_id: str, members: list[Any],
                               gate: dict[str, Any], now: int, *,
                               subject_hits: Optional[dict[str, int]] = None
                               ) -> str:
        """Summarize the story if it is due. Returns ``summarized``,
        ``skipped`` (not due — too few sources or inside the resummarize
        window), or ``deferred`` (due, but the model did not answer)."""
        story = self._store.get_story(story_id)
        if story is None:
            return "skipped"
        if story["source_count"] < self._summary_min_sources:
            return "skipped"
        # A breaking stand-in's raw-title row must not hold off the real one.
        last = self._store.latest_summary_ts(story_id, model_only=True)
        if last is not None and now - last < self._resummarize:
            return "skipped"
        if not self._sampler.available():
            return "deferred"
        system = (_SUMMARY_SYSTEM + self._events_prompt
                  if self._events_prompt else _SUMMARY_SYSTEM)
        # the watch subjects this story is scored against, resolved now so
        # the same list numbers the prompt and decodes the reply. The prompt
        # carries each subject's cached profile (paraphrase + what counts); the
        # decode keys off the user's own wording, which is what the matcher
        # looks up.
        subjects = self._relevance_subjects(now)
        subject_lines = (self._profiles.prompt_lines(subjects)
                         if self._profiles is not None else subjects)
        if subjects:
            system += _RELEVANCE_PROMPT
        text = await self._sampler.sample(
            system=system,
            user=_summary_input(members, subjects=subject_lines),
            max_tokens=self._summary_max_tokens, temperature=0.2)
        if text is None:
            # No answer at all (bridge rate limit, model down or busy past the
            # deadline). Recording the gate headline here used to write a
            # summary with no relevance verdict — no subject alert for the
            # story — and then throttle the real one. Keep it owed instead.
            return "deferred"
        parsed = pipeline.parse_gate_json(text)  # same lenient JSON shape
        if parsed is None or not parsed.get("headline_en"):
            # Fall back to the gate's own English headline so a corroborated
            # story is still recorded even if the summary reply was unusable
            # — or refused by the bridge ("", e.g. past the model's context).
            headline = gate["headline_en"]
            if not headline:
                return "skipped"
            summary_en, severity = None, gate["severity"]
        else:
            headline = parsed["headline_en"]
            summary_en = _extract_summary_en(text)
            severity = parsed["severity"]
        headline, summary_en, mt_marker = await self._english_summary(
            headline, summary_en)
        topics = gate["topics"] + ([mt_marker] if mt_marker else [])
        relevance = await self._watch_relevance(
            text, subjects, subject_lines, members, headline, summary_en,
            seed_hits=subject_hits)
        self._store.write_summary(
            story_id=story_id, headline_en=headline, summary_en=summary_en,
            severity=severity, entities=_load_json_list(
                _row_get(story, "top_entities")),
            topics=topics,
            sources=sorted({m["source"] for m in members if m["source"]}),
            source_count=story["source_count"], first_seen=story["first_ts"],
            ts=now)
        article = _first_article(members)
        sources = sorted({m["source"] for m in members if m["source"]})
        await self._notify_summary({
            "story_id": story_id, "headline": headline,
            "summary": summary_en or headline, "severity": severity,
            "source_count": story["source_count"],
            # distinct publisher groups among contributing feeds.
            "source_group_count": self._group_count(sources),
            # Enough provenance for the alert matcher/gate to run without
            # re-reading the store: the story's entity set + this pass's
            # topics feed subject matching; sources/url/first_seen let a
            # finding cite where it came from, and `article` is the exact
            # {title, source, url} the alert pump cites verbatim.
            "entities": _load_json_list(_row_get(story, "top_entities")),
            "topics": topics,
            "sources": sources,
            "article": article,
            "url": (article or {}).get("url"),
            "first_seen": story["first_ts"],
            # the model's optional event candidates (raw, unvalidated).
            # Present only when events extraction is on; the ledger ingest hook
            # validates them deterministically. Absent key = no extraction.
            **({"events": _extract_events(text, self._max_events_per_summary)}
               if self._events_prompt else {}),
            # {subject casefold: 0.0-1.0} for the subjects the model
            # judged this story to concern. The matcher alerts a watch whose
            # own threshold this clears. Absent/empty = no subject alerts (the
            # breaking threshold still applies), never "everything matches".
            "watch_relevance": relevance})
        return "summarized"

    # -- subject awareness ---------------------------------------------
    def _subject_hits(self, *texts: Optional[str]) -> dict[str, int]:
        """``{subject_key: term hits}`` from the cached profiles, or ``{}``."""
        if self._profiles is None:
            return {}
        return self._profiles.hits(*texts)

    async def _watch_relevance(self, text: Optional[str], subjects: list[str],
                               subject_lines: list[str], members: list[Any],
                               headline: str, summary_en: Optional[str], *,
                               seed_hits: Optional[dict[str, int]] = None
                               ) -> dict[str, float]:
        """The story's per-subject relevance, with the backstop applied.

        A small model asked for a summary, an events array AND a relevance
        array in one JSON object regularly returns the first two and drops the
        third — which reads as "no subject alerts" and is why a watch can go
        silent for days while the pipeline looks perfectly healthy. So when a
        subject's own profile terms ARE in the story and the model still did
        not score it, ask once more in a call that has nothing else to do. Only
        term-matched subjects are re-asked, so the extra call is bounded by
        what the user actually watches, not by the firehose.

        Silence remains the safe answer: if the backstop is off, the bridge is
        gone, or the second reply is also unreadable, the subject stays
        unscored and no alert fires.
        """
        relevance = _extract_watch_relevance(text, subjects)
        if not self._relevance_backstop_on or not subjects:
            return relevance
        # Recompute hits over the whole story, not just the one article that
        # triggered this pass: clustering may have attached the member that
        # names the subject.
        hits = dict(seed_hits or {})
        hits.update(self._subject_hits(
            headline, summary_en,
            *[m["title"] for m in members[-_SUMMARY_MAX_MEMBERS:]]))
        if not hits:
            return relevance
        missing = [(i, s) for i, s in enumerate(subjects)
                   if s.casefold() in hits and s.casefold() not in relevance]
        if not missing or not self._sampler.available():
            return relevance
        lines = [subject_lines[i] for i, _ in missing]
        ask = [s for _, s in missing]
        reply = await self._sampler.sample(
            system=_RELEVANCE_SYSTEM,
            user=_relevance_input(headline, summary_en, lines),
            max_tokens=REPLY_MAX_TOKENS, temperature=0.1)
        extra = _extract_watch_relevance(reply, ask)
        if not extra:
            log.info("relevance backstop returned nothing for %s",
                     ", ".join(repr(s) for s in ask))
            return relevance
        self.stats["relevance_backstop"] += 1
        log.info("relevance backstop scored %s",
                 "; ".join(f"{s!r} {extra[s.casefold()]:.2f}"
                           for s in ask if s.casefold() in extra))
        merged = dict(relevance)
        merged.update(extra)
        return merged

    def _relevance_subjects(self, now: int) -> list[str]:
        """Distinct active watch subjects, oldest first, bounded.

        Deduped case-insensitively because several sessions routinely watch the
        same subject — they share one judgement, as the old relevance judge's
        subject grouping did."""
        subjects: list[str] = []
        seen: set[str] = set()
        for watch in self._store.list_watches(now=now):
            subject = str(watch.get("subject") or "").strip()
            low = subject.casefold()
            if not subject or low in seen:
                continue
            seen.add(low)
            subjects.append(subject)
        if len(subjects) > _MAX_RELEVANCE_SUBJECTS:
            log.warning("%d watch subjects exceed the per-call cap of %d; "
                        "the newest %d will not be scored this pass",
                        len(subjects), _MAX_RELEVANCE_SUBJECTS,
                        len(subjects) - _MAX_RELEVANCE_SUBJECTS)
            subjects = subjects[:_MAX_RELEVANCE_SUBJECTS]
        return subjects

    async def _english_summary(self, headline: str, summary_en: Optional[str]
                               ) -> tuple[str, Optional[str], Optional[str]]:
        """Force the narratable line to English before it is written.

        ``summary_en`` is what the alert pump narrates, what news_search /
        news_digest serve, and what the FTS5 index tokenizes — every consumer
        treats it as English by contract. A small local model handed a dozen
        German or French inputs regularly mirrors the source language into it
        instead, and until this guard nothing downstream noticed.

        Deterministic check first, so the common (already-English) case costs
        nothing; only a failed check spends translate calls. The check reads
        ``summary_en`` — the narratable line — and falls back to ``headline``
        when the summary call produced none.

        When it trips, ``headline_en`` is repaired **too**, without a second
        check: both fields came out of the same mirrored reply, and the alert
        finding carries the headline right beside the summary, so leaving a
        German headline next to an English summary just hands the narrating
        model the source language back. (A foreign *article title* is fine and
        is kept as published — that is the citation, a different field.)

        Returns ``(headline, summary_en, marker)``. ``marker`` is set only when
        the summary is still NOT English after the repair —
        ``machine_translation:failed``, joining the existing
        ``machine_translation:none`` on the model-less fallback path — so the
        agent can say the summary is untranslated instead of passing foreign
        prose off as English. ``query_tools._split_topics`` lifts it off the
        topic surface into ``markers``.
        """
        target = summary_en if summary_en else headline
        if pipeline.looks_english(target):
            return headline, summary_en, None
        self.stats["not_english"] += 1
        english = await self._translate(target)
        if english is None:
            # No sampler, a failed call, or a translation that came back in the
            # source language anyway. Keep the foreign text — a story the user
            # can still read beats no story — and mark it so the agent can say
            # the summary is untranslated rather than pass it off as English.
            self.stats["translate_failed"] += 1
            return headline, summary_en, "machine_translation:failed"
        # A repaired summary carries no marker: it IS English now, and the
        # `translated` counter already records that the repair ran.
        self.stats["translated"] += 1
        if not summary_en:
            return english, summary_en, None
        # Best-effort on the headline: a failure here leaves the original,
        # which is still paired with an English summary.
        return (await self._translate(headline)) or headline, english, None

    async def _translate(self, text: str) -> Optional[str]:
        """One narrow translate call. None when it is unavailable or unusable.

        Translation is a much easier task for a 7B-class local model than
        re-running the whole summary prompt, so the repair is a second, smaller
        call rather than a retry — and its output is re-checked, so a model that
        simply echoes the input cannot launder foreign text into the English
        field."""
        if not self._sampler.available():
            return None
        try:
            out = await self._sampler.sample(
                system=_TRANSLATE_SYSTEM, user=str(text),
                max_tokens=self._summary_max_tokens, temperature=0.0)
        except Exception:  # a bad repair call must never lose the summary
            log.exception("translate call failed")
            return None
        cleaned = _clean_translation(out)
        if not cleaned or not pipeline.looks_english(cleaned):
            return None
        return cleaned

    async def _notify_summary(self, payload: dict[str, Any]) -> None:
        """Fan out to every ``on_summary`` hook (sync or async) without ever
        letting one break summarizing. The matcher's hook is a coroutine (it
        may make its own relevance sampling call); plain callables still work.
        The event-ledger ingest registers beside alerts via ``on_summaries``."""
        if not self._on_summaries:
            return
        for hook in self._on_summaries:
            try:
                result = hook(payload)
                if inspect.isawaitable(result):
                    await result
            except Exception:  # one bad hook must not break summarizing
                log.exception("on_summary hook failed")

    async def _breaking_fallback(self, row: Any, pre: pipeline.PreScore,
                                 now: int, *, final: bool = True) -> str:
        """Archive a tier-1 item from its raw title when the model is absent.

        ``final=False`` posts the stand-in but leaves the article ``new`` —
        queued for the model, with the story_id set here marking the stand-in
        as already posted."""
        headline = row["title"] or "(untitled)"
        # Cluster by title tokens (entities need the gate) so 40 feeds echoing
        # one event still land on ONE story — and thus one gated alert — even
        # in model-less fallback mode.
        match = pipeline.cluster_match(
            entities=[], title_tokens=pipeline.tokenize(row["title"]),
            stories=self._cluster_candidates(now))
        story_id = (_row_get(row, "story_id") or match
                    or f"st_{row['id'][:20]}")
        self._store.update_article_score(
            row["id"], state="summarized" if final else "new",
            significance=pre.score,
            severity="critical", story_id=story_id, scored_at=now)
        members = self._refresh_story(story_id, now)
        self.stats["breaking_fallback"] += 1
        # Same repeat-throttle as the model path: a developing fallback story
        # re-records at most every resummarize window (the gate dedupes alerts
        # regardless; this just keeps the archive from filling with echoes).
        last = self._store.latest_summary_ts(story_id)
        if last is not None and now - last < self._resummarize:
            return "breaking_fallback"
        story = self._store.get_story(story_id)
        source_count = int(story["source_count"]) if story else 1
        first_seen = (story["first_ts"] if story else None) \
            or row["published"] or now
        sources = sorted({m["source"] for m in members if m["source"]}) \
            or [row["source"]]
        self._store.write_summary(
            story_id=story_id, headline_en=headline,
            summary_en=None, severity="critical",
            sources=sources, source_count=source_count,
            first_seen=first_seen, ts=now,
            topics=["machine_translation:none"])
        # The fallback IS the summary path when the bridge has no sampling
        # (no bridge sampling yet), so it must reach the alert matcher too — otherwise
        # "no model" silently means "no alerts ever". The matcher's own
        # relevance judge degrades with the sampler, so this stays LLM-free:
        # subject matching runs on the raw-title tokens.
        article = _first_article(members)
        if article is None and _row_get(row, "url"):
            article = _citation(row)
        await self._notify_summary({
            "story_id": story_id, "headline": headline, "summary": headline,
            "severity": "critical", "source_count": source_count,
            "source_group_count": self._group_count(sources),
            "entities": [], "topics": ["machine_translation:none"],
            "sources": sources,
            "article": article,
            "url": (article or {}).get("url"),
            "first_seen": first_seen})
        return "breaking_fallback"


# Minimum significance a gate severity implies, so a corroborated story's score
# reflects the model's read even if the cheap pre-score was modest.
_TIER_FLOOR = {"info": 0.5, "warning": 0.7, "critical": 0.9}


def _row_get(row: Any, key: str, default: Any = None) -> Any:
    """sqlite3.Row has no .get and raises IndexError on an absent (pre-migration)
    column — tolerate both so old DBs keep working."""
    try:
        return row[key]
    except (KeyError, IndexError):
        return default


def _load_json_list(value: Any) -> list[str]:
    import json
    if value is None:
        return []
    if isinstance(value, list):
        return [str(v) for v in value]
    try:
        data = json.loads(value)
    except (json.JSONDecodeError, ValueError, TypeError):
        return []
    return [str(v) for v in data] if isinstance(data, list) else []


def _first_article(members: list[Any]) -> Optional[dict[str, Any]]:
    """The story's citable article — the newest member that has a url — as a
    ``{title, source, url, published, published_at}`` dict. The alert pump
    appends this citation to the delivered alert verbatim (the exact article
    title, source name and publication date and time, never LLM-reproduced),
    so it must come from the article row itself."""
    for m in reversed(members):
        if _row_get(m, "url"):
            return _citation(m)
    return None


def _citation(row: Any) -> dict[str, Any]:
    """One article row as the citation an alert carries."""
    published = _row_get(row, "published")
    return {"title": _row_get(row, "title"),
            "source": _row_get(row, "source"),
            "url": str(_row_get(row, "url")),
            "published": published,
            "published_at": format_news_time(
                published, _row_get(row, "published_date_only"))}


def _summary_input(members: list[Any], *,
                   subjects: Optional[list[str]] = None) -> str:
    """Multi-source prompt body: each source's title (+ snippet) once.

    The NEWEST members, in date order: a story is re-summarized because an
    article just joined it, and a long-running cluster (a war, a trial) keeps
    absorbing new developments for up to two days. Its first dozen members say
    what the story was about when it opened; handing only those to the model
    made every re-summary restate the opening event, so the relevance score and
    the alert headline never saw what had actually just happened.

    ``subjects`` appends the numbered alert-subject list the reply's ``watches``
    array indexes into — the profile-rendered lines, not the user's raw
    phrases. Numbering is positional and shared with
    :func:`_extract_watch_relevance`, which is given the RAW subjects for the
    same positions, so the decoded keys are the wording the matcher looks up."""
    lines: list[str] = []
    for m in members[-_SUMMARY_MAX_MEMBERS:]:
        line = f"[{m['source']}] {m['title'] or ''}".strip()
        snippet = m["raw_summary"]
        if snippet:
            line += f" — {str(snippet)[:240]}"
        lines.append(line)
    if subjects:
        lines.append("")
        lines.append("alert subjects:")
        lines.extend(f"{i}: {s}" for i, s in enumerate(subjects))
    return "\n".join(lines)


def _relevance_input(headline: str, summary_en: Optional[str],
                     subjects: list[str]) -> str:
    """Prompt body for the standalone relevance backstop call."""
    lines = [f"story: {headline or ''}"]
    if summary_en and summary_en != headline:
        lines.append(f"details: {str(summary_en)[:600]}")
    lines.append("")
    lines.append("alert subjects:")
    lines.extend(f"{i}: {s}" for i, s in enumerate(subjects))
    return "\n".join(lines)


def _extract_watch_relevance(text: Optional[str],
                             subjects: list[str]) -> dict[str, float]:
    """Decode the reply's ``watches`` array into ``{subject casefold: score}``.

    Shape-tolerant in one direction only: anything unreadable yields ``{}``, so
    a confused model silences subject alerts rather than firing all of them.
    Accepts the documented ``{"i": n, "score": f}`` and the two shapes small
    models substitute — a bare index, and ``{"index"/"subject", ...}`` — because
    the alternative is dropping a correct judgement over punctuation. Scores are
    clamped to [0, 1]; a repeated subject keeps its highest score."""
    import json
    if not text or not subjects:
        return {}
    start, end = text.find("{"), text.rfind("}")
    if start == -1 or end <= start:
        return {}
    try:
        data = json.loads(text[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return {}
    raw = data.get("watches") if isinstance(data, dict) else None
    if not isinstance(raw, list):
        return {}
    by_subject = {s.casefold(): i for i, s in enumerate(subjects)}
    out: dict[str, float] = {}
    for item in raw:
        idx: Optional[int] = None
        score = 1.0
        if isinstance(item, bool):
            continue
        if isinstance(item, int):
            idx = item
        elif isinstance(item, str):
            token = item.strip()
            idx = int(token) if token.isdigit() else by_subject.get(
                token.casefold())
        elif isinstance(item, dict):
            key = item.get("i", item.get("index", item.get("subject")))
            if isinstance(key, bool):
                continue
            if isinstance(key, int):
                idx = key
            elif isinstance(key, str):
                token = key.strip()
                idx = int(token) if token.isdigit() else by_subject.get(
                    token.casefold())
            try:
                score = float(item.get("score", 1.0))
            except (TypeError, ValueError):
                score = 1.0
        if idx is None or not (0 <= idx < len(subjects)):
            continue
        low = subjects[idx].casefold()
        out[low] = max(out.get(low, 0.0), min(1.0, max(0.0, score)))
    return out


def _extract_summary_en(text: Optional[str]) -> Optional[str]:
    import json
    if not text:
        return None
    start, end = text.find("{"), text.rfind("}")
    if start == -1 or end <= start:
        return None
    try:
        data = json.loads(text[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return None
    val = data.get("summary_en") if isinstance(data, dict) else None
    return str(val).strip() if val else None


# Matched quote pairs a model wraps a bare translation in (straight, curly, and
# the guillemets/low-9 marks German and French models reach for).
_QUOTE_PAIRS = frozenset({
    ('"', '"'), ("'", "'"), ("\u201c", "\u201d"), ("\u2018", "\u2019"),
    ("\u00ab", "\u00bb"), ("\u201e", "\u201c"), ("\u201e", "\u201d"),
})


def _clean_translation(text: Optional[str]) -> Optional[str]:
    """Strip the wrappers a chatty model puts around a bare translation.

    Code fences, a leading ``Translation:``/``English:`` label, and matched
    surrounding quotes — anything left is returned verbatim. Deliberately does
    NOT try to salvage prose *about* the translation; the caller re-runs the
    English check on the result and discards whatever fails it."""
    if not text:
        return None
    out = str(text).strip()
    if out.startswith("```"):
        out = out.strip("`").strip()
        nl = out.find("\n")
        if nl != -1 and out[:nl].strip().lower() in ("", "text", "english"):
            out = out[nl + 1:]
    for label in ("translation:", "english translation:", "english:"):
        if out.lower().startswith(label):
            out = out[len(label):].strip()
            break
    if len(out) >= 2 and (out[0], out[-1]) in _QUOTE_PAIRS:
        out = out[1:-1].strip()
    return out or None


def _extract_events(text: Optional[str], cap: int) -> list[dict[str, Any]]:
    """Pull the summary reply's optional ``events`` array as a list of plain
    string-valued dicts. Shape-only: the ledger ingest hook does the
    deterministic semantic validation. Tolerant of a missing/garbage array —
    returns ``[]`` so a bad extraction never blocks the summary write."""
    import json
    if not text:
        return []
    start, end = text.find("{"), text.rfind("}")
    if start == -1 or end <= start:
        return []
    try:
        data = json.loads(text[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return []
    raw = data.get("events") if isinstance(data, dict) else None
    if not isinstance(raw, list):
        return []
    out: list[dict[str, Any]] = []
    for item in raw:
        if not isinstance(item, dict):
            continue
        out.append({k: ("" if v is None else str(v))
                    for k, v in item.items()
                    if k in ("type", "event_type", "actor", "action",
                             "target", "location", "occurred_start")})
        if len(out) >= max(1, int(cap)):
            break
    return out


__all__ = ["REPLY_MAX_TOKENS", "BudgetedSampler", "Sampler",
           "SamplingDispatcher", "SessionSampler"]
