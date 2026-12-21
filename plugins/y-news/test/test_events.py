# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Event-ledger tests: schema, deterministic extraction,
episode clustering, state snapshots, typed relations, and the news_events /
news_chart read tools."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news.events import migrate, Ledger  # noqa: E402
from y_news.events.extract import validate_events, events_prompt  # noqa: E402
from y_news.events.ingest import LedgerIngest  # noqa: E402
from y_news.events.maintenance import EpisodeMaintainer  # noqa: E402
from y_news.events.tools import EventsService  # noqa: E402
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000
DAY = 86400


@pytest.fixture
def ledger(tmp_path):
    with Store(tmp_path / "news.db") as st:
        migrate(st.conn)
        yield Ledger(st)


def _seed_story(store, story_id, *, entities, sources=("reuters",),
                region="IR", ts=BASE, title="headline"):
    for i, src in enumerate(sources):
        aid = f"{story_id}-{src}-{i}"
        store.write_articles([{
            "id": aid, "title": title, "url": f"https://{src}.test/{i}",
            "source": src, "region": region, "language": "en",
            "published": ts, "summary": None}], fetched=ts)
        store.conn.execute("UPDATE article SET story_id=? WHERE id=?",
                           (story_id, aid))
    store.conn.commit()
    store.upsert_story(story_id, first_ts=ts, last_ts=ts,
                       article_count=len(sources), source_count=len(sources),
                       top_entities=list(entities))


def _payload(story_id, *, entities, events=None, severity="critical",
             first_seen=BASE):
    p = {"story_id": story_id, "headline": "h", "summary": "s",
         "severity": severity, "entities": list(entities),
         "first_seen": first_seen}
    if events is not None:
        p["events"] = events
    return p


# -- extraction validation ---------------------------------------------------

def test_events_prompt_caps_and_formats():
    frag = events_prompt(2)
    assert "events" in frag and "at MOST 2" in frag


def test_validate_drops_unknown_type_and_ungrounded_actor():
    raw = [
        {"type": "CONFLICT.STRIKE", "actor": "Israel", "target": "Iran"},
        {"type": "NOT_A_TYPE", "actor": "Israel"},          # unknown type
        {"type": "DIPLOMACY.TALKS", "actor": "Atlantis"},   # actor not entity
    ]
    out = validate_events(raw, entities=["Israel", "Iran"], first_seen=BASE,
                          observed_at=BASE)
    assert [c.event_type for c in out] == ["CONFLICT.STRIKE"]
    assert out[0].actor == "Israel"


def test_validate_no_entities_means_no_events():
    raw = [{"type": "CONFLICT.STRIKE", "actor": "Israel"}]
    assert validate_events(raw, entities=[], first_seen=BASE,
                           observed_at=BASE) == []


def test_validate_respects_max_events():
    raw = [{"type": "CONFLICT.STRIKE", "actor": "Israel", "target": "Iran"},
           {"type": "CONFLICT.CLASH", "actor": "Iran", "target": "Israel"},
           {"type": "DIPLOMACY.TALKS", "actor": "Israel"}]
    out = validate_events(raw, entities=["Israel", "Iran"], first_seen=BASE,
                          observed_at=BASE, max_events=2)
    assert len(out) == 2


def test_validate_garbage_array_is_empty():
    assert validate_events("not a list", entities=["x"], first_seen=BASE) == []
    assert validate_events(None, entities=["x"], first_seen=BASE) == []


# -- ingest: episodes + events -----------------------------------------------

async def test_ingest_opens_episode_and_persists_events(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran", "Isfahan"],
                sources=("reuters", "ap"))
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30,
                                    "max_events_per_summary": 2},
                       source_catalog={}, clock=lambda: BASE)
    eid = await ing.on_summary(_payload(
        "st1", entities=["Israel", "Iran", "Isfahan"],
        events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                 "target": "Iran", "location": "Isfahan"}]))
    assert eid == "ep_st1"
    evs = ledger.events_for_episode(eid)
    assert len(evs) == 1 and evs[0]["event_type"] == "CONFLICT.STRIKE"
    # evidence links both source articles → 2 groups (distinct feeds)
    assert ledger.event_source_groups(evs[0]["event_id"]) == 2
    ep = ledger.get_episode(eid)
    assert ep["event_count"] == 1 and ep["story_count"] == 1


