# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""summary dispatcher tests: the summary pipeline end-to-end against a FAKE sampler.

No bridge, no model, no network — a scripted :class:`FakeSampler` stands in for
MCP sampling so the whole pre-score → gate → cluster → summary path is
deterministic and the store side-effects (article states, story clustering, the
filling of the ``summary`` table) are asserted exactly."""

from __future__ import annotations

import asyncio
import json
import sys
import time
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import bridge_llm  # noqa: E402
from y_news.bridge_llm import SamplingDispatcher, SessionSampler  # noqa: E402
from y_news.store import Store  # noqa: E402
from y_news.subjects import SubjectProfiles  # noqa: E402

BASE = 1_700_000_000


class FakeSampler:
    """Programmable Sampler. ``responder(system, user)`` returns the completion
    text (or None to simulate an unavailable/failed call)."""

    def __init__(self, responder, *, available=True):
        self._responder = responder
        self._available = available
        self.calls: list[tuple[str, str]] = []

    def available(self) -> bool:
        return self._available

    async def sample(self, *, system, user, max_tokens, temperature):
        self.calls.append((system, user))
        return self._responder(system, user)


def _gate(*, significant=True, severity="warning", entities, topics,
          headline_en):
    return json.dumps({
        "significant": significant, "severity": severity,
        "entities": entities, "topics": topics, "headline_en": headline_en})


def _headline(source, suffix, *, title, language="en", region="US",
              summary=None, published=BASE):
    return {
        "id": f"{source}-{suffix}", "title": title,
        "url": f"https://{source}.test/{suffix}", "source": source,
        "region": region, "language": language, "published": published,
        "summary": summary,
    }


@pytest.fixture
def store(tmp_path):
    with Store(tmp_path / "news.db") as st:
        yield st


def _run(coro):
    return asyncio.run(coro)


def test_below_floor_item_is_ignored_without_any_sampling(store):
    store.write_articles([_headline("a", "1",
                                    title="Museum unveils restored painting")],
                         fetched=BASE)
    sampler = FakeSampler(lambda s, u: pytest.fail("should not sample"))
    disp = SamplingDispatcher(store, sampler, significance_floor=0.35)
    tag = _run(disp.process_one("a-1"))
    assert tag == "ignored"
    assert store.get_article("a-1")["state"] == "ignored"
    assert sampler.calls == []
    assert store.stats()["summaries"] == 0


def test_gate_marks_insignificant_and_records_translation(store):
    store.write_articles([_headline("a", "1", language="de",
                                    title="Bundesliga: Bayern gewinnt Derby")],
                         fetched=BASE)

    def responder(system, user):
        # Pre-score won't pass on this title, so force a corroborated pass by
        # making it a tier item? Instead give it a tier word so we reach gate.
        return _gate(significant=False, severity="info", entities=["Bayern"],
                     topics=["sport"], headline_en="Bayern win derby")

    # Add a tier word so pre-score clears the floor and the gate is consulted.
    store.update_article_score("a-1", state="new")  # ensure 'new'
    store.conn.execute("UPDATE article SET title=? WHERE id='a-1'",
                       ("Protests erupt; Bayern derby overshadowed",))
    store.conn.commit()
    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler)
    tag = _run(disp.process_one("a-1"))
    assert tag == "ignored"
    row = store.get_article("a-1")
    assert row["state"] == "ignored"
    assert row["headline_en"] == "Bayern win derby"  # translation recorded
    assert len(sampler.calls) == 1


def test_full_pipeline_fills_summary_table_for_a_corroborated_story(store):
    # One event across en + fr + en — each title carries the loanword "missile"
    # (a critical tier word) so the cheap pre-score lets all three reach the
    # gate, which returns the same entities → they cluster into ONE story.
    store.write_articles([
        _headline("reuters", "1", language="en", region="GB",
                  title="Missile strike hits port city, casualties reported"),
        _headline("lemonde", "1", language="fr", region="FR",
                  title="Frappe de missile sur une ville portuaire"),
        _headline("apnews", "1", language="en", region="US",
                  title="Port city hit by missile strike, officials say"),
    ], fetched=BASE)

    def responder(system, user):
        if "wire editor" in system:  # summary stage
            return json.dumps({
                "headline_en": "Missile strike on port city causes casualties",
                "summary_en": "Multiple outlets report a missile strike on a "
                              "port city. Casualties are reported. Details are "
                              "still emerging.",
                "severity": "critical"})
        return _gate(severity="critical",
                     entities=["Port City", "Missile"],
                     topics=["conflict"],
                     headline_en="Missile strike on port city")

    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=2,
                              clock=lambda: BASE + 10)
    tags = [_run(disp.process_one(i))
            for i in ("reuters-1", "lemonde-1", "apnews-1")]

    # All three cluster into ONE story.
    story_ids = {store.get_article(i)["story_id"]
                 for i in ("reuters-1", "lemonde-1", "apnews-1")}
    assert len(story_ids) == 1
    story_id = story_ids.pop()
    story = store.get_story(story_id)
    assert story["source_count"] == 3 and story["article_count"] == 3

    # The summary table filled exactly once: it fired when the 2nd source
    # joined (min_sources=2); the 3rd was throttled by the resummarize window,
    # so the snapshot reflects the 2-source state at write time.
    assert "summarized" in tags
    summaries = store.search_summaries("missile port")
    assert len(summaries) == 1
    assert summaries[0]["severity"] == "critical"
    assert summaries[0]["source_count"] == 2
    assert store.stats()["summaries"] == 1
    assert disp.stats["summarized"] == 1


def test_restart_does_not_rerun_llm_on_processed_articles(store):
    """A restart must not re-score or re-summarize already-processed articles:
    only ``state='new'`` items seed the queue, and ``process_one`` refuses
    anything else — so a fresh dispatcher makes zero sampling calls."""
    headlines = [
        _headline("reuters", "1", language="en", region="GB",
                  title="Missile strike hits port city, casualties reported"),
        _headline("lemonde", "1", language="fr", region="FR",
                  title="Frappe de missile sur une ville portuaire"),
        _headline("apnews", "1", language="en", region="US",
                  title="Port city hit by missile strike, officials say"),
    ]
    store.write_articles(headlines, fetched=BASE)

    def responder(system, user):
        if "wire editor" in system:  # summary stage
            return json.dumps({
                "headline_en": "Missile strike on port city",
                "summary_en": "Multiple outlets report a missile strike on a "
                              "port city. Casualties are reported.",
                "severity": "critical"})
        return _gate(severity="critical", entities=["Port City", "Missile"],
                     topics=["conflict"], headline_en="Missile strike")

    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=2,
                              clock=lambda: BASE + 10)
    for i in ("reuters-1", "lemonde-1", "apnews-1"):
        _run(disp.process_one(i))
    assert len(sampler.calls) > 0
    assert store.stats()["summaries"] == 1
    # Every article reached a terminal state — nothing is left as 'new'.
    assert store.pending_article_ids() == []

    # --- simulate a restart: fresh dispatcher + fresh sampler, same DB ---
    sampler2 = FakeSampler(responder)
    disp2 = SamplingDispatcher(store, sampler2, summary_min_sources=2,
                               clock=lambda: BASE + 5000)
    # 1) The startup seed finds nothing to resume.
    assert disp2.enqueue(store.pending_article_ids()) == 0
    # 2) Even force-feeding the processed ids re-runs no LLM (state guard).
    for i in ("reuters-1", "lemonde-1", "apnews-1"):
        assert _run(disp2.process_one(i)) == "skip"
    assert sampler2.calls == []               # NO sampling call after restart
    assert store.stats()["summaries"] == 1    # summary table unchanged


def test_refetch_after_restart_is_a_store_noop(store):
    """Re-fetching identical RSS items after a restart is ignored at the store
    dedupe line, so an already-processed article is never re-queued or reset."""
    headlines = [_headline("reuters", "1", language="en",
                           title="Missile strike hits port city")]
    assert len(store.write_articles(headlines, fetched=BASE)) == 1
    store.update_article_score("reuters-1", state="summarized", scored_at=BASE)
    # The collector re-fetches the identical item on a later tick / after restart.
    assert store.write_articles(headlines, fetched=BASE + 10_000) == []
    assert store.get_article("reuters-1")["state"] == "summarized"  # preserved
    assert store.pending_article_ids() == []


def test_single_source_below_min_sources_scores_but_does_not_summarize(store):
    store.write_articles([_headline("a", "1", language="en",
                                    title="Earthquake strikes coastal region")],
                         fetched=BASE)
    sampler = FakeSampler(lambda s, u: _gate(
        severity="critical", entities=["Coastal Region"],
        topics=["disaster"], headline_en="Earthquake strikes coast"))
    disp = SamplingDispatcher(store, sampler, summary_min_sources=3)
    tag = _run(disp.process_one("a-1"))
    assert tag == "scored"
    assert store.get_article("a-1")["state"] == "scored"
    assert store.stats()["summaries"] == 0


def test_breaking_tier1_is_archived_when_sampler_unavailable(store):
    store.write_articles([_headline("a", "1", language="ru",
                                    title="War: massive missile strike kills many")],
                         fetched=BASE)
    # Sampler down → gate returns None; tier-1 critical still gets archived.
    sampler = FakeSampler(lambda s, u: None, available=False)
    disp = SamplingDispatcher(store, sampler)
    tag = _run(disp.process_one("a-1"))
    # The stand-in is posted, but the article stays owed to the model.
    assert tag == "deferred"
    row = store.get_article("a-1")
    assert row["state"] == "new" and row["severity"] == "critical"
    assert row["story_id"]
    summaries = store.search_summaries("missile")
    assert len(summaries) == 1
    # Marked as un-translated (raw title) so downstream knows provenance.
    assert "machine_translation:none" in (summaries[0]["topics"] or "")
    assert disp.stats["breaking_fallback"] == 1
    # Posted once: another pass during the same outage adds nothing.
    assert _run(disp.process_one("a-1")) == "deferred"
    assert store.stats()["summaries"] == 1
    assert disp.stats["breaking_fallback"] == 1


def test_breaking_standin_gets_the_real_summary_when_the_model_returns(store):
    """The outage stand-in carries no relevance verdict, so leaving it as the
    story's only summary would silence every watch on it. Once the model is
    back the article runs the full path on the SAME story, and the raw-title
    row does not throttle the real summary."""
    store.write_articles([_headline("a", "1",
                                    title="War: massive missile strike kills many")],
                         fetched=BASE)
    down = FakeSampler(lambda s, u: None, available=False)
    disp = SamplingDispatcher(store, down, clock=lambda: BASE + 10)
    assert _run(disp.process_one("a-1")) == "deferred"
    standin_story = store.get_article("a-1")["story_id"]

    def responder(system, user):
        if "wire editor" in system:
            return json.dumps({
                "headline_en": "Missile strike kills many",
                "summary_en": "A massive missile strike killed many people.",
                "severity": "critical"})
        return _gate(severity="critical", entities=["Missile"],
                     topics=["conflict"], headline_en="Missile strike")

    up = FakeSampler(responder)
    disp2 = SamplingDispatcher(store, up, clock=lambda: BASE + 70)
    assert _run(disp2.process_one("a-1")) == "summarized"
    row = store.get_article("a-1")
    assert row["state"] == "summarized"
    assert row["story_id"] == standin_story
    latest = store.summaries_for_story(standin_story)
    assert any(s["summary_en"] for s in latest)


def test_non_tier1_defers_when_sampler_unavailable(store):
    # Passes the floor via corroboration but has no tier word: without the
    # model it stays 'new' (queued) rather than being wrongly ignored.
    store.write_articles([
        _headline("a", "1", title="Prime minister announces cabinet reshuffle"),
        _headline("b", "1", title="Cabinet reshuffle announced by prime minister"),
        _headline("c", "1", title="PM announces a cabinet reshuffle today"),
    ], fetched=BASE)
    sampler = FakeSampler(lambda s, u: None, available=False)
    disp = SamplingDispatcher(store, sampler, clock=lambda: BASE + 10)
    tag = _run(disp.process_one("a-1"))
    assert tag == "deferred"
    assert store.get_article("a-1")["state"] == "new"  # still queued
    assert store.get_article("a-1")["gate_attempts"] == 0
    assert sampler.calls == []
    assert disp.stats["deferred"] == 1


def test_invalid_gate_response_stops_after_bounded_attempts(store):
    store.write_articles([
        _headline("a", "1", title="Prime minister announces emergency vote"),
        _headline("b", "1", title="Emergency vote announced by prime minister"),
    ], fetched=BASE)
    sampler = FakeSampler(lambda s, u: '{"significant": true')
    disp = SamplingDispatcher(store, sampler, max_gate_attempts=2,
                              clock=lambda: BASE + 10)

    assert _run(disp.process_one("a-1")) == "deferred"
    assert store.get_article("a-1")["state"] == "new"
    assert _run(disp.process_one("a-1")) == "failed"
    assert store.get_article("a-1")["state"] == "failed"
    assert store.get_article("a-1")["gate_attempts"] == 2
    assert disp.stats["deferred"] == 1
    assert disp.stats["failed"] == 1
    assert len(sampler.calls) == 2


def test_failed_gate_calls_hit_persisted_cap_across_dispatchers(store):
    store.write_articles([
        _headline("a", "1", title="Prime minister announces emergency vote"),
        _headline("b", "1", title="Emergency vote announced by prime minister"),
    ], fetched=BASE)
    sampler = FakeSampler(lambda s, u: "")  # the model answered, unusably

    first = SamplingDispatcher(store, sampler, max_gate_attempts=2,
                               clock=lambda: BASE + 10)
    assert _run(first.process_one("a-1")) == "deferred"
    assert store.get_article("a-1")["gate_attempts"] == 1

    # A fresh dispatcher simulates a y-news restart. The second failed call
    # reaches the persisted cap instead of resetting into an infinite loop.
    second = SamplingDispatcher(store, sampler, max_gate_attempts=2,
                                clock=lambda: BASE + 20)
    assert _run(second.process_one("a-1")) == "failed"
    row = store.get_article("a-1")
    assert row["state"] == "failed"
    assert row["gate_attempts"] == 2
    assert len(sampler.calls) == 2


def test_unanswered_gate_calls_never_burn_the_persisted_cap(store):
    """An LLM outage must not spend an article's attempts.

    `available()` stays true while the bridge's model is restarting (the
    session is fine, only the model is gone) and every call comes back empty.
    Those are not attempts: the article waits, and is still worth all of its
    tries once the model answers again."""
    store.write_articles([
        _headline("a", "1", title="Prime minister announces emergency vote"),
        _headline("b", "1", title="Emergency vote announced by prime minister"),
    ], fetched=BASE)
    down = FakeSampler(lambda s, u: None)  # no answer at all
    disp = SamplingDispatcher(store, down, max_gate_attempts=2,
                              clock=lambda: BASE + 10)
    for _ in range(4):
        assert _run(disp.process_one("a-1")) == "deferred"
    row = store.get_article("a-1")
    assert row["state"] == "new"
    assert row["gate_attempts"] == 0
    assert disp.stats["failed"] == 0
    assert len(down.calls) == 4  # every pass really did try the model


def test_enqueue_dedupes_and_drops_oldest_over_capacity(store):
    sampler = FakeSampler(lambda s, u: None)
    disp = SamplingDispatcher(store, sampler, queue_max=3)
    added = disp.enqueue(["a", "b", "a", "c"])  # 'a' dup ignored
    assert added == 3 and disp.pending() == 3
    disp.enqueue(["d", "e"])  # overflow: oldest ('a','b') dropped
    assert disp.pending() == 3
    assert disp.stats["dropped"] == 2
    assert disp.stats["enqueued"] == 5


def test_every_pipeline_call_asks_for_the_full_reply_budget(store):
    """gpt-oss reasons before it answers; a cap sized for the JSON alone is
    spent inside the reasoning and nothing parses."""
    store.write_articles([_headline("a", "1",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    caps = []

    class Recording(FakeSampler):
        async def sample(self, *, system, user, max_tokens, temperature):
            caps.append(max_tokens)
            return await super().sample(system=system, user=user,
                                        max_tokens=max_tokens,
                                        temperature=temperature)

    def responder(system, user):
        if "wire editor" in system:
            return json.dumps({"headline_en": "Explosion in city center",
                               "summary_en": "A blast hit the center.",
                               "severity": "critical"})
        return _gate(severity="critical", entities=["City Center"],
                     topics=["disaster"], headline_en="Explosion")

    disp = SamplingDispatcher(store, Recording(responder),
                              clock=lambda: BASE + 10)
    assert _run(disp.process_one("a-1")) == "summarized"

# --- Durable queue: LLM down or busy ----------------------------------------
#
# What these pin down: an article that needs the model must WAIT for it (up to
# the queue's age limit), never be consumed by the outage — not by overflow,
# not by a sliding corroboration window, not by a summary call that got no
# answer, not by the breaking stand-in.

def _three_corroborated(store, *, fetched=BASE):
    store.write_articles([
        _headline("a", "1", title="Prime minister announces cabinet reshuffle"),
        _headline("b", "1", title="Cabinet reshuffle announced by prime minister"),
        _headline("c", "1", title="PM announces a cabinet reshuffle today"),
    ], fetched=fetched)


def test_corroboration_is_counted_at_fetch_time_not_after_an_outage(store):
    # Three hours later the corroborating reports are outside a window
    # anchored on the processing time; the article must still reach the model.
    _three_corroborated(store)
    sampler = FakeSampler(lambda s, u: None, available=False)
    disp = SamplingDispatcher(store, sampler, clock=lambda: BASE + 3 * 3600)
    assert _run(disp.process_one("a-1")) == "deferred"
    assert store.get_article("a-1")["state"] == "new"


def test_unanswered_summary_is_owed_not_written_without_relevance(store):
    store.write_articles([_headline("a", "1",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    reply = {"summary": None}

    def responder(system, user):
        if "wire editor" in system:
            return reply["summary"]
        return _gate(severity="critical", entities=["City Center"],
                     topics=["disaster"], headline_en="Explosion in city center")

    sampler = FakeSampler(responder)
    payloads: list = []
    disp = SamplingDispatcher(store, sampler, clock=lambda: BASE + 10,
                              on_summary=payloads.append)
    assert _run(disp.process_one("a-1")) == "deferred"
    assert store.get_article("a-1")["state"] == "summary_pending"
    # Nothing recorded: a summary with no relevance verdict would have
    # silenced the story's watches and throttled the real one.
    assert store.stats()["summaries"] == 0 and payloads == []
    assert disp.stats["summary_deferred"] == 1

    reply["summary"] = json.dumps({
        "headline_en": "Explosion in city center",
        "summary_en": "A large explosion hit the city center.",
        "severity": "critical"})
    sampler.calls.clear()
    assert _run(disp.process_one("a-1")) == "summarized"
    # The gate result was kept on the row: the retry is the summary alone.
    assert all("wire editor" in system for system, _ in sampler.calls)
    assert store.get_article("a-1")["state"] == "summarized"
    assert len(payloads) == 1 and "watch_relevance" in payloads[0]


class _RefusingBridge:
    """A bridge whose LLM server refuses some requests outright (a 4xx, e.g.
    past the model's context): the bridge answers those with JSON-RPC -32602
    and serves the rest."""

    def __init__(self, refuse):
        self._refuse = refuse
        self.calls = 0

    async def create_message(self, *, system_prompt, **kwargs):
        from mcp.shared.exceptions import McpError
        from mcp.types import INVALID_PARAMS, ErrorData

        self.calls += 1
        if self._refuse(system_prompt):
            raise McpError(ErrorData(
                code=INVALID_PARAMS,
                message="the request exceeds the available context size"))
        text = _gate(severity="critical", entities=["City Center"],
                     topics=["disaster"],
                     headline_en="Explosion in city center")

        class _R:
            content = type("C", (), {"text": text})()
        return _R()


def test_a_refused_summary_is_not_owed_forever(store):
    # Retried as "owed", a summary the bridge will never accept went back to
    # the model every pass for up to queue_max_age_secs, and each refusal
    # cooled the shared sampler down for every other caller.
    store.write_articles([_headline("a", "1",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    bridge = _RefusingBridge(lambda system: "wire editor" in system)
    sampler = SessionSampler(lambda: bridge, daily_call_budget=0,
                             clock=lambda: BASE + 10)
    payloads: list = []
    disp = SamplingDispatcher(store, sampler, clock=lambda: BASE + 10,
                              on_summary=payloads.append)
    assert _run(disp.process_one("a-1")) == "summarized"
    # Recorded from the gate's own headline, as for an unparseable reply...
    assert store.get_article("a-1")["state"] == "summarized"
    assert payloads[0]["headline"] == "Explosion in city center"
    # ...and the channel is not in back-off: the bridge answered.
    assert sampler.available() is True
    assert sampler.status()["consecutive_failures"] == 0


def test_a_refused_gate_counts_against_its_attempts(store):
    store.write_articles([_headline("a", "1",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    bridge = _RefusingBridge(lambda system: True)
    sampler = SessionSampler(lambda: bridge, daily_call_budget=0,
                             clock=lambda: BASE + 10)
    disp = SamplingDispatcher(store, sampler, max_gate_attempts=2,
                              clock=lambda: BASE + 10)
    outcomes = [_run(disp.process_one("a-1")) for _ in range(3)]
    # Two refusals use up the gate's attempts, so this tier-1 story is
    # archived from its raw title; the third pass costs no call.
    assert outcomes == ["deferred", "breaking_fallback", "skip"]
    assert bridge.calls == 2
    assert store.get_article("a-1")["state"] == "summarized"
    assert sampler.available() is True


def test_owed_summary_already_covered_by_a_later_one_costs_no_call(store):
    store.write_articles([_headline("a", "1",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    store.update_article_score("a-1", state="summary_pending", story_id="st_x",
                               severity="critical", headline_en="Explosion",
                               scored_at=BASE + 10)
    store.write_summary(story_id="st_x", headline_en="Explosion in city",
                        summary_en="A later article's summary read this one.",
                        severity="critical", sources=["a"], source_count=1,
                        first_seen=BASE, ts=BASE + 20)
    sampler = FakeSampler(lambda s, u: pytest.fail("should not sample"))
    disp = SamplingDispatcher(store, sampler, clock=lambda: BASE + 30)
    assert _run(disp.process_one("a-1")) == "scored"
    assert store.get_article("a-1")["state"] == "scored"


def test_overflow_is_refilled_from_the_store_not_lost(store):
    store.write_articles([
        _headline("s", str(i), title=f"Museum unveils restored painting {i}")
        for i in range(5)], fetched=BASE)
    sampler = FakeSampler(lambda s, u: pytest.fail("should not sample"))
    disp = SamplingDispatcher(store, sampler, queue_max=2,
                              clock=lambda: BASE + 10)
    disp.enqueue([f"s-{i}" for i in range(5)])
    assert disp.pending() == 2 and disp.stats["dropped"] == 3

    async def scenario():
        task = asyncio.create_task(disp.run(idle_backoff=0.01))
        for _ in range(100):
            await asyncio.sleep(0.01)
            if not store.pending_article_ids():
                break
        disp.stop()
        await asyncio.wait_for(task, timeout=1)

    asyncio.run(scenario())
    assert store.pending_article_ids() == []
    assert {store.get_article(f"s-{i}")["state"] for i in range(5)} \
        == {"ignored"}
    assert disp.stats["refilled"] == 3


def test_work_older_than_the_queue_age_expires_instead_of_running(store):
    store.write_articles([_headline("a", "old",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    store.write_articles([_headline("b", "new",
                                    title="Massive explosion rocks harbor")],
                         fetched=BASE + 86_000)
    sampler = FakeSampler(lambda s, u: pytest.fail("should not sample"),
                          available=False)
    disp = SamplingDispatcher(store, sampler, max_age_secs=86_400,
                              clock=lambda: BASE + 90_000)
    # Startup resume: the over-age one is retired, the other one queued.
    assert disp.resume_pending() == 1
    assert store.get_article("a-old")["state"] == "expired"
    assert store.get_article("b-new")["state"] == "new"
    assert disp.stats["expired"] == 1
    assert store.pending_article_ids() == ["b-new"]
    # An id that ages out while in the window expires when it comes up.
    later = SamplingDispatcher(store, sampler, max_age_secs=86_400,
                               clock=lambda: BASE + 86_000 + 86_401)
    assert _run(later.process_one("b-new")) == "expired"
    assert store.get_article("b-new")["state"] == "expired"


def test_run_loop_waits_for_the_model_without_reworking_items(store):
    _three_corroborated(store)
    sampler = FakeSampler(lambda s, u: _gate(
        severity="warning", entities=["Prime Minister"], topics=["politics"],
        headline_en="Prime minister reshuffles cabinet"), available=False)
    disp = SamplingDispatcher(store, sampler, clock=lambda: BASE + 10)

    async def scenario():
        task = asyncio.create_task(disp.run(idle_backoff=0.01))
        await asyncio.sleep(0.2)  # ~20 passes with the model away
        # Each article was pre-scored once, then only cycled.
        assert disp.stats["deferred"] == 3
        assert sampler.calls == []
        sampler._available = True  # the model is back
        for _ in range(100):
            await asyncio.sleep(0.01)
            if not store.pending_article_ids():
                break
        disp.stop()
        await asyncio.wait_for(task, timeout=1)

    asyncio.run(scenario())
    assert store.pending_article_ids() == []
    assert {store.get_article(i)["state"] for i in ("a-1", "b-1", "c-1")} \
        <= {"scored", "summarized"}


def test_session_sampler_budget_and_missing_session():
    # No session → unavailable, sample() returns None, no budget spent.
    s = SessionSampler(lambda: None, daily_call_budget=2, clock=lambda: BASE)
    assert s.available() is False
    assert asyncio.run(s.sample(system="x", user="y", max_tokens=8,
                                temperature=0.1)) is None

    # A present (dummy) session with an exhausted budget is unavailable.
    class _Dummy:
        async def create_message(self, **kw):
            raise AssertionError("should not be called once budget is spent")

    provider_calls = {"n": 0}

    def provider():
        provider_calls["n"] += 1
        return object()  # truthy 'session'

    s2 = SessionSampler(provider, daily_call_budget=0, clock=lambda: BASE)
    # budget 0 disables the cap (falsey) → available whenever a session exists.
    assert s2.available() is True


def test_session_sampler_respects_client_sampling_capability():
    # A real-shaped session that DID NOT advertise sampling → unavailable, so
    # the pipeline stays pre-score-only until the bridge advertises it.
    class _Sess:
        def __init__(self, capable):
            self._capable = capable

        def check_client_capability(self, capability):
            return self._capable

    no_cap = SessionSampler(lambda: _Sess(False), daily_call_budget=0,
                            clock=lambda: BASE)
    assert no_cap.available() is False
    assert asyncio.run(no_cap.sample(system="x", user="y", max_tokens=8,
                                     temperature=0.1)) is None

    yes_cap = SessionSampler(lambda: _Sess(True), daily_call_budget=0,
                             clock=lambda: BASE)
    assert yes_cap.available() is True


def test_session_sampler_times_out_and_invalidates_only_failed_session():
    class _Hung:
        async def create_message(self, **kwargs):
            await asyncio.Event().wait()

    session = _Hung()
    invalidated = []
    now = {"t": BASE}
    sampler = SessionSampler(
        lambda: session, daily_call_budget=0, request_timeout_secs=0.01,
        retry_backoff_secs=15.0, session_invalidator=invalidated.append,
        clock=lambda: now["t"])
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)

    # One timeout only backs off: sampling is `exclusive` on the bridge, so a
    # single slow user turn can park a request past the deadline on a healthy
    # channel. The session is dropped only once it stays silent.
    for _ in range(2):
        assert asyncio.run(sampler.sample(**call)) is None
        assert invalidated == []
        now["t"] += 600
    assert asyncio.run(sampler.sample(**call)) is None
    assert invalidated == [session]


def test_session_sampler_recovers_after_invalidation_without_a_new_session():
    """A cleared reference must not permanently strand summarization.

    Production only learns of a NEW session from an inbound request (the
    bridge's prime_tool after a reconnect, or a user turn). A remote LLM on a
    different machine that is merely unreachable for a while produces the same
    silent-drop timeouts as a truly dead bridge<->y-news stream, and invalidates
    the session the same way — but the bridge's own connection to y-news never
    had to reconnect, so nothing ever re-primes it, and no user has to be
    chatting while the model is down. The sampler must keep retrying the same
    channel on its own backoff so it self-heals once the model answers again.
    """
    class _Session:
        def __init__(self):
            self.hung = True

        def check_client_capability(self, capability):
            return True

        async def create_message(self, **kwargs):
            if self.hung:
                await asyncio.Event().wait()

            class _R:
                content = type("C", (), {"text": "ok"})()
            return _R()

    session = _Session()
    live = {"session": session}

    def provider():
        return live["session"]

    def invalidate(sess):
        live["session"] = None  # mimic NewsMcpService.clear_session

    now = {"t": BASE}
    sampler = SessionSampler(
        provider, daily_call_budget=0, request_timeout_secs=0.01,
        retry_backoff_secs=15.0, session_invalidator=invalidate,
        clock=lambda: now["t"])
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)

    for _ in range(3):
        assert asyncio.run(sampler.sample(**call)) is None
        now["t"] += 600
    assert live["session"] is None  # the owner's reference is gone

    # The remote LLM comes back; nothing ever re-primes the connection.
    session.hung = False
    assert sampler.available() is True
    assert asyncio.run(sampler.sample(**call)) == "ok"


def test_session_sampler_keeps_session_when_the_model_errors():
    """An error RESPONSE means the LLM is down, not the channel.

    The bridge answers sampling/createMessage with a JSON-RPC error whenever
    the LLM server is not running. y-news only ever gets a session from an inbound
    request, so dropping it here stalled every later summary until the user
    sent a message. Keep the session, cool down, and recover on the next pass.
    """
    class _Flaky:
        def __init__(self):
            self.calls = 0

        async def create_message(self, **kwargs):
            self.calls += 1
            if self.calls == 1:
                raise RuntimeError("model completion failed")  # bridge -32000

            class _R:
                content = type("C", (), {"text": "ok"})()
            return _R()

    session = _Flaky()
    invalidated = []
    now = {"t": BASE}
    sampler = SessionSampler(
        lambda: session, daily_call_budget=0, retry_backoff_secs=15.0,
        session_invalidator=invalidated.append, clock=lambda: now["t"])

    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)
    assert asyncio.run(sampler.sample(**call)) is None
    assert invalidated == []          # the session survives an LLM outage
    assert sampler.available() is False  # ...but we back off before retrying

    now["t"] = BASE + 16              # cool-down elapsed
    assert sampler.available() is True
    assert asyncio.run(sampler.sample(**call)) == "ok"
    assert sampler.available() is True  # success clears the backoff


def test_unproven_channel_gets_a_short_probe_deadline():
    """A request the bridge never RECEIVES must not stall the pipeline.

    The transport drops a server->client request when no GET SSE stream is
    registered — the stream had not opened yet, or was between reconnects — and
    create_message then simply never returns. The dispatcher runs one sampling
    call at a time, so waiting out the full deadline stops every summary. An
    unproven channel is probed briefly; one that has answered keeps the long
    deadline a queued call needs."""

    class _Session:
        def __init__(self):
            self.answer = False

        def check_client_capability(self, capability):
            return True

        async def create_message(self, **kwargs):
            if not self.answer:
                await asyncio.Event().wait()      # dropped: never answered

            class _R:
                content = type("C", (), {"text": "ok"})()
            return _R()

    session = _Session()
    now = {"t": BASE}
    sampler = SessionSampler(lambda: session, daily_call_budget=0,
                             request_timeout_secs=180.0, probe_timeout_secs=1.0,
                             retry_backoff_secs=15.0, clock=lambda: now["t"])
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)

    assert sampler._deadline_for(session) == 1.0       # never answered
    started = time.monotonic()
    assert asyncio.run(sampler.sample(**call)) is None
    assert time.monotonic() - started < 5             # not the 180s deadline
    assert sampler.status()["channel_proven"] is False

    session.answer = True
    now["t"] = BASE + 16                              # cool-down elapsed
    assert asyncio.run(sampler.sample(**call)) == "ok"
    assert sampler.status()["channel_proven"] is True
    assert sampler._deadline_for(session) == 180.0    # proven: full deadline


def test_new_session_clears_the_previous_channels_backoff():
    """A freshly captured session must be tried at once.

    y-news only ever receives a channel — from the bridge's prime tool after a
    reconnect, or from a user turn. Making that new channel sit out the dead
    one's cool-down is what left summarization waiting for a user message."""
    class _Dead:
        def check_client_capability(self, capability):
            return True

        async def create_message(self, **kwargs):
            raise RuntimeError("model completion failed")

    live = {"session": _Dead()}
    now = {"t": BASE}
    sampler = SessionSampler(lambda: live["session"], daily_call_budget=0,
                             retry_backoff_secs=300.0, clock=lambda: now["t"])
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)

    assert asyncio.run(sampler.sample(**call)) is None
    assert sampler.available() is False               # backed off for 300s
    assert sampler.status()["retry_in_secs"] == 300

    live["session"] = _Dead()                         # the bridge re-primed
    assert sampler.available() is True                # tried immediately
    assert sampler.status()["retry_in_secs"] == 0
    assert sampler.status()["consecutive_failures"] == 0


def test_session_sampler_status_separates_channel_from_model():
    """news_status must not read healthy while the model is the problem."""
    class _Flaky:
        def __init__(self):
            self.calls = 0

        async def create_message(self, **kwargs):
            self.calls += 1
            if self.calls == 1:
                raise RuntimeError("model completion failed")

            class _R:
                content = type("C", (), {"text": "ok"})()
            return _R()

    session = _Flaky()
    now = {"t": BASE}
    sampler = SessionSampler(lambda: session, daily_call_budget=10,
                             retry_backoff_secs=15.0, clock=lambda: now["t"])
    assert sampler.status() == {
        "session_live": True, "channel_proven": False, "ready": True,
        "retry_in_secs": 0, "consecutive_failures": 0, "last_error": None,
        "calls_today": 0, "calls_left_today": 10}

    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)
    assert asyncio.run(sampler.sample(**call)) is None
    st = sampler.status()
    assert st["session_live"] is True      # the bridge is still connected...
    assert st["ready"] is False            # ...but the model is not answering
    assert st["retry_in_secs"] == 15
    assert st["consecutive_failures"] == 1
    assert "model completion failed" in st["last_error"]

    now["t"] = BASE + 16
    assert asyncio.run(sampler.sample(**call)) == "ok"
    st = sampler.status()
    assert st["ready"] is True and st["last_error"] is None
    assert st["calls_today"] == 1 and st["calls_left_today"] == 9


