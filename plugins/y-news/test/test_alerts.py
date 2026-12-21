# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Alert tests: keyword expansion I/O, subject matching, the AlertGate
(rising edge / dedupe / escalation cooldown), and AlertMatcher.on_summary
producing gated subject_match + breaking findings.

Pure logic + the alert_state table — no bridge, no model, no socket."""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import alerts  # noqa: E402
from y_news import config as cfgmod  # noqa: E402
from y_news.bridge_llm import SamplingDispatcher  # noqa: E402
from y_news.mcp_server import NewsMcpService  # noqa: E402
from y_news.sources import format_news_time  # noqa: E402
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000


@pytest.fixture
def store(tmp_path):
    with Store(tmp_path / "news.db") as st:
        yield st


# --- keyword expansion I/O -------------------------------------------------

# --- subject matching ------------------------------------------------------

# --- the gate --------------------------------------------------------------

def test_gate_rising_edge_then_dedupes(store):
    gate = alerts.AlertGate(store, alerts.AlertConfig(cooldown_secs=1800))
    assert gate.should_fire("st1", "global", severity="warning",
                            source_count=3, now=BASE) is True
    # Same story, no escalation → deduped.
    assert gate.should_fire("st1", "global", severity="warning",
                            source_count=3, now=BASE + 60) is False
    st = store.get_alert_state("st1", "global")
    assert st["fire_count"] == 1


def test_gate_refires_only_on_escalation_past_cooldown(store):
    gate = alerts.AlertGate(store, alerts.AlertConfig(cooldown_secs=1800))
    gate.should_fire("st1", "global", severity="warning", source_count=3,
                     now=BASE)
    # Escalated (severity rose) but within cooldown → still suppressed.
    assert gate.should_fire("st1", "global", severity="critical",
                            source_count=3, now=BASE + 100) is False
    # Escalated AND past cooldown → re-fires.
    assert gate.should_fire("st1", "global", severity="critical",
                            source_count=3, now=BASE + 2000) is True
    assert store.get_alert_state("st1", "global")["fire_count"] == 2


def test_gate_escalates_on_source_count_doubling(store):
    gate = alerts.AlertGate(store, alerts.AlertConfig(cooldown_secs=100))
    gate.should_fire("st1", "global", severity="warning", source_count=3,
                     now=BASE)
    # Not doubled yet (past cooldown, but 5 < 2*3) → suppressed.
    assert gate.should_fire("st1", "global", severity="warning",
                            source_count=5, now=BASE + 200) is False
    # Doubled (6 >= 2*3) and past cooldown → fires.
    assert gate.should_fire("st1", "global", severity="warning",
                            source_count=6, now=BASE + 400) is True


def test_gate_state_is_per_watch_key(store):
    gate = alerts.AlertGate(store)
    assert gate.should_fire("st1", "w:abc", severity="info", source_count=1,
                            now=BASE) is True
    # A different watch on the same story is an independent episode.
    assert gate.should_fire("st1", "global", severity="warning",
                            source_count=3, now=BASE) is True


def test_gate_does_not_commit_before_outbox_push_succeeds(store):
    gate = alerts.AlertGate(store)
    finding = {"severity": "warning", "summary": "story"}

    def fail_push(item):
        raise RuntimeError("disk full")

    with pytest.raises(RuntimeError, match="disk full"):
        gate.fire("st1", "global", severity="warning", source_count=3,
                  now=BASE, finding=finding, push=fail_push)
    assert store.get_alert_state("st1", "global") is None

    pushed = []
    assert gate.fire("st1", "global", severity="warning", source_count=3,
                     now=BASE + 1, finding=finding, push=pushed.append)
    assert pushed[0]["id"] == "st1:global:1"
    assert store.get_alert_state("st1", "global")["fire_count"] == 1


# --- the matcher (on_summary) ----------------------------------------------

def _matcher(store, pushed, *, cfg=None):
    gate = alerts.AlertGate(store, cfg or alerts.AlertConfig())
    return alerts.AlertMatcher(store, gate, gate.cfg, pushed.append,
                               clock=lambda: BASE)


# Subjects the matcher tests watch. The summarizer scores every active subject
# in the summary call, so a test payload carries that verdict the way production
# does: `_summary()` marks them all as clear hits, and a test that cares about
# the threshold passes its own `relevance=`.
_RELEVANT = {"iran war": 0.95, "iran": 0.95, "tehran strikes": 0.9,
             "russia sanctions": 0.9, "kyiv": 0.9}


def _summary(*, relevance=None, **kw):
    base = {"story_id": "st1", "headline": "Missile strike on Tehran",
            "summary": "A missile strike hit Tehran.", "severity": "critical",
            "source_count": 4, "entities": ["Iran", "Tehran"],
            "topics": ["conflict"], "sources": ["reuters", "apnews"],
            "article": {"title": "Missile strike hits Tehran, casualties",
                        "source": "apnews", "url": "https://ex/1"},
            "url": "https://ex/1",
            "watch_relevance": dict(_RELEVANT if relevance is None
                                    else relevance)}
    base.update(kw)
    return base


@pytest.mark.asyncio
async def test_matcher_fires_subject_match_and_breaking(store):
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary())
    kinds = {f["kind"] for f in findings}
    assert kinds == {"subject_match", "breaking"}
    subj = next(f for f in findings if f["kind"] == "subject_match")
    assert subj["matched_subject"] == "iran war"
    assert subj["session_id"] == "s1"
    assert subj["url"] == "https://ex/1"
    # The citable article rides the finding verbatim (exact title + source).
    assert subj["article"] == {
        "title": "Missile strike hits Tehran, casualties",
        "source": "apnews", "url": "https://ex/1"}
    assert subj["summary"] == "A missile strike hit Tehran."
    # Both findings were pushed onto the queue.
    assert len(pushed) == 2


@pytest.mark.asyncio
async def test_matcher_breaking_only_when_no_watch_matches(store):
    store.add_watch(session_id="s1", subject="climate summit", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary())
    assert [f["kind"] for f in findings] == ["breaking"]


@pytest.mark.asyncio
async def test_matcher_no_breaking_below_threshold(store):
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking_min_sources=3))
    # Two sources < breaking_min_sources → no breaking; no watch → nothing.
    findings = await m.on_summary(_summary(source_count=2))
    assert findings == []


@pytest.mark.asyncio
async def test_matcher_use_source_groups_for_breaking(store):
    """three feeds from one publisher must not clear breaking_min=3."""
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(
        breaking_min_sources=3, use_source_groups=True))
    # Three BBC language feeds, one publisher group → below threshold.
    findings = await m.on_summary(_summary(
        source_count=3, source_group_count=1,
        sources=["bbc-world", "bbc-mundo", "bbc-arabic"]))
    assert findings == []
    # Three distinct groups → breaks.
    findings = await m.on_summary(_summary(
        story_id="st-groups", source_count=3, source_group_count=3,
        sources=["bbc-world", "dw-en-top", "france24-en"]))
    assert [f["kind"] for f in findings] == ["breaking"]
    assert findings[0]["source_group_count"] == 3


@pytest.mark.asyncio
async def test_matcher_per_watch_severity_floor(store):
    store.add_watch(session_id="s1", subject="iran",
                    severity_min="critical", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    # A warning-severity Iran story is below this watch's critical floor, and
    # below the default breaking severity is warning but source_count is 1.
    findings = await m.on_summary(_summary(severity="warning", source_count=1,
                                           headline="Iran trade update",
                                           entities=["Iran"],
                                           topics=["economy"]))
    assert findings == []


@pytest.mark.asyncio
async def test_matcher_dedupes_repeat_summary_of_same_story(store):
    store.add_watch(session_id="s1", subject="iran",
                    created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    first = await m.on_summary(_summary())
    second = await m.on_summary(_summary())  # same story, no escalation
    assert len(first) == 2
    assert second == []  # gate suppresses the repeat for both keys


# --- cross-story content dedupe (the same news, split into two story_ids) ----

def _clocked_matcher(store, pushed, now_ref, *, cfg=None):
    """A matcher whose clock reads a one-element list so a test can advance
    time between summaries (the plain _matcher pins the clock to BASE)."""
    gate = alerts.AlertGate(store, cfg or alerts.AlertConfig())
    return alerts.AlertMatcher(store, gate, gate.cfg, pushed.append,
                               clock=lambda: now_ref[0])


@pytest.mark.asyncio
async def test_matcher_dedupes_near_duplicate_across_stories(store):
    """The same event re-released as a distinct story_id (different outlet /
    reprint) must page only once per watch and once globally."""
    store.add_watch(session_id="s1", subject="iran",
                    created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    first = await m.on_summary(_summary(
        story_id="st1", headline="Missile strike on Tehran",
        entities=["Iran", "Tehran"]))
    assert {f["kind"] for f in first} == {"subject_match", "breaking"}
    # A near-identical story under a different id: same event, reworded headline.
    second = await m.on_summary(_summary(
        story_id="st2", headline="Missile strike hits Tehran, officials say",
        entities=["Iran", "Tehran"]))
    assert second == []           # both the watch and breaking keys deduped
    assert len(pushed) == 2       # nothing new reached the queue


@pytest.mark.asyncio
async def test_matcher_dedup_allows_a_genuinely_different_story(store):
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    await m.on_summary(_summary(
        story_id="st1", headline="Missile strike on Tehran",
        entities=["Iran", "Tehran"]))
    other = await m.on_summary(_summary(
        story_id="st2", headline="Election results announced in Brazil",
        entities=["Brazil", "Lula"], topics=["politics"]))
    assert [f["kind"] for f in other] == ["breaking"]  # unrelated → still fires


@pytest.mark.asyncio
async def test_matcher_dedup_does_not_block_same_story_escalation(store):
    """A story's own escalation re-fire is a same-id row and must be ignored by
    the cross-story suppressor (only the temporal gate governs it)."""
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(cooldown_secs=0))
    await m.on_summary(_summary(story_id="st1", severity="warning"))
    escalated = await m.on_summary(_summary(story_id="st1", severity="critical"))
    assert [f["kind"] for f in escalated] == ["breaking"]


@pytest.mark.asyncio
async def test_matcher_dedup_window_expires(store):
    now = [BASE]
    pushed: list[dict] = []
    m = _clocked_matcher(store, pushed, now,
                         cfg=alerts.AlertConfig(dedup_window_secs=3600))
    await m.on_summary(_summary(story_id="st1"))
    now[0] = BASE + 3601                      # past the dedupe window
    late = await m.on_summary(_summary(
        story_id="st2", headline="Missile strike on Tehran again",
        entities=["Iran", "Tehran"]))
    assert [f["kind"] for f in late] == ["breaking"]


@pytest.mark.asyncio
async def test_matcher_dedup_disabled_by_zero_similarity(store):
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(dedup_similarity=0.0))
    await m.on_summary(_summary(story_id="st1"))
    dup = await m.on_summary(_summary(
        story_id="st2", headline="Missile strike hits Tehran"))
    assert [f["kind"] for f in dup] == ["breaking"]  # dedupe off → fires again


# Same event, heavily reworded so the OLD merged-Jaccard fingerprint scored far
# below 0.5 and let the duplicate through. The split-signal matcher keys on the
# (identical) entities + specific-headline containment / topic overlap.
_REWORDED_DUPES = [
    # (headline_a, headline_b, entities, topics) — same story, different words.
    ("Missile strike on Tehran",
     "Iran's capital rocked by explosions overnight, residents report",
     ["Iran", "Tehran"], ["conflict"]),
    ("Israel strikes Isfahan nuclear site",
     "Blasts reported near Iranian enrichment facility in Isfahan",
     ["Israel", "Iran", "Isfahan"], ["conflict"]),
    ("Powerful earthquake hits central Turkey, dozens dead",
     "At least 40 killed as strong quake strikes Anatolia region",
     ["Turkey"], ["disaster"]),
    ("Ceasefire deal reached in Gaza",
     "Israel and Hamas agree to halt fighting, mediators say",
     ["Gaza", "Israel", "Hamas"], ["conflict"]),
]


@pytest.mark.asyncio
@pytest.mark.parametrize("head_a, head_b, entities, topics", _REWORDED_DUPES)
async def test_matcher_dedupes_reworded_same_event(store, head_a, head_b,
                                                   entities, topics):
    """The regression that motivated the split-signal fingerprint: a duplicate
    whose headline was fully reworded (near-zero merged-token overlap) must not
    page a second time when the entities + topic identify the same event."""
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    first = await m.on_summary(_summary(
        story_id="st1", headline=head_a, entities=entities, topics=topics))
    assert first, "the first, genuine story must fire"
    dup = await m.on_summary(_summary(
        story_id="st2", headline=head_b, entities=entities, topics=topics))
    assert dup == []                       # reworded duplicate suppressed


@pytest.mark.asyncio
async def test_matcher_dedup_keeps_distinct_same_actor_events(store):
    """Entity overlap alone must NOT merge stories: two genuinely different
    events about the same actors (identical entities) still both fire."""
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    first = await m.on_summary(_summary(
        story_id="st1", headline="Missile strike on Tehran",
        entities=["Iran", "Tehran"], topics=["conflict"]))
    assert first
    other = await m.on_summary(_summary(
        story_id="st2", headline="Iran holds parliamentary election",
        entities=["Iran", "Tehran"], topics=["politics"]))
    # Same actors, different event (no headline/topic overlap) → still breaks.
    assert [f["kind"] for f in other] == ["breaking"]


@pytest.mark.asyncio
async def test_matcher_dedupes_terse_vs_verbose_reprint(store):
    """Containment (not Jaccard) on the headline: a terse wire headline that is
    a subset of a verbose reprint of the same event is deduped even though the
    verbose side adds many tokens Jaccard would penalise."""
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    await m.on_summary(_summary(
        story_id="st1", headline="Israel strikes Isfahan enrichment site",
        entities=["Israel", "Iran", "Isfahan"], topics=["conflict"]))
    dup = await m.on_summary(_summary(
        story_id="st2",
        headline=("Israel strikes Isfahan enrichment site as officials warn "
                  "of wider regional escalation across the Gulf"),
        entities=["Israel", "Iran", "Isfahan"], topics=["conflict"]))
    assert dup == []


def test_alert_fingerprint_strips_generic_words():
    """The headline bag drops severity vocabulary so identity keys on the
    specific event nouns, not on 'strike'/'missile' every crisis shares."""
    fp = alerts.alert_fingerprint(
        headline="Missile strike on Isfahan", entities=["Iran"],
        topics=["conflict"])
    assert "isfahan" in fp.headline
    assert "missile" not in fp.headline and "strike" not in fp.headline
    assert fp.entities == frozenset({"iran"})
    assert fp.topics == frozenset({"conflict"})


# --- the relevance judge (contextual matching) ------------------------------

# --- the semantic same-event judge (cross-language / reworded dedupe) --------

def test_parse_same_event_reads_indices_and_ignores_garbage():
    assert alerts.parse_same_event('{"same_as": [0, 2]}', 3) == [0, 2]
    assert alerts.parse_same_event('{"same_as": ["1", 1, "0"]}', 3) == [1, 0]
    # Out-of-range, booleans, non-numeric strings, and no-json all yield [].
    assert alerts.parse_same_event('{"same_as": [5, true, "x"]}', 3) == []
    assert alerts.parse_same_event('{"same_as": []}', 3) == []
    assert alerts.parse_same_event("not json", 3) == []
    assert alerts.parse_same_event(None, 3) == []
    assert alerts.parse_same_event('{"same_as": [0]}', 0) == []


def test_same_event_input_numbers_candidates_and_carries_details():
    body = alerts.same_event_input(
        headline="Ukrainian leader meets Trump at White House",
        summary="The two presidents discussed security guarantees.",
        candidates=["Zelensky visits Washington", "Gaza ceasefire holds"])
    assert "new story: Ukrainian leader meets Trump" in body
    assert "0: Zelensky visits Washington" in body
    assert "1: Gaza ceasefire holds" in body
    assert "security guarantees" in body


class _SameEventSampler:
    """Fake Sampler scripting the same-event judge's {"same_as": [...]} verdict.

    Returns the scripted verdict for SAME_EVENT_SYSTEM calls and an empty
    relevance verdict for anything else, so a matcher that also runs the
    contextual relevance judge is unaffected."""

    def __init__(self, same_as, *, available=True):
        self._same_as = same_as
        self._available = available
        self.calls: list[str] = []

    def available(self):
        return self._available

    async def sample(self, *, system, user, max_tokens, temperature):
        if system == alerts.SAME_EVENT_SYSTEM:
            self.calls.append(user)
            return json.dumps({"same_as": self._same_as})
        return json.dumps({"matches": []})


# First fires; second is the SAME event, fully reworded, entities overlapping
# only weakly (shared "Zelensky") so the lexical fingerprint fails — the exact
# cross-language / reworded case tokens can't reach.
def _judge_matcher(store, pushed, sampler, *, dedup_judge=True):
    gate = alerts.AlertGate(store, alerts.AlertConfig(dedup_judge=dedup_judge))
    return alerts.AlertMatcher(store, gate, gate.cfg, pushed.append,
                               clock=lambda: BASE, sampler=sampler)


@pytest.mark.asyncio
async def test_judge_suppresses_reworded_duplicate_tokens_miss(store):
    pushed: list[dict] = []
    sampler = _SameEventSampler([0])
    m = _judge_matcher(store, pushed, sampler)
    first = await m.on_summary(_summary(
        story_id="st1", headline="Zelensky visits Washington",
        entities=["Zelensky", "Ukraine", "Washington"], topics=["diplomacy"],
        relevance={}))
    assert [f["kind"] for f in first] == ["breaking"]
    dup = await m.on_summary(_summary(
        story_id="st2",
        headline="Ukrainian leader meets Trump at White House for talks",
        entities=["Zelensky", "Trump", "White House"], topics=["diplomacy"]))
    assert dup == []                     # judge said same event → suppressed
    assert len(sampler.calls) == 1       # one cheap call did it
    assert len(pushed) == 1


@pytest.mark.asyncio
async def test_judge_lets_distinct_story_through_when_verdict_empty(store):
    pushed: list[dict] = []
    sampler = _SameEventSampler([])      # judge: not the same event
    m = _judge_matcher(store, pushed, sampler)
    await m.on_summary(_summary(
        story_id="st1", headline="Zelensky visits Washington",
        entities=["Zelensky", "Ukraine", "Washington"], topics=["diplomacy"]))
    other = await m.on_summary(_summary(
        story_id="st2",
        headline="Ukrainian leader meets Trump at White House for talks",
        entities=["Zelensky", "Trump", "White House"], topics=["diplomacy"]))
    assert [f["kind"] for f in other] == ["breaking"]  # distinct → fires
    assert len(sampler.calls) == 1


@pytest.mark.asyncio
async def test_judge_off_by_default_config(store):
    pushed: list[dict] = []
    sampler = _SameEventSampler([0])
    m = _judge_matcher(store, pushed, sampler, dedup_judge=False)
    await m.on_summary(_summary(
        story_id="st1", headline="Zelensky visits Washington",
        entities=["Zelensky", "Ukraine", "Washington"], topics=["diplomacy"]))
    other = await m.on_summary(_summary(
        story_id="st2",
        headline="Ukrainian leader meets Trump at White House for talks",
        entities=["Zelensky", "Trump", "White House"], topics=["diplomacy"]))
    assert [f["kind"] for f in other] == ["breaking"]  # dedup_judge off
    assert sampler.calls == []                         # judge never consulted


@pytest.mark.asyncio
async def test_judge_skips_unrelated_candidates(store):
    # No shared entity/headline token → not even a candidate → no model call.
    pushed: list[dict] = []
    sampler = _SameEventSampler([0])
    m = _judge_matcher(store, pushed, sampler)
    await m.on_summary(_summary(
        story_id="st1", headline="Zelensky visits Washington",
        entities=["Zelensky", "Ukraine", "Washington"], topics=["diplomacy"]))
    other = await m.on_summary(_summary(
        story_id="st2", headline="Typhoon makes landfall in the Philippines",
        entities=["Philippines", "Manila"], topics=["disaster"]))
    assert [f["kind"] for f in other] == ["breaking"]
    assert sampler.calls == []           # unrelated → the judge is not spent


@pytest.mark.asyncio
async def test_judge_dedupes_across_alert_levels_per_recipient(store):
    """Level-agnostic, recipient-scoped dedupe: a story breaks (broadcast), then
    a reworded duplicate matches a WATCH on a session that received the
    broadcast. The watch-level alert must be suppressed even though it fires at a
    different level than the breaking one — old per-key scoping missed this."""
    store.add_watch(session_id="s1", subject="kyiv",
                    created_at=BASE)
    pushed: list[dict] = []
    sampler = _SameEventSampler([0])
    m = _judge_matcher(store, pushed, sampler)
    # A: breaks globally; the summarizer did not judge it relevant to "kyiv".
    first = await m.on_summary(_summary(
        story_id="st1", headline="Zelensky visits Washington",
        entities=["Zelensky", "Ukraine", "Washington"], topics=["diplomacy"],
        relevance={}))
    assert [f["kind"] for f in first] == ["breaking"]
    # B: reworded duplicate of A; this one IS judged relevant to "kyiv". Its
    # entity Jaccard vs A is far below the lexical bar, so only the recipient-
    # scoped judge — seeing the broadcast s1 already got — can catch it.
    dup = await m.on_summary(_summary(
        story_id="st2",
        headline="Ukrainian leader meets Trump at White House for talks",
        entities=["Zelensky", "Trump", "Kyiv"], topics=["diplomacy"],
        relevance={"kyiv": 0.9}))
    assert dup == []                     # suppressed across the level boundary
    assert len(pushed) == 1              # s1 was notified exactly once


@pytest.mark.asyncio
async def test_judge_degrades_when_sampler_unavailable(store):
    pushed: list[dict] = []
    sampler = _SameEventSampler([0], available=False)
    m = _judge_matcher(store, pushed, sampler)
    await m.on_summary(_summary(
        story_id="st1", headline="Zelensky visits Washington",
        entities=["Zelensky", "Ukraine", "Washington"], topics=["diplomacy"]))
    other = await m.on_summary(_summary(
        story_id="st2",
        headline="Ukrainian leader meets Trump at White House for talks",
        entities=["Zelensky", "Trump", "White House"], topics=["diplomacy"]))
    assert [f["kind"] for f in other] == ["breaking"]  # no judge → fires
    assert sampler.calls == []


# --- fallback summaries reach the matcher (no-model alerting) ----------------

class _DownSampler:
    def available(self):
        return False

    async def sample(self, **kw):  # pragma: no cover - never reached
        return None


@pytest.mark.asyncio
async def test_breaking_fallback_delivers_breaking_but_no_subject_match(store):
    """NO sampling at all. Relevance is the summarizer's verdict, and the
    fallback path never ran one — so a watcher gets the deterministic breaking
    alert and nothing subject-specific, rather than a lexical guess."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    service = NewsMcpService(store=store, clock=lambda: BASE + 10,
                             breaking_scope="all")
    gate = alerts.AlertGate(store, alerts.AlertConfig(breaking_min_sources=1))
    matcher = alerts.AlertMatcher(store, gate, gate.cfg, service.push_alert,
                                  clock=lambda: BASE + 10)
    disp = SamplingDispatcher(store, _DownSampler(), clock=lambda: BASE + 10,
                              on_summary=matcher.on_summary)
    store.write_articles([{
        "id": "a-1", "title": "US strikes Iran for seventh night in a row",
        "url": "https://a.test/1", "source": "a", "region": "IR",
        "language": "en", "published": BASE, "summary": None}], fetched=BASE)
    tag = await disp.process_one("a-1")
    assert tag == "deferred"  # stand-in posted; the article waits for a model
    out = await service.news_wait_alert(
        timeout=1, consumer_id="test-pump", session_ids=["s1"])
    assert out["timed_out"] is False
    kinds = [f.get("kind") for f in out["findings"]]
    assert kinds == ["breaking"]
    assert out["findings"][0]["url"] == "https://a.test/1"


