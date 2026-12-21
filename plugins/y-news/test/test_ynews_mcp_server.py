# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""ynews server tests.

Two layers, matching the implementation:

* the :class:`NewsMcpService` methods directly (deterministic, fast);
* an in-process FastMCP ``list_tools`` + ``call_tool`` round-trip per tool —
  this exercises the real MCP dispatch + schema generation + structured result
  serialization without binding a socket.

``call_tool`` returns content blocks whose text is the JSON-serialized
structured result, so the helper below parses that back to a dict.
"""

from __future__ import annotations

import json
import sys
import threading
import time
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news.mcp_server import (  # noqa: E402
    NewsMcpService, build_server, load_instructions)
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000  # fixed epoch for deterministic timestamps


class _FakeSource:
    """A minimal NewsSource used to prove the registry/fan-out seam works."""

    def __init__(self, name, headlines):
        self.name = name
        self._headlines = headlines

    def headlines(self, *, topic=None, region=None, language="en", limit=20):
        return list(self._headlines)[:limit]


def _hl(hid, title, *, published, source="fake", region="US", language="en"):
    return {"id": hid, "title": title, "url": f"https://ex/{hid}",
            "source": source, "region": region, "language": language,
            "published": published, "summary": None}


def _svc(**kw):
    return NewsMcpService(clock=lambda: float(BASE), **kw)


# --- service methods ------------------------------------------------------

def test_news_status_skeleton():
    out = _svc().news_status()
    assert out["service"] == "ynews"
    assert out["up"] is True
    assert out["skeleton"] is True
    assert out["sources"] == 0
    assert out["source_names"] == []
    assert out["ts"] == BASE


def test_news_status_reports_the_model_not_just_the_channel():
    """A bound session with a dead model must not read as healthy."""
    svc = _svc()
    assert svc.news_status()["sampling"] is None  # no sampler wired (pipeline off)

    class _Sampler:
        def status(self):
            return {"session_live": True, "ready": False, "retry_in_secs": 30,
                    "consecutive_failures": 2,
                    "last_error": "RuntimeError: model completion failed",
                    "calls_today": 4, "calls_left_today": 96}

    svc.attach_sampler(_Sampler())
    out = svc.news_status()
    assert out["sampling"]["ready"] is False
    assert out["sampling"]["retry_in_secs"] == 30
    assert "model completion failed" in out["sampling"]["last_error"]


def test_news_status_survives_a_broken_sampler():
    class _Boom:
        def status(self):
            raise RuntimeError("nope")

    svc = _svc()
    svc.attach_sampler(_Boom())
    assert svc.news_status()["sampling"] == {"error": "nope"}
    assert svc.news_status()["up"] is True


def test_news_status_reports_registered_sources():
    svc = _svc()
    svc.add_source(_FakeSource("reuters-world", []))
    out = svc.news_status()
    assert out["skeleton"] is False
    assert out["sources"] == 1
    assert out["source_names"] == ["reuters-world"]


def test_add_source_is_idempotent_on_name():
    svc = _svc()
    svc.add_source(_FakeSource("dup", []))
    svc.add_source(_FakeSource("dup", []))
    assert svc.source_names == ["dup"]


def test_news_headlines_empty_without_sources():
    out = _svc().news_headlines(topic="climate", region="EU")
    assert out["count"] == 0
    assert out["headlines"] == []
    assert out["topic"] == "climate" and out["region"] == "EU"
    assert out["language"] == "en"
    assert out["sources_queried"] == []
    assert out["errors"] == []


def test_news_headlines_merges_and_sorts_newest_first():
    svc = _svc()
    svc.add_source(_FakeSource("a", [_hl("a1", "old", published=BASE - 100)]))
    svc.add_source(_FakeSource("b", [_hl("b1", "new", published=BASE - 1,
                                         source="b")]))
    out = svc.news_headlines(limit=10)
    assert out["count"] == 2
    assert [h["id"] for h in out["headlines"]] == ["b1", "a1"]  # newest first
    assert out["sources_queried"] == ["a", "b"]


def test_news_headlines_caps_to_limit():
    many = [_hl(f"h{i}", f"t{i}", published=BASE - i) for i in range(50)]
    svc = _svc()
    svc.add_source(_FakeSource("a", many))
    out = svc.news_headlines(limit=5)
    assert out["count"] == 5
    assert len(out["headlines"]) == 5


def test_news_headlines_survives_a_failing_source():
    class Boom:
        name = "boom"
        def headlines(self, **kw):
            raise RuntimeError("upstream down")

    svc = _svc()
    svc.add_source(Boom())
    svc.add_source(_FakeSource("ok", [_hl("ok1", "fine", published=BASE)]))
    out = svc.news_headlines()
    assert out["count"] == 1
    assert out["headlines"][0]["id"] == "ok1"
    assert out["errors"] == [{"source": "boom", "error": "upstream down"}]


def test_news_headlines_notes_the_english_rule_on_non_english_rows():
    # news_headlines serves RAW feed rows, so a de/fr/es item reaches the model
    # in its source language. A rule carried in the tool result (not just the
    # persona) is what actually lands on a small model — same reasoning as the
    # empty-topic note beside it.
    svc = _svc()
    svc.add_source(_FakeSource("tagesschau", [
        _hl("de1", "Anschlag auf Hafenstadt", published=BASE,
            source="tagesschau", region="DE", language="de")]))
    out = svc.news_headlines()
    assert out["count"] == 1
    assert "English" in out["note"]


def test_news_headlines_has_no_translate_note_for_english_only_rows():
    svc = _svc()
    svc.add_source(_FakeSource("bbc", [_hl("en1", "Strike on port city",
                                           published=BASE)]))
    assert "note" not in svc.news_headlines()


def test_archive_headlines_carry_the_pipeline_english_headline(tmp_path):
    # The gate's English rendering lives on the article row; without serving it
    # every non-English archive row reached the user untranslated.
    with Store(tmp_path / "news.db") as st:
        st.write_articles([_hl("de1", "Anschlag auf Hafenstadt",
                               published=BASE, source="tagesschau",
                               region="DE", language="de")], fetched=BASE)
        st.update_article_score("de1", state="scored", significance=0.9,
                                headline_en="Attack on port city")
        svc = NewsMcpService(store=st, clock=lambda: float(BASE))
        out = svc.news_headlines(language="de")
    assert out["archive"] is True and out["count"] == 1
    row = out["headlines"][0]
    assert row["title"] == "Anschlag auf Hafenstadt"   # original kept
    assert row["headline_en"] == "Attack on port city"
    assert "English" in out["note"]


# --- news_wait_alert (long-poll) -----------------------------------------

@pytest.mark.asyncio
async def test_news_wait_alert_times_out_empty():
    svc = NewsMcpService()  # real wall clock; nothing pushes an alert
    out = await svc.news_wait_alert(timeout=1)
    assert out["timed_out"] is True
    assert out["count"] == 0
    assert out["findings"] == []


@pytest.mark.asyncio
async def test_news_wait_alert_returns_on_pushed_alert():
    import asyncio

    svc = NewsMcpService()
    waiter = asyncio.create_task(svc.news_wait_alert(timeout=5))
    await asyncio.sleep(0.1)  # let it capture the cursor and start polling
    svc.push_alert({"id": "x1", "severity": "critical",
                    "summary": "breaking: something happened"})
    out = await asyncio.wait_for(waiter, timeout=3.0)
    assert out["timed_out"] is False
    assert out["count"] == 1
    assert out["findings"][0]["summary"] == "breaking: something happened"
    # internal cursor field is stripped from the wire payload
    assert not any(k.startswith("_") for k in out["findings"][0])


@pytest.mark.asyncio
async def test_news_wait_alert_does_not_park_the_event_loop():
    """The lease must run off-loop.

    lease_alerts opens a write transaction, and news_wait_alert is the one MCP
    entry point build_server does NOT wrap in asyncio.to_thread (it has to
    stay async to long-poll). Running it inline parked the event loop — and
    with it the collector's node polling and every other MCP request — on
    blocking SQLite for as long as the write lock was held.
    """
    import asyncio

    class _SlowStore:
        """Stands in for a contended BEGIN IMMEDIATE."""

        def lease_alerts(self, **kwargs):
            time.sleep(0.9)
            return []

        def ack_alerts(self, **kwargs):
            return 0

    svc = NewsMcpService(store=_SlowStore())
    beats: list[float] = []

    async def ticker():
        while True:
            await asyncio.sleep(0.01)
            beats.append(time.monotonic())

    beat = asyncio.create_task(ticker())
    try:
        out = await svc.news_wait_alert(timeout=2, consumer_id="pump")
    finally:
        beat.cancel()

    assert out["timed_out"] is True
    # The LONGEST silence, not the tick total: the poll interval between
    # leases keeps the average healthy either way, so only the largest gap
    # shows a stall. Inline, every lease froze the loop for the full 0.9s.
    assert len(beats) > 10
    worst = max(b - a for a, b in zip(beats, beats[1:]))
    assert worst < 0.5, f"event loop stalled for {worst:.2f}s during a lease"


@pytest.mark.asyncio
async def test_push_alert_wakes_a_parked_long_poll_at_once():
    """push_alert signals the waiter instead of letting it sleep out the
    poll interval — up to _ALERT_POLL_SECS of added delivery latency."""
    import asyncio

    svc = NewsMcpService()
    waiter = asyncio.create_task(svc.news_wait_alert(timeout=30))
    await asyncio.sleep(0.05)  # let it park in _wait_for_alert
    started = time.monotonic()
    svc.push_alert({"id": "x1", "severity": "critical", "summary": "now"})
    out = await asyncio.wait_for(waiter, timeout=5.0)
    elapsed = time.monotonic() - started

    assert out["count"] == 1
    assert elapsed < 0.2, f"waited {elapsed:.3f}s for a signalled alert"


@pytest.mark.asyncio
async def test_news_wait_alert_honors_severity_min():
    svc = NewsMcpService()
    svc.push_alert({"id": "info1", "severity": "info", "summary": "minor"})
    # an info alert is below the warning floor → still times out
    out = await svc.news_wait_alert(timeout=1, severity_min="warning")
    assert out["timed_out"] is True


@pytest.mark.asyncio
async def test_news_wait_alert_drains_already_queued_alerts():
    svc = NewsMcpService()
    svc.push_alert({"id": "queued", "severity": "warning", "summary": "queued"})
    out = await svc.news_wait_alert(timeout=1)
    assert out["timed_out"] is False
    assert [item["id"] for item in out["findings"]] == ["queued"]
    assert svc.news_status()["pending_alerts"] == 0


def test_push_alert_suppresses_exact_duplicate_headline():
    # Two story_ids that clustering split into one real event: identical headline
    # (and delivery target), so only the first should reach the queue.
    svc = NewsMcpService()
    svc.push_alert({"id": "st1:global:1", "severity": "critical",
                    "headline": "Strike on Isfahan", "summary": "one", "ts": 100})
    svc.push_alert({"id": "st2:global:1", "severity": "critical",
                    "headline": "Strike on Isfahan", "summary": "two", "ts": 101})
    assert svc.news_status()["pending_alerts"] == 1


def test_push_alert_dedup_is_whitespace_and_case_insensitive():
    svc = NewsMcpService()
    svc.push_alert({"id": "a", "severity": "warning",
                    "headline": "Strike on Isfahan", "ts": 100})
    svc.push_alert({"id": "b", "severity": "warning",
                    "headline": "  strike   on   ISFAHAN ", "ts": 101})
    assert svc.news_status()["pending_alerts"] == 1


def test_push_alert_keeps_same_headline_for_distinct_sessions():
    # Two users watching the same subject each deserve their own alert.
    svc = NewsMcpService()
    svc.push_alert({"id": "a", "severity": "warning", "headline": "Quake in Peru",
                    "session_id": "sessA", "ts": 100})
    svc.push_alert({"id": "b", "severity": "warning", "headline": "Quake in Peru",
                    "session_id": "sessB", "ts": 101})
    assert svc.news_status()["pending_alerts"] == 2


def test_push_alert_keeps_global_and_subject_for_same_headline():
    # A breaking (global/broadcast) alert and a per-session subject match for the
    # same story are distinct deliveries, as they are today.
    svc = NewsMcpService()
    svc.push_alert({"id": "brk", "severity": "critical", "headline": "Big news",
                    "session_id": "global", "ts": 100})
    svc.push_alert({"id": "subj", "severity": "critical", "headline": "Big news",
                    "session_id": "sessA", "ts": 101})
    assert svc.news_status()["pending_alerts"] == 2


def test_push_alert_allows_repage_after_window():
    # A legitimate escalation re-page (always >= cooldown, well past the dedup
    # window) of the same headline must still be delivered.
    svc = NewsMcpService()
    svc.push_alert({"id": "a", "severity": "warning", "headline": "Ongoing",
                    "ts": 100})
    svc.push_alert({"id": "b", "severity": "critical", "headline": "Ongoing",
                    "ts": 100 + 301})
    assert svc.news_status()["pending_alerts"] == 2


@pytest.mark.asyncio
async def test_news_wait_alert_rejects_unknown_severity():
    svc = NewsMcpService()
    with pytest.raises(ValueError, match="severity_min"):
        await svc.news_wait_alert(timeout=1, severity_min="urgent")


def test_sampling_session_ignores_non_sampling_alert_clients():
    class _Session:
        def __init__(self, capable):
            self.capable = capable

        def check_client_capability(self, capability):
            return self.capable

    svc = NewsMcpService()
    alert_client = _Session(False)
    interactive = _Session(True)
    svc.note_session(alert_client)
    assert svc.current_session() is None
    svc.note_session(interactive)
    assert svc.current_session() is interactive
    # A later news_wait_alert call's non-sampling session cannot displace it.
    svc.note_session(alert_client)
    assert svc.current_session() is interactive
    svc.clear_session(alert_client)  # stale invalidation is also harmless
    assert svc.current_session() is interactive
    svc.clear_session(interactive)
    assert svc.current_session() is None


# --- news_watch (subject subscriptions) -----------------------------------

class _FakeSampler:
    """Sampler stub: returns a canned keyword JSON (or None to force fallback)."""

    def __init__(self, text):
        self._text = text
        self.calls = 0

    def available(self):
        return self._text is not None

    async def sample(self, *, system, user, max_tokens, temperature):
        self.calls += 1
        return self._text


@pytest.fixture
def watch_store(tmp_path):
    with Store(tmp_path / "news.db") as st:
        yield st


@pytest.mark.asyncio
async def test_durable_wait_scopes_targeted_alerts_to_declared_sessions(
        watch_store):
    svc = NewsMcpService(store=watch_store, breaking_scope="all")
    svc.push_alert({"id": "private", "severity": "warning",
                    "summary": "s1 only", "session_id": "s1"})
    svc.push_alert({"id": "broadcast", "severity": "critical",
                    "summary": "all sessions"})

    legacy = await svc.news_wait_alert(timeout=1)
    assert [item["id"] for item in legacy["findings"]] == ["broadcast"]

    scoped = await svc.news_wait_alert(
        timeout=1, consumer_id="pump", session_ids=["s1"])
    assert {item["id"] for item in scoped["findings"]} == {
        "private", "broadcast"}
    ack = svc.news_ack_alert(
        "pump", [item["alert_id"] for item in scoped["findings"]])
    assert ack == {"acked": 2}


@pytest.mark.asyncio
async def test_news_status_reports_durable_backlog(watch_store):
    # In store mode the in-memory _alerts list is always empty, so the backlog
    # must come from the outbox — otherwise a stalled pump hides behind a 0.
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    svc.push_alert({"id": "a", "severity": "warning", "headline": "One",
                    "summary": "one", "ts": int(BASE)})
    svc.push_alert({"id": "b", "severity": "critical", "headline": "Two",
                    "summary": "two", "ts": int(BASE)})
    status = svc.news_status()
    assert status["pending_alerts"] == 2
    assert status["alert_backlog"]["total"] == 2
    assert status["alert_backlog"]["undelivered"] == 2
    assert status["alert_backlog"]["oldest_undelivered_age_secs"] == 0

    # Draining (lease + ack) clears the undelivered backlog; the row is retained
    # in the outbox until pruned, so total stays 2 while undelivered goes to 0.
    leased = await svc.news_wait_alert(
        timeout=1, consumer_id="pump", session_ids=[])
    svc.news_ack_alert("pump", [f["alert_id"] for f in leased["findings"]])
    status = svc.news_status()
    assert status["pending_alerts"] == 0
    assert status["alert_backlog"]["undelivered"] == 0
    assert status["alert_backlog"]["total"] == 2


@pytest.mark.asyncio
async def test_news_watch_add_stores_the_subject_verbatim(watch_store):
    """No keyword extraction, so no sampling call: the subject is free-form
    natural language and the summarizer scores stories against it."""
    sampler = _FakeSampler('{"keywords": ["Iran", "IRGC", "Tehran"]}')
    svc = NewsMcpService(store=watch_store, sampler=sampler,
                         clock=lambda: float(BASE))
    out = await svc.news_watch(
        "add", subject="anything that could move oil prices",
        session_id="sess-A")
    assert out["ok"] is True and out["action"] == "add"
    assert sampler.calls == 0
    assert "keywords" not in out
    listed = await svc.news_watch("list", session_id="sess-A")
    assert listed["count"] == 1
    assert listed["watches"][0]["subject"] == \
        "anything that could move oil prices"
    assert listed["watches"][0]["relevance_min"] is None   # config default


@pytest.mark.asyncio
async def test_news_watch_add_accepts_a_per_watch_relevance_floor(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    out = await svc.news_watch("add", subject="iran war", session_id="sess-A",
                               relevance_min=0.85)
    assert out["relevance_min"] == 0.85
    listed = await svc.news_watch("list", session_id="sess-A")
    assert listed["watches"][0]["relevance_min"] == 0.85
    # Re-adding without one preserves it, like severity_min.
    await svc.news_watch("add", subject="iran war", session_id="sess-A")
    listed = await svc.news_watch("list", session_id="sess-A")
    assert listed["watches"][0]["relevance_min"] == 0.85


@pytest.mark.asyncio
async def test_news_watch_rejects_an_out_of_range_relevance_floor(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    with pytest.raises(ValueError):
        await svc.news_watch("add", subject="iran war", session_id="s",
                             relevance_min=1.5)


@pytest.mark.asyncio
async def test_news_watch_add_is_idempotent_per_subject(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    a = await svc.news_watch("add", subject="iran war", session_id="s")
    # Re-adding the same subject (any case/spacing) updates, never duplicates.
    b = await svc.news_watch("add", subject="  Iran War ", session_id="s")
    assert b["updated"] is True
    assert b["watch_id"] == a["watch_id"]
    listed = await svc.news_watch("list", session_id="s")
    assert listed["count"] == 1


@pytest.mark.asyncio
async def test_news_watch_severity_update_and_preserve(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    await svc.news_watch("add", subject="iran war", session_id="s")
    # Bump the floor to critical — updates the same watch.
    up = await svc.news_watch("add", subject="iran war",
                              severity_min="critical", session_id="s")
    assert up["updated"] is True and up["severity_min"] == "critical"
    # Re-adding WITHOUT a severity word must not wipe the floor back to none.
    keep = await svc.news_watch("add", subject="iran war", session_id="s")
    assert keep["severity_min"] == "critical"
    listed = await svc.news_watch("list", session_id="s")
    assert listed["count"] == 1
    assert listed["watches"][0]["severity_min"] == "critical"


@pytest.mark.asyncio
async def test_news_watch_expires_becomes_absolute_deadline(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    out = await svc.news_watch("add", subject="x", expires=3600,
                               session_id="sess-A")
    assert out["expires_at"] == BASE + 3600


@pytest.mark.asyncio
async def test_news_watch_list_and_remove_are_session_scoped(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    a = await svc.news_watch("add", subject="iran", session_id="sess-A")
    await svc.news_watch("add", subject="markets", session_id="sess-B")
    # sess-A only sees its own watch.
    listed = await svc.news_watch("list", session_id="sess-A")
    assert [w["subject"] for w in listed["watches"]] == ["iran"]
    # sess-B cannot remove sess-A's watch.
    denied = await svc.news_watch("remove", watch_id=a["watch_id"],
                                  session_id="sess-B")
    assert denied["removed"] is False
    ok = await svc.news_watch("remove", watch_id=a["watch_id"],
                              session_id="sess-A")
    assert ok["removed"] is True


@pytest.mark.asyncio
async def test_news_watch_writes_off_the_event_loop(watch_store):
    """Its SQLite writes run on a worker thread like every other tool's, so a
    write waiting out busy_timeout cannot park the collector and the server."""
    loop_thread = threading.get_ident()
    writers = []
    add_watch = watch_store.add_watch

    def recording_add_watch(**kwargs):
        writers.append(threading.get_ident())
        return add_watch(**kwargs)

    watch_store.add_watch = recording_add_watch
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    out = await svc.news_watch("add", subject="iran war", session_id="s")
    assert out["ok"] is True
    assert writers and loop_thread not in writers


@pytest.mark.asyncio
async def test_news_watch_validates_action_and_subject(watch_store):
    svc = NewsMcpService(store=watch_store, clock=lambda: float(BASE))
    with pytest.raises(ValueError, match="subject"):
        await svc.news_watch("add", session_id="s")
    with pytest.raises(ValueError, match="severity_min"):
        await svc.news_watch("add", subject="x", severity_min="urgent",
                             session_id="s")
    with pytest.raises(ValueError, match="action"):
        await svc.news_watch("frobnicate", session_id="s")


@pytest.mark.asyncio
async def test_news_watch_round_trip_over_mcp(watch_store):
    svc = NewsMcpService(store=watch_store)
    mcp = build_server(svc)
    added = _parse(await mcp.call_tool(
        "news_watch", {"action": "add", "subject": "iran war",
                       "session_id": "sess-A"}))
    assert added["ok"] is True
    listed = _parse(await mcp.call_tool(
        "news_watch", {"action": "list", "session_id": "sess-A"}))
    assert listed["count"] == 1


# --- in-process MCP round-trip (tools/list + tools/call) ------------------

def _parse(call_result) -> dict:
    if isinstance(call_result, tuple):
        content, structured = call_result
        if structured is not None:
            return structured
        return json.loads(content[0].text)
    return json.loads(call_result[0].text)


@pytest.mark.asyncio
async def test_tools_list_exposes_all_tools():
    mcp = build_server(_svc())
    assert mcp.name == "ynews"
    tools = await mcp.list_tools()
    names = {t.name for t in tools}
    assert names == {"news_status", "news_headlines", "news_wait_alert",
                     "news_ack_alert", "news_watch"}
    for t in tools:
        assert t.description
        assert isinstance(t.inputSchema, dict)
        assert isinstance(t.outputSchema, dict)
    headlines = next(t for t in tools if t.name == "news_headlines")
    props = headlines.inputSchema.get("properties", {})
    assert {"topic", "region", "language", "limit"} <= set(props)
    wait_alert = next(t for t in tools if t.name == "news_wait_alert")
    assert {"timeout", "severity_min", "consumer_id", "session_ids", "limit"} \
        <= set(wait_alert.inputSchema.get("properties", {}))
    ack_alert = next(t for t in tools if t.name == "news_ack_alert")
    assert {"consumer_id", "alert_ids"} <= set(
        ack_alert.inputSchema.get("properties", {}))
    watch = next(t for t in tools if t.name == "news_watch")
    wprops = watch.inputSchema.get("properties", {})
    assert {"action", "subject", "severity_min", "expires", "watch_id",
            "session_id"} <= set(wprops)


@pytest.mark.asyncio
async def test_tools_call_each_tool_returns_structured():
    # Real wall clock here (not the pinned BASE clock): news_wait_alert's
    # deadline loop needs time to actually advance to reach its 1s timeout.
    mcp = build_server(NewsMcpService())

    status = _parse(await mcp.call_tool("news_status", {}))
    assert status["service"] == "ynews" and status["up"] is True

    heads = _parse(await mcp.call_tool("news_headlines", {"topic": "world"}))
    assert heads["headlines"] == []

    alert = _parse(await mcp.call_tool("news_wait_alert", {"timeout": 1}))
    assert alert["timed_out"] is True and alert["count"] == 0


@pytest.mark.asyncio
async def test_tool_call_does_not_block_event_loop():
    """A slow (blocking) tool must not freeze the event loop.

    The build_server wrappers offload sync methods to a worker thread, so a
    background heartbeat keeps ticking while the tool blocks.
    """
    import asyncio

    svc = _svc()
    svc.add_source(_FakeSource("slow", [_hl("s1", "t", published=BASE)]))
    real = svc.news_headlines
    svc.news_headlines = lambda *a, **k: (time.sleep(0.4) or real(*a, **k))
    mcp = build_server(svc)

    ticks = 0

    async def heartbeat():
        nonlocal ticks
        while True:
            await asyncio.sleep(0.02)
            ticks += 1

    hb = asyncio.create_task(heartbeat())
    try:
        out = _parse(await mcp.call_tool("news_headlines", {}))
    finally:
        hb.cancel()
    assert out["count"] == 1
    assert ticks >= 5, f"event loop was blocked (only {ticks} heartbeats)"


# --- served instructions (persona) ----------------------------------------

def test_load_instructions_reads_skills_ynews_prompt(tmp_path):
    overlay = tmp_path / "prompts.json"
    overlay.write_text(json.dumps(
        {"skills": {"ynews": {"system_prompt": "FILE_PERSONA"}}}))
    assert load_instructions(overlay) == "FILE_PERSONA"

    assert load_instructions(tmp_path / "absent.json") is None
    bad = tmp_path / "bad.json"
    bad.write_text("{not json")
    assert load_instructions(bad) is None
    blank = tmp_path / "blank.json"
    blank.write_text(json.dumps({"skills": {"ynews": {"system_prompt": "  "}}}))
    assert load_instructions(blank) is None


def test_build_server_serves_instructions():
    from y_news.mcp_server import _PERSONA

    assert build_server(_svc(), instructions="FILE_PERSONA").instructions == \
        "FILE_PERSONA"
    assert build_server(_svc()).instructions == _PERSONA