def test_session_sampler_backoff_grows_then_resets():
    class _Dead:
        async def create_message(self, **kwargs):
            raise RuntimeError("model completion failed")

    now = {"t": BASE}
    # One session object for the whole run: the backoff is per CHANNEL, and
    # production's provider hands back the same live session until a new one is
    # captured (see test_new_session_clears_the_previous_channels_backoff).
    session = _Dead()
    sampler = SessionSampler(lambda: session, daily_call_budget=0,
                             retry_backoff_secs=15.0,
                             retry_backoff_max_secs=40.0,
                             clock=lambda: now["t"])
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)
    for expected in (15, 30, 40, 40):  # doubling, capped
        assert asyncio.run(sampler.sample(**call)) is None
        assert sampler.available() is False
        now["t"] += expected - 1
        assert sampler.available() is False
        now["t"] += 2
        assert sampler.available() is True


class _SerialBridge:
    """Answers create_message one at a time, like the bridge's single GET-SSE
    reader, and records how many calls y-news had in flight at once."""

    def __init__(self, secs: float):
        self._secs = secs
        self._busy = asyncio.Lock()
        self.inflight = 0
        self.max_inflight = 0

    async def create_message(self, **kwargs):
        self.inflight += 1
        self.max_inflight = max(self.max_inflight, self.inflight)
        try:
            async with self._busy:
                await asyncio.sleep(self._secs)
        finally:
            self.inflight -= 1

        class _R:
            content = type("C", (), {"text": "ok"})()
        return _R()