@pytest.mark.asyncio
async def test_fallback_echoes_cluster_into_one_story_one_alert(store):
    # Three feeds echo one event with near-identical titles; fallback mode must
    # still deliver ONE story and ONE gated alert, not one per feed. Model-less,
    # so the alert is the deterministic breaking one (see the test above).
    store.add_watch(session_id="s1", subject="iran",
                    created_at=BASE)
    service = NewsMcpService(store=store, clock=lambda: BASE + 10,
                             breaking_scope="all")
    gate = alerts.AlertGate(store, alerts.AlertConfig(breaking_min_sources=1))
    matcher = alerts.AlertMatcher(store, gate, gate.cfg, service.push_alert,
                                  clock=lambda: BASE + 10)
    disp = SamplingDispatcher(store, _DownSampler(), clock=lambda: BASE + 10,
                              on_summary=matcher.on_summary)
    titles = ["US strikes Iran for seventh night in a row",
              "US strikes Iran for a seventh night",
              "Seventh night in a row of US strikes on Iran"]
    store.write_articles([
        {"id": f"src{i}-1", "title": t, "url": f"https://src{i}.test/1",
         "source": f"src{i}", "region": "IR", "language": "en",
         "published": BASE, "summary": None}
        for i, t in enumerate(titles)], fetched=BASE)
    for i in range(3):
        await disp.process_one(f"src{i}-1")
    story_ids = {store.get_article(f"src{i}-1")["story_id"] for i in range(3)}
    assert len(story_ids) == 1
    out = await service.news_wait_alert(
        timeout=1, consumer_id="test-pump", session_ids=["s1"])
    assert [f.get("kind") for f in out["findings"]] == ["breaking"]  # echoes deduped