async def test_ingest_dedupes_same_event_on_resummarize(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran"])
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    ev = [{"type": "CONFLICT.STRIKE", "actor": "Israel", "target": "Iran"}]
    await ing.on_summary(_payload("st1", entities=["Israel", "Iran"], events=ev))
    await ing.on_summary(_payload("st1", entities=["Israel", "Iran"], events=ev))
    assert len(ledger.events_for_episode("ep_st1")) == 1


async def test_ingest_clusters_related_stories_into_one_episode(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran", "Tehran"])
    _seed_story(store, "st2", entities=["Israel", "Iran", "IRGC"], ts=BASE + DAY)
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    e1 = await ing.on_summary(_payload("st1", entities=["Israel", "Iran", "Tehran"]))
    ing2 = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                        source_catalog={}, clock=lambda: BASE + DAY)
    e2 = await ing2.on_summary(_payload("st2", entities=["Israel", "Iran", "IRGC"]))
    assert e1 == e2  # entity overlap folds st2 into st1's episode
    assert sorted(ledger.episode_story_ids(e1)) == ["st1", "st2"]


async def test_ingest_unrelated_stories_stay_separate(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran"])
    _seed_story(store, "st2", entities=["Brazil", "Amazon"], ts=BASE + DAY)
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    e1 = await ing.on_summary(_payload("st1", entities=["Israel", "Iran"]))
    e2 = await ing.on_summary(_payload("st2", entities=["Brazil", "Amazon"]))
    assert e1 != e2


# -- maintenance: state + relations ------------------------------------------

async def test_maintenance_snapshot_and_stage(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran"])
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    eid = await ing.on_summary(_payload(
        "st1", entities=["Israel", "Iran"],
        events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                 "target": "Iran", "location": "Tehran"}]))
    mnt = EpisodeMaintainer(ledger, cfg={"snapshot_interval_secs": 900,
                                         "episode_window_days": 30,
                                         "relation_llm_candidates_per_cycle": 0},
                            sampler=None, clock=lambda: BASE)
    counts = await mnt.run_once()
    assert counts["snapshots"] == 1
    state = ledger.latest_episode_state(eid)
    assert state["intensity"] == 1.0 and state["stage"] in (
        "escalating", "building", "peaking")


async def test_maintenance_builds_typed_relations(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran"])
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    # talks first, then a strike a day later → escalates + precedes
    await ing.on_summary(_payload(
        "st1", entities=["Israel", "Iran"], severity="info",
        events=[{"type": "DIPLOMACY.TALKS", "actor": "Israel",
                 "target": "Iran"}]))
    ing2 = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                        source_catalog={}, clock=lambda: BASE + DAY)
    await ing2.on_summary(_payload(
        "st1", entities=["Israel", "Iran"],
        events=[{"type": "CONFLICT.STRIKE", "actor": "Iran",
                 "target": "Israel"}]))
    mnt = EpisodeMaintainer(ledger, cfg={"snapshot_interval_secs": 900,
                                         "episode_window_days": 30,
                                         "relation_llm_candidates_per_cycle": 0},
                            sampler=None, clock=lambda: BASE + DAY)
    await mnt.run_once()
    evs = ledger.events_for_episode("ep_st1")
    rels = ledger.relations_for([e["event_id"] for e in evs])
    types = {r["relation_type"] for r in rels}
    assert "precedes" in types
    assert "escalates" in types  # strike severity > talks severity


# -- read tools --------------------------------------------------------------

async def test_news_events_graph_and_as_of(ledger):
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran"])
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    await ing.on_summary(_payload(
        "st1", entities=["Israel", "Iran"],
        events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                 "target": "Iran"}]))
    svc = EventsService(ledger, clock=lambda: BASE + DAY)
    g = svc.news_events(since=BASE - DAY, as_of=BASE + DAY)
    assert g["event_count"] == 1 and g["episode_count"] == 1
    # as_of before the event → nothing visible (leakage guard)
    g0 = svc.news_events(since=BASE - DAY, as_of=BASE - 1)
    assert g0["event_count"] == 0