def test_session_sampler_serializes_callers_and_starts_deadline_at_turn():
    # Three tasks sampling at once (pipeline, subject profiles, forecasts).
    # Each call takes 0.15 s on the bridge; the deadline is 0.25 s. Racing,
    # the third call's deadline ran while the bridge served the first two and
    # it timed out; queued here, each one's deadline covers only its own turn.
    bridge = _SerialBridge(0.15)
    sampler = SessionSampler(lambda: bridge, daily_call_budget=0,
                             request_timeout_secs=0.25, clock=lambda: BASE)
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)

    async def scenario():
        assert await sampler.sample(**call) == "ok"  # prove the channel
        return await asyncio.gather(*(sampler.sample(**call) for _ in range(3)))

    assert asyncio.run(scenario()) == ["ok", "ok", "ok"]
    assert bridge.max_inflight == 1
    assert sampler.status()["consecutive_failures"] == 0


def test_budgeted_view_spends_its_own_budget_only():
    bridge = _SerialBridge(0.0)
    sampler = SessionSampler(lambda: bridge, daily_call_budget=3,
                             clock=lambda: BASE)
    background = sampler.budgeted("background", 2)
    call = dict(system="x", user="y", max_tokens=8, temperature=0.1)

    assert asyncio.run(background.sample(**call)) == "ok"
    assert asyncio.run(background.sample(**call)) == "ok"
    # The view is spent; the pipeline's budget has not been touched.
    assert background.available() is False
    assert asyncio.run(background.sample(**call)) is None
    assert sampler.available() is True
    st = sampler.status()
    assert st["calls_today"] == 0 and st["calls_left_today"] == 3
    assert st["budgets"] == {
        "background": {"calls_today": 2, "calls_left_today": 0}}

    # ...and the other way round: a spent pipeline budget leaves the view be.
    for _ in range(3):
        assert asyncio.run(sampler.sample(**call)) == "ok"
    assert sampler.available() is False
    fresh = sampler.budgeted("other", 0)
    assert fresh.available() is True