# --- end-to-end: pipeline → matcher → gate → news_wait_alert  ------

class _Sampler:
    """Fake bridge sampler: gate + summary JSON for a corroborated story."""

    def available(self):
        return True

    async def sample(self, *, system, user, max_tokens, temperature):
        if "wire editor" in system:            # summary stage
            # The same call carries the relevance verdict: the prompt
            # numbers the active subjects and the reply scores them.
            assert "alert subjects:" in user and "0: iran war" in user
            return json.dumps({
                "headline_en": "Missile strike on Tehran, casualties reported",
                "summary_en": "Multiple outlets report a missile strike on "
                              "Tehran. Casualties are reported.",
                "severity": "critical",
                "watches": [{"i": 0, "score": 0.95}]})
        return json.dumps({                    # significance gate stage
            "significant": True, "severity": "critical",
            "entities": ["Iran", "Tehran"], "topics": ["conflict"],
            "headline_en": "Missile strike on Tehran"})


def _article(source, *, title):
    return {"id": f"{source}-1", "title": title,
            "url": f"https://{source}.test/1", "source": source,
            "region": "IR", "language": "en", "published": BASE, "summary": None}


@pytest.mark.asyncio
async def test_watch_produces_one_narrated_alert_per_story(store):
    # A phone (session s1) watches "iran war".
    wid = store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    service = NewsMcpService(store=store, clock=lambda: BASE + 10)
    gate = alerts.AlertGate(store, alerts.AlertConfig(breaking_min_sources=2))
    matcher = alerts.AlertMatcher(store, gate, gate.cfg, service.push_alert,
                                  clock=lambda: BASE + 10)
    disp = SamplingDispatcher(store, _Sampler(), summary_min_sources=2,
                              clock=lambda: BASE + 10,
                              on_summary=matcher.on_summary)

    # Two sources on ONE event cluster into one story and cross the summary
    # threshold, firing the alert path.
    store.write_articles([
        _article("reuters", title="Missile strike hits Tehran, casualties"),
        _article("apnews", title="Tehran hit by missile strike, officials say"),
    ], fetched=BASE)
    for aid in ("reuters-1", "apnews-1"):
        await disp.process_one(aid)

    # Exactly one story fired; the queue holds its subject_match (+ breaking).
    out = await service.news_wait_alert(
        timeout=1, consumer_id="test-pump", session_ids=["s1"])
    assert out["timed_out"] is False
    subject_alerts = [f for f in out["findings"]
                      if f.get("kind") == "subject_match"]
    assert len(subject_alerts) == 1
    alert = subject_alerts[0]
    assert alert["matched_subject"] == "iran war"
    assert alert["session_id"] == "s1"
    assert alert["severity"] == "critical"
    assert alert["url"] == "https://apnews.test/1"
    # The citation is the exact article row the url came from: raw feed title,
    # source name and publication date and time, not the LLM-written headline.
    published = store.get_article("apnews-1")["published"]
    assert alert["article"] == {
        "title": "Tehran hit by missile strike, officials say",
        "source": "apnews", "url": "https://apnews.test/1",
        "published": published,
        "published_at": format_news_time(published)}
    assert alert["article"]["published_at"]
    assert "Tehran" in alert["summary"]
    # The gate recorded the episode so a repeat does not re-page.
    story_id = store.get_article("reuters-1")["story_id"]
    assert store.get_alert_state(story_id, f"w:{wid}")["fire_count"] == 1