async def test_news_events_fits_the_budget_with_a_consistent_graph(ledger):
    """140 KB of events overflowed a 32k-token model. Under a tight budget the
    newest events are kept together with exactly their relations and episodes:
    a relation or episode never points at an event that is not shown."""
    from y_news import budget
    store = ledger._store
    for i in range(30):
        # Shared countries group stories into episodes (and relations); a
        # distinct leader per story keeps every event its own row.
        # (Letters, not digits: the dedupe key tokenizes names.)
        lands = ("Arland", "Borovia", "Cestria", "Dorne", "Elbonia", "Ferro")
        a, b = lands[i % 3], lands[i % 3 + 3]
        who = "Zed" + chr(97 + i % 26) + chr(97 + i // 26)
        sid = f"st{i}"
        _seed_story(store, sid, entities=[a, b, who], ts=BASE + i * 60)
        ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                           source_catalog={}, clock=lambda i=i: BASE + i * 60)
        await ing.on_summary(_payload(
            sid, entities=[a, b, who], first_seen=BASE + i * 60,
            events=[{"type": "CONFLICT.STRIKE", "actor": who, "target": b}]))
    mnt = EpisodeMaintainer(ledger, cfg={"snapshot_interval_secs": 900,
                                         "episode_window_days": 30,
                                         "relation_llm_candidates_per_cycle": 0},
                            sampler=None, clock=lambda: BASE + DAY)
    await mnt.run_once()

    full = EventsService(ledger, clock=lambda: BASE + DAY,
                         result_max_bytes=10_000_000).news_events(
        since=BASE - DAY, limit=1000)
    assert "context_trimmed" not in full and full["event_count"] >= 30
    assert full["relation_count"] > 0 and full["episode_count"] > 1

    out = EventsService(ledger, clock=lambda: BASE + DAY,
                        result_max_bytes=6000).news_events(
        since=BASE - DAY, limit=1000)
    assert budget.size(out) <= 6000
    assert 0 < out["event_count"] < full["event_count"]
    shown = {e["event_id"] for e in out["events"]}
    assert all(r["src_event_id"] in shown and r["dst_event_id"] in shown
               for r in out["relations"])
    assert {ep["episode_id"] for ep in out["episodes"]} == {
        e["episode_id"] for e in out["events"] if e["episode_id"]}
    # The newest ones are kept.
    newest = sorted((e["observed_at"] for e in full["events"]),
                    reverse=True)[:out["event_count"]]
    assert sorted((e["observed_at"] for e in out["events"]),
                  reverse=True) == newest
    assert out["context_trimmed"]["omitted"] == {
        "events (oldest)": full["event_count"] - out["event_count"]}
    assert out["event_count"] == len(out["events"])
    assert out["relation_count"] == len(out["relations"])

def test_news_chart_kinds_render(ledger):
    # Both are optional dependencys (requirements.txt): matplotlib renders every
    # kind, networkx lays out the "graph" one. Without them news_chart returns
    # available=False with a note, which is the degraded path, not a bug.
    pytest.importorskip("matplotlib")
    pytest.importorskip("networkx")
    store = ledger._store
    _seed_story(store, "st1", entities=["Israel", "Iran"])
    import asyncio
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: BASE)
    asyncio.run(ing.on_summary(_payload(
        "st1", entities=["Israel", "Iran"],
        events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                 "target": "Iran", "location": "Tehran"}])))
    svc = EventsService(ledger, clock=lambda: BASE + DAY)
    for kind in ("graph", "volume", "map", "timeline"):
        out = svc.news_chart(kind, "week", {}, BASE + DAY)
        assert out["available"] is True and out["image_b64"]


def test_news_chart_unknown_kind_falls_back_to_graph(ledger):
    svc = EventsService(ledger, clock=lambda: BASE)
    out = svc.news_chart("nonsense", "week", {}, BASE)
    assert out["kind"] == "graph"