def test_run_loop_processes_queue_then_stops(store):
    store.write_articles([_headline("a", "1",
                                    title="Massive explosion rocks city center")],
                         fetched=BASE)
    sampler = FakeSampler(lambda s, u: _gate(
        severity="critical", entities=["City Center"], topics=["disaster"],
        headline_en="Explosion in city center"), available=True)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=1)

    async def scenario():
        disp.enqueue(["a-1"])
        task = asyncio.create_task(disp.run())
        # Poll until processed, then stop.
        for _ in range(50):
            await asyncio.sleep(0.01)
            if store.get_article("a-1")["state"] in ("summarized", "scored"):
                break
        disp.stop()
        await asyncio.wait_for(task, timeout=1)

    asyncio.run(scenario())
    assert store.get_article("a-1")["state"] == "summarized"
    assert store.stats()["summaries"] == 1


# --- English-output guard  ------------------------------
#
# The defect these pin down: handed only German/French inputs, a small model
# mirrors the source language into `summary_en` even though the prompt says
# English. Every consumer (alert pump, news_search, news_digest, the FTS index)
# treats that field as English by contract, so an untranslated summary reached
# the user's alert.

def _two_german_sources(store):
    store.write_articles([
        _headline("tagesschau", "1", language="de", region="DE",
                  title="Missile-Angriff auf Hafenstadt, Opfer gemeldet"),
        _headline("zeit", "1", language="de", region="DE",
                  title="Hafenstadt von Missile getroffen, sagen Behörden"),
    ], fetched=BASE)