# --- asymmetric entity bags (the paraphrased-duplicate leak) ----------------

# Verbatim from a live run: one story's cluster had absorbed an unrelated
# Mexico/Sheinbaum item, so its entity bag is half again as large as the other's
# and the symmetric Jaccard (0.35) fell under dedup_similarity — while the two
# headlines plainly describe one signing. Four copies of this event reached one
# recipient in eight hours.
_SANCTIONS_A = dict(
    headline="Trump signs sweeping Russia sanctions over Ukraine war",
    entities=["Claudia", "Congress", "Donald", "House", "India", "Kremlin",
              "Mexico", "Representatives", "Russia", "Sheinbaum", "States",
              "Trump", "Ukraine", "United"],
    topics=["conflict", "sanctions"])
_SANCTIONS_B = dict(
    headline="Trump signs sweeping US sanctions bill targeting Russia",
    entities=["Act", "China", "Donald", "Graham", "India", "Russia", "States",
              "Trump", "United"],
    topics=["conflict", "geopolitics", "sanctions"])


def test_fingerprint_duplicate_sees_through_asymmetric_entity_bags():
    cfg = alerts.AlertConfig()
    a = alerts.alert_fingerprint(**_SANCTIONS_A)
    b = alerts.alert_fingerprint(**_SANCTIONS_B)
    assert alerts.fingerprint_duplicate(a, b, cfg)
    assert alerts.fingerprint_duplicate(b, a, cfg)          # symmetric verdict