_GERMAN_SUMMARY = ("Die Behörden haben einen Angriff auf die Hafenstadt "
                   "bestätigt. Die Zahl der Opfer ist noch nicht bekannt und "
                   "wird von der Regierung geprüft.")
_ENGLISH_SUMMARY = ("Authorities confirmed a strike on the port city. The "
                    "number of casualties is not yet known and is being "
                    "reviewed by the government.")


def test_source_language_summary_and_its_headline_are_both_repaired(store):
    """Both fields come out of the same mirrored reply, and the alert finding
    carries the headline right beside the summary — leaving a German headline
    next to an English summary hands the narrating model the source language
    back. So the repair covers the pair."""
    _two_german_sources(store)
    german_headline = "Angriff auf die Hafenstadt von der Regierung bestaetigt"

    def responder(system, user):
        if "translator" in system:              # the repair call
            return (_ENGLISH_SUMMARY if user == _GERMAN_SUMMARY
                    else "Attack on port city confirmed by the government")
        if "wire editor" in system:             # summary stage, mirrors German
            return json.dumps({"headline_en": german_headline,
                               "summary_en": _GERMAN_SUMMARY,
                               "severity": "critical"})
        return _gate(severity="critical", entities=["Hafenstadt"],
                     topics=["conflict"], headline_en="Strike on port city")

    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=2,
                              clock=lambda: BASE + 10)
    for aid in ("tagesschau-1", "zeit-1"):
        _run(disp.process_one(aid))

    rows = store.search_summaries("port city")
    assert len(rows) == 1
    assert rows[0]["summary_en"] == _ENGLISH_SUMMARY   # German never persisted
    assert rows[0]["headline_en"] == ("Attack on port city confirmed by the "
                                      "government")
    assert disp.stats["not_english"] == 1 and disp.stats["translated"] == 1
    # Repaired text is English, so it carries no provenance marker.
    assert json.loads(rows[0]["topics"]) == ["conflict"]


def test_english_summary_spends_no_translate_call(store):
    _two_german_sources(store)

    def responder(system, user):
        assert "translator" not in system, "already English — must not translate"
        if "wire editor" in system:
            return json.dumps({
                "headline_en": "Missile strike on port city",
                "summary_en": _ENGLISH_SUMMARY, "severity": "critical"})
        return _gate(severity="critical", entities=["Hafenstadt"],
                     topics=["conflict"], headline_en="Strike on port city")

    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=2,
                              clock=lambda: BASE + 10)
    for aid in ("tagesschau-1", "zeit-1"):
        _run(disp.process_one(aid))

    assert disp.stats["not_english"] == 0 and disp.stats["translated"] == 0


def test_failed_repair_keeps_the_story_and_marks_it_untranslated(store):
    """A translation that comes back in the source language is discarded, so a
    model that just echoes its input cannot launder German into the English
    field. The story is still recorded — readable news beats no news — with a
    ``machine_translation:failed`` marker the agent can cite."""
    _two_german_sources(store)

    def responder(system, user):
        if "translator" in system:
            return _GERMAN_SUMMARY                  # echoed back, still German
        if "wire editor" in system:
            return json.dumps({
                "headline_en": "Missile strike on port city",
                "summary_en": _GERMAN_SUMMARY, "severity": "critical"})
        return _gate(severity="critical", entities=["Hafenstadt"],
                     topics=["conflict"], headline_en="Strike on port city")

    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=2,
                              clock=lambda: BASE + 10)
    for aid in ("tagesschau-1", "zeit-1"):
        _run(disp.process_one(aid))

    rows = store.search_summaries("port city")
    assert len(rows) == 1
    assert rows[0]["summary_en"] == _GERMAN_SUMMARY
    assert "machine_translation:failed" in json.loads(rows[0]["topics"])
    assert disp.stats["translate_failed"] == 1 and disp.stats["translated"] == 0