def test_fingerprint_weak_entity_prior_needs_the_strong_headline_bar():
    """Containment is the weaker prior, so topic overlap alone must not merge:
    'Tusk warns Russia may strike NATO' and the sanctions signing share actors
    and both topics, and are different events."""
    cfg = alerts.AlertConfig()
    warn = alerts.alert_fingerprint(
        headline="Polish PM Donald Tusk warns Russia may strike NATO allies",
        entities=["Donald", "NATO", "Poland", "Russia", "Tusk", "Ukraine"],
        topics=["conflict", "sanctions"])
    assert not alerts.fingerprint_duplicate(
        alerts.alert_fingerprint(**_SANCTIONS_A), warn, cfg)


def test_fingerprint_entity_containment_can_be_disabled():
    cfg = alerts.AlertConfig(dedup_entity_containment=0.0)
    assert not alerts.fingerprint_duplicate(
        alerts.alert_fingerprint(**_SANCTIONS_A),
        alerts.alert_fingerprint(**_SANCTIONS_B), cfg)


@pytest.mark.asyncio
async def test_matcher_dedupes_reprint_with_an_oversized_entity_bag(store):
    store.add_watch(session_id="s1", subject="russia sanctions", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    first = await m.on_summary(_summary(story_id="st1", **_SANCTIONS_A))
    assert {f["kind"] for f in first} == {"subject_match", "breaking"}
    assert await m.on_summary(_summary(story_id="st2", **_SANCTIONS_B)) == []


# --- cross-LEVEL dedupe: one story must reach a recipient once -------------

@pytest.mark.asyncio
async def test_breaking_excludes_recipients_of_the_subject_match(store):
    """A watched story that also crosses the breaking threshold fires both
    alerts at once. The watcher must not receive both copies — the breaking
    finding carries the exclusion the pump applies when it resolves
    recipients."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary())
    breaking = next(f for f in findings if f["kind"] == "breaking")
    subject = next(f for f in findings if f["kind"] == "subject_match")
    assert breaking["exclude_session_ids"] == ["s1"]
    assert "exclude_session_ids" not in subject


@pytest.mark.asyncio
async def test_breaking_has_no_exclusion_when_no_watch_matched(store):
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary())
    assert [f["kind"] for f in findings] == ["breaking"]
    assert "exclude_session_ids" not in findings[0]


@pytest.mark.asyncio
async def test_watch_alert_skipped_when_the_broadcast_already_carried_it(store):
    """The reverse order: the story broke first, the watch was added after.
    The watcher already has it, so the subject match must not page again."""
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(cooldown_secs=0))
    assert [f["kind"] for f in await m.on_summary(_summary())] == ["breaking"]
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    # Same story, escalated — the gate would let a new key through.
    later = await m.on_summary(_summary(severity="critical", source_count=9))
    assert [f["kind"] for f in later] == ["breaking"]


@pytest.mark.asyncio
async def test_two_watches_of_one_session_page_that_session_once(store):
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    store.add_watch(session_id="s1", subject="tehran strikes", created_at=BASE)
    store.add_watch(session_id="s2", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary())
    subject = [f for f in findings if f["kind"] == "subject_match"]
    assert sorted(f["session_id"] for f in subject) == ["s1", "s2"]


@pytest.mark.asyncio
async def test_cross_level_dedupe_still_allows_a_watch_escalation(store):
    """A watch's own re-fire is its episode, owned by the temporal gate — the
    cross-level rule must not mistake its own earlier row for someone else's."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(cooldown_secs=0))
    await m.on_summary(_summary(severity="warning", source_count=3))
    escalated = await m.on_summary(_summary(severity="critical",
                                            source_count=9))
    assert "subject_match" in {f["kind"] for f in escalated}


# --- config validation for the new knobs -----------------------------------

def test_alerts_settings_validates_breaking_scope_and_containment():
    assert cfgmod.alerts_settings({})["breaking_scope"] == "off"
    assert cfgmod.alerts_settings({})["dedup_entity_containment"] == 0.6
    assert cfgmod.alerts_settings(
        {"alerts": {"breaking_scope": "ALL"}})["breaking_scope"] == "all"
    # A typo must not silently widen the audience back to every recipient.
    assert cfgmod.alerts_settings(
        {"alerts": {"breaking_scope": "everyone"}})["breaking_scope"] == "off"
    assert cfgmod.alerts_settings(
        {"alerts": {"dedup_entity_containment": 4}})[
            "dedup_entity_containment"] == 1.0


def test_shipped_config_matches_the_alert_defaults():
    """config.json is what installs actually run with; a knob added only to the
    defaults would never reach a deployed service."""
    shipped = cfgmod.alerts_settings(
        cfgmod.load_config(str(_ROOT / "config.json")))
    # Alerts are opt-in: a shipped install sends nothing nobody asked for.
    assert shipped["breaking_scope"] == "off"
    assert 0.0 <= shipped["dedup_entity_containment"] <= 1.0


@pytest.mark.asyncio
async def test_watch_added_after_a_broadcast_still_gets_its_first_alert(store):
    """A broadcast's audience is resolved at lease time and covers only the
    sessions that already held a watch, so an earlier broadcast never reached
    a watch created afterwards and must not suppress its first match."""
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(cooldown_secs=0))
    assert [f["kind"] for f in await m.on_summary(_summary())] == ["breaking"]
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE + 1)
    later = await m.on_summary(_summary(severity="critical", source_count=9))
    assert {f["kind"] for f in later} == {"subject_match", "breaking"}