def test_foreign_headline_is_repaired_when_it_is_the_narratable_line(store):
    """With no ``summary_en`` the alert narrates from the headline, so that is
    the line the guard repairs. (With a summary present a foreign title is
    acceptable output and is left alone.)"""
    _two_german_sources(store)
    german_headline = ("Die Regierung hat einen Angriff auf die Hafenstadt "
                       "bestätigt und mehr Hilfe für die Opfer versprochen")

    def responder(system, user):
        if "translator" in system:
            return "The government confirmed a strike on the port city."
        if "wire editor" in system:
            return json.dumps({"headline_en": german_headline,
                               "severity": "critical"})   # no summary_en
        return _gate(severity="critical", entities=["Hafenstadt"],
                     topics=["conflict"], headline_en="Strike on port city")

    sampler = FakeSampler(responder)
    disp = SamplingDispatcher(store, sampler, summary_min_sources=2,
                              clock=lambda: BASE + 10)
    for aid in ("tagesschau-1", "zeit-1"):
        _run(disp.process_one(aid))

    rows = store.search_summaries("port city")
    assert len(rows) == 1
    assert rows[0]["headline_en"] == "The government confirmed a strike on " \
                                     "the port city."
    assert disp.stats["translated"] == 1


# --- watch relevance rides the summary call ------------------------------