# --- subject matching: the summarizer's relevance score ---------------------

@pytest.mark.asyncio
async def test_watch_fires_on_a_score_above_its_floor(store):
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary(relevance={"iran war": 0.9}))
    subj = next(f for f in findings if f["kind"] == "subject_match")
    assert subj["matched_subject"] == "iran war"
    # The verdict rides the finding: a model judgement, unlike a keyword hit,
    # cannot be reconstructed after the fact.
    assert subj["relevance"] == 0.9


@pytest.mark.asyncio
async def test_watch_stays_quiet_below_its_floor(store):
    """The "too many unrelated alerts" report: an incidental connection scores
    low and must not page."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking_min_sources=99))
    assert await m.on_summary(_summary(relevance={"iran war": 0.25})) == []


@pytest.mark.asyncio
async def test_per_watch_relevance_min_overrides_the_default(store):
    """The single dial for a watch that is too chatty — no prompt edit."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE,
                    relevance_min=0.9)
    store.add_watch(session_id="s2", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary(relevance={"iran war": 0.7}))
    subj = [f for f in findings if f["kind"] == "subject_match"]
    assert [f["session_id"] for f in subj] == ["s2"]   # s1's 0.9 floor holds


@pytest.mark.asyncio
async def test_unscored_subject_never_alerts(store):
    """A missing verdict means "no subject alert", never "everything matches" —
    the same shape the model-less breaking fallback produces."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking_min_sources=99))
    assert await m.on_summary(_summary(relevance={})) == []
    payload = _summary()
    del payload["watch_relevance"]                       # fallback path shape
    assert await m.on_summary(payload) == []


@pytest.mark.asyncio
async def test_relevance_does_not_bypass_the_severity_floor(store):
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE,
                    severity_min="critical")
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking_min_sources=99))
    assert await m.on_summary(_summary(
        severity="warning", relevance={"iran war": 1.0})) == []


@pytest.mark.asyncio
async def test_one_verdict_fans_out_to_every_session_watching_it(store):
    """Subjects are scored once and shared, as the old judge's grouping did."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    store.add_watch(session_id="s2", subject="Iran War", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed)
    findings = await m.on_summary(_summary(relevance={"iran war": 0.8}))
    subj = [f for f in findings if f["kind"] == "subject_match"]
    assert sorted(f["session_id"] for f in subj) == ["s1", "s2"]




def test_default_floor_admits_a_knock_on_effect(store):
    """0.5 is the summarizer's "knock-on effect worth knowing about" band —
    oil prices moving because of the war. The first floor (0.6) excluded it and
    was measurably too tight; so was 0.45, because an unsure model answers in
    the undefined 0.3-0.4 gap rather than committing to 0.5."""
    assert alerts.AlertConfig().relevance_min == 0.35


@pytest.mark.asyncio
async def test_knock_on_score_fires_but_a_passing_mention_does_not(store):
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking_min_sources=99))
    fired = await m.on_summary(_summary(
        story_id="st-oil", relevance={"iran war": 0.5}))
    assert [f["kind"] for f in fired] == ["subject_match"]
    # 0.2 — "merely mentions a party, or the same country on an unrelated
    # matter" — is what the subject itself rules out.
    assert await m.on_summary(_summary(
        story_id="st-airshow", relevance={"iran war": 0.2})) == []


@pytest.mark.asyncio
async def test_every_verdict_is_logged_for_tuning(store, caplog):
    """A watch that never alerts must not look the same whether it scored just
    under the floor or was never scored — those need opposite fixes."""
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    store.add_watch(session_id="s1", subject="oil prices", created_at=BASE)
    store.add_watch(session_id="s1", subject="kyiv", created_at=BASE)
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking_min_sources=99))
    with caplog.at_level("INFO", logger="y_news.alerts"):
        await m.on_summary(_summary(
            relevance={"iran war": 0.9, "oil prices": 0.3}))
    line = next(r.getMessage() for r in caplog.records
                if r.getMessage().startswith("relevance "))
    assert "'iran war' 0.90 FIRED" in line
    assert "'oil prices' 0.30 < 0.35" in line
    assert "'kyiv' not scored" in line


# --- new developments inside one long-lived story ---------------------------
#
# Clustering keys on shared entities over 48 h, so a broad subject's reports
# collapse into a few stories that keep absorbing new events. One alert per
# story per watch then meant one alert per story per DAY.

_UA = {"ukraine russia war": 0.9}