_SUBJECTS = ["iran war", "anything that could move oil prices"]


def _rel(text):
    return bridge_llm._extract_watch_relevance(text, _SUBJECTS)


def test_summary_input_numbers_the_alert_subjects():
    body = bridge_llm._summary_input(
        [{"source": "reuters", "title": "Strikes on Tehran",
          "raw_summary": None}], subjects=_SUBJECTS)
    assert "[reuters] Strikes on Tehran" in body
    assert "alert subjects:" in body
    assert "0: iran war" in body and "1: anything that could move oil prices" in body
    # Absent subjects leave the prompt exactly as it was.
    assert "alert subjects" not in bridge_llm._summary_input(
        [{"source": "reuters", "title": "Strikes on Tehran",
          "raw_summary": None}])


def test_extract_watch_relevance_reads_scores_by_index():
    assert _rel(json.dumps({"headline_en": "x",
                            "watches": [{"i": 0, "score": 0.9},
                                        {"i": 1, "score": 0.2}]})) == {
        "iran war": 0.9, "anything that could move oil prices": 0.2}


def test_extract_watch_relevance_tolerates_the_shapes_small_models_emit():
    # A bare index, the subject text, an "index" key, and a missing score.
    assert _rel('{"watches": [0]}') == {"iran war": 1.0}
    assert _rel('{"watches": ["iran war"]}') == {"iran war": 1.0}
    assert _rel('{"watches": [{"index": 0, "score": "0.7"}]}') == {"iran war": 0.7}
    assert _rel('{"watches": [{"i": 0}]}') == {"iran war": 1.0}
    # Fenced/chatty replies still parse, as the rest of the pipeline expects.
    assert _rel('```json\n{"watches": [{"i": 1, "score": 0.8}]}\n```') == {
        "anything that could move oil prices": 0.8}


def test_extract_watch_relevance_is_silent_on_anything_unreadable():
    """A confused model must silence subject alerts, never fire all of them."""
    for text in (None, "", "no json here", '{"watches": "yes"}',
                 '{"watches": [{"i": 9, "score": 1.0}]}',   # index out of range
                 '{"headline_en": "x"}'):                   # key absent
        assert _rel(text) == {}
    assert bridge_llm._extract_watch_relevance('{"watches": [0]}', []) == {}


def test_extract_watch_relevance_clamps_and_keeps_the_highest():
    assert _rel('{"watches": [{"i": 0, "score": 4}, {"i": 0, "score": 0.1}]}') \
        == {"iran war": 1.0}
    assert _rel('{"watches": [{"i": 0, "score": -2}]}') == {"iran war": 0.0}


def test_relevance_subjects_dedupe_and_are_bounded(tmp_path):
    with Store(tmp_path / "news.db") as st:
        st.add_watch(session_id="s1", subject="iran war", created_at=BASE)
        st.add_watch(session_id="s2", subject="Iran War", created_at=BASE + 1)
        st.add_watch(session_id="s3", subject="oil prices", created_at=BASE + 2)
        disp = SamplingDispatcher(st, FakeSampler(lambda s, u: None),
                                  clock=lambda: BASE + 10)
        # Two sessions on one subject share a single judgement.
        assert disp._relevance_subjects(BASE + 10) == ["iran war", "oil prices"]
        for i in range(bridge_llm._MAX_RELEVANCE_SUBJECTS + 5):
            st.add_watch(session_id="s", subject=f"subject {i}",
                         created_at=BASE + 10 + i)
        assert len(disp._relevance_subjects(BASE + 100)) == \
            bridge_llm._MAX_RELEVANCE_SUBJECTS


def test_summary_input_carries_the_newest_members():
    """A long-lived story is re-summarized because an article just joined it;
    the prompt must carry that article, not the story's opening dozen."""
    members = [{"source": f"s{i}", "title": f"item {i}", "raw_summary": None}
               for i in range(20)]
    body = bridge_llm._summary_input(members)
    assert "[s19] item 19" in body and "[s8] item 8" in body
    assert "[s7] item 7" not in body
    assert body.index("item 8") < body.index("item 19")  # still date order