def _ua(headline, **kw):
    return _summary(story_id="st-ua", headline=headline, summary=headline,
                    severity="warning", source_count=2,
                    entities=["Ukraine", "Russia", "Kyiv"], topics=["war"],
                    **{"relevance": _UA, **kw})


def _dev_matcher(store, pushed, now_ref, *, sampler=None, **cfg):
    cfg.setdefault("breaking_min_sources", 99)
    gate = alerts.AlertGate(store, alerts.AlertConfig(**cfg))
    return alerts.AlertMatcher(store, gate, gate.cfg, pushed.append,
                               clock=lambda: now_ref[0], sampler=sampler)


@pytest.mark.asyncio
async def test_new_development_in_the_same_story_refires(store):
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now)
    assert len(await m.on_summary(_ua(
        "Russian drones hit Odesa port, three dead"))) == 1
    now[0] += 1200
    later = await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid"))
    assert [f["kind"] for f in later] == ["subject_match"]
    assert later[0]["id"].endswith(":2")  # the story's second fire
    assert len(pushed) == 2


@pytest.mark.asyncio
async def test_new_development_waits_out_the_spacing(store):
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now, development_min_secs=900)
    await m.on_summary(_ua("Russian drones hit Odesa port, three dead"))
    now[0] += 300
    assert await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid")) == []
    now[0] += 900
    assert len(await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid"))) == 1


@pytest.mark.asyncio
async def test_reworded_resummary_is_not_a_new_development(store):
    """The summarizer re-words the same story on every pass; that must not
    page again."""
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now)
    await m.on_summary(_ua("Russian drones hit Odesa port, three dead"))
    now[0] += 3600
    assert await m.on_summary(_ua(
        "Three dead as Russian drones hit port of Odesa")) == []


@pytest.mark.asyncio
async def test_developments_are_compared_to_everything_already_sent(store):
    """A story that went A → B → A-again must not re-send A: the comparison is
    against every delivered development, not just the latest headline."""
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now)
    await m.on_summary(_ua("Russian drones hit Odesa port, three dead"))
    now[0] += 1000
    await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid"))
    now[0] += 1000
    assert await m.on_summary(_ua(
        "Odesa port hit by Russian drones, three dead")) == []
    assert len(pushed) == 2


@pytest.mark.asyncio
async def test_development_refire_can_be_switched_off(store):
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now, development_refire=False)
    await m.on_summary(_ua("Russian drones hit Odesa port, three dead"))
    now[0] += 3600
    assert await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid")) == []


@pytest.mark.asyncio
async def test_judge_can_veto_a_lexically_new_development(store):
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    sampler = _SameEventSampler([0])
    m = _dev_matcher(store, pushed, now, sampler=sampler, dedup_judge=True)
    await m.on_summary(_ua("Russian drones hit Odesa port, three dead"))
    now[0] += 3600
    assert await m.on_summary(_ua(
        "Black Sea harbour struck overnight in unmanned aircraft raid")) == []
    assert sampler.calls and "Odesa" in sampler.calls[-1]


@pytest.mark.asyncio
async def test_judge_saying_distinct_lets_the_development_through(store):
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now, sampler=_SameEventSampler([]),
                     dedup_judge=True)
    await m.on_summary(_ua("Russian drones hit Odesa port, three dead"))
    now[0] += 3600
    assert len(await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid"))) == 1


@pytest.mark.asyncio
async def test_watcher_gets_a_new_development_after_the_broadcast(store):
    """The story broke as a broadcast (which the watcher received); a later
    development in it must still reach them through the watch — but the
    broadcast's own event must not."""
    store.add_watch(session_id="s1", subject="ukraine russia war",
                    created_at=BASE)
    now, pushed = [BASE], []
    m = _dev_matcher(store, pushed, now, breaking_min_sources=2)
    first = await m.on_summary(_ua(
        "Russian drones hit Odesa port, three dead", relevance={}))
    assert [f["kind"] for f in first] == ["breaking"]
    now[0] += 1200
    same = await m.on_summary(_ua("Three dead as Russian drones hit Odesa port"))
    assert same == []
    now[0] += 1200
    new = await m.on_summary(_ua(
        "Zelensky meets Trump in Washington over air defence aid"))
    assert [f["kind"] for f in new] == ["subject_match"]


def test_delivered_headlines_skip_a_broadcast_older_than_the_watch(store):
    fp = alerts.alert_fingerprint(headline="Russian drones hit Odesa port",
                                  entities=["Ukraine"])
    store.record_alert_fingerprint("global", "st-ua", fp, BASE,
                                   headline_en="Russian drones hit Odesa port")
    toks, heads = store.story_delivered_headlines(
        "st-ua", session_id="s1", since_ts=0, broadcast_since_ts=BASE + 1)
    assert toks == set() and heads == []
    toks, heads = store.story_delivered_headlines(
        "st-ua", session_id="s1", since_ts=0, broadcast_since_ts=BASE)
    assert "odesa" in toks and heads == ["Russian drones hit Odesa port"]


def test_shipped_config_enables_development_refire():
    shipped = cfgmod.alerts_settings(
        cfgmod.load_config(str(_ROOT / "config.json")))
    assert shipped["development_refire"] is True
    assert shipped["development_min_secs"] == 900


@pytest.mark.asyncio
async def test_breaking_off_queues_no_broadcast(store):
    """With broadcasts off, a big story nobody watches produces nothing, and a
    watched one produces only its subject match."""
    pushed: list[dict] = []
    m = _matcher(store, pushed, cfg=alerts.AlertConfig(breaking=False))
    assert await m.on_summary(_summary()) == []
    store.add_watch(session_id="s1", subject="iran war", created_at=BASE)
    fired = await m.on_summary(_summary(story_id="st2", headline="Other"))
    assert [f["kind"] for f in fired] == ["subject_match"]
    assert fired[0]["session_id"] == "s1"
