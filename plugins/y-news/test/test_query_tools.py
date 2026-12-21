# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Query-module tests: news_search / news_story / news_digest.

Two layers, matching ``test_ynews_mcp_server``: the :class:`QueryService`
methods directly (deterministic, fast) plus an in-process FastMCP round-trip
proving the tools register onto the same server behind ``modules.query``.
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news.mcp_server import NewsMcpService, build_server, _PERSONA  # noqa: E402
from y_news.query_tools import (  # noqa: E402
    QueryService, register_query_tools, _QUERY_PERSONA)
from y_news.sources import format_news_time  # noqa: E402
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000
DAY = 86400


@pytest.fixture
def store(tmp_path):
    with Store(tmp_path / "news.db") as st:
        _seed(st)
        yield st


def _article(st, aid, *, source, url, title, region, fetched, story_id,
             published=None, language="en"):
    st.write_articles([{
        "id": aid, "source": source, "url": url, "title": title,
        "region": region, "language": language, "published": published,
        "summary": title,
    }], fetched=fetched)
    st.conn.execute("UPDATE article SET story_id = ? WHERE id = ?",
                    (story_id, aid))
    st.conn.commit()


def _seed(st):
    # s1 — Iran strike, two corroborating sources, warning, day window.
    _article(st, "a1", source="reuters", url="https://ex/a1",
             title="Strikes hit Isfahan", region="IR", fetched=BASE - 10,
             story_id="s1")
    _article(st, "a2", source="ap", url="https://ex/a2",
             title="Isfahan facility struck overnight", region="IR",
             fetched=BASE - 5, story_id="s1")
    st.write_summary(story_id="s1", headline_en="Strikes hit Isfahan facility",
                     summary_en="Multiple sources report an overnight strike.",
                     severity="warning", entities=["Iran", "IAEA"],
                     topics=["conflict", "energy"], sources=["reuters", "ap"],
                     source_count=2, first_seen=BASE - 10, ts=BASE)

    # s2 — markets, single source, info, later in the day window.
    _article(st, "b1", source="bbc", url="https://ex/b1", title="Markets rally",
             region="US", fetched=BASE + 90, story_id="s2")
    st.write_summary(story_id="s2", headline_en="Global markets rally",
                     summary_en="Equities climbed on easing tensions.",
                     severity="info", entities=["S&P 500"], topics=["economy"],
                     sources=["bbc"], source_count=1, first_seen=BASE + 90,
                     ts=BASE + 100)

    # s3 — old sports story, well outside a one-day window.
    _article(st, "c1", source="dw", url="https://ex/c1", title="Ancient final",
             region="DE", fetched=BASE - 100000, story_id="s3")
    st.write_summary(story_id="s3", headline_en="Ancient cup final replay",
                     summary_en="A retro match recap.", severity="info",
                     topics=["sports"], sources=["dw"], source_count=1,
                     ts=BASE - 100000)


# --- news_search ----------------------------------------------------------

def test_search_matches_and_cites_newest_url(store):
    qs = QueryService(store)
    out = qs.news_search("Isfahan")
    assert out["count"] == 1
    hit = out["results"][0]
    assert hit["story_id"] == "s1"
    assert hit["severity"] == "warning"
    assert hit["topics"] == ["conflict", "energy"]
    # Citation is the most-recent contributing article's link (a2 > a1).
    assert hit["url"] == "https://ex/a2"


def test_reports_give_the_cited_article_date_and_time(store):
    """Every story a report names carries its cited article's date and time,
    preformatted: a model handed only unix seconds cannot date it reliably."""
    store.conn.execute("UPDATE article SET published = ? WHERE id = 'a2'",
                       (BASE - 6,))
    store.conn.commit()
    when = format_news_time(BASE - 6)
    qs = QueryService(store)
    assert qs.news_search("Isfahan")["results"][0]["published_at"] == when
    story = qs.news_story("s1")
    assert story["latest_summary"]["published_at"] == when
    assert [a["published_at"] for a in story["timeline"]] == [None, when]
    digest = qs.news_digest("day", as_of=BASE + 200)
    assert digest["top"][0]["published_at"] == when
    conflict = next(t for t in digest["topics"] if t["topic"] == "conflict")
    assert conflict["stories"][0]["published_at"] == when


def test_search_empty_query_is_a_noop(store):
    out = QueryService(store).news_search("   ")
    assert out["count"] == 0 and out["results"] == []
    assert out["note"] == "empty query"


def test_search_region_filter(store):
    qs = QueryService(store)
    assert qs.news_search("markets", region="US")["count"] == 1
    # Same query, wrong region → no hit even though the summary matches.
    assert qs.news_search("markets", region="IR")["count"] == 0


def test_search_as_of_excludes_later_summaries(store):
    qs = QueryService(store)
    # s2's summary was written at BASE+100; as_of just before hides it.
    assert qs.news_search("markets", as_of=BASE + 50)["count"] == 0
    assert qs.news_search("markets", as_of=BASE + 100)["count"] == 1


def test_search_since_until_window(store):
    qs = QueryService(store)
    # "rally" (s2, ts BASE+100) is before a since floor past it → no hit.
    assert qs.news_search("rally", since=BASE + 200)["count"] == 0
    # s1's summary (ts BASE) is inside an until ceiling just after it.
    assert qs.news_search("Isfahan", until=BASE + 10)["count"] == 1


def test_search_degraded_like_path_still_filters(store):
    store.fts_enabled = False  # simulate a build without FTS5
    qs = QueryService(store)
    out = qs.news_search("Isfahan", region="IR")
    assert out["count"] == 1 and out["results"][0]["story_id"] == "s1"
    assert qs.news_search("Isfahan", region="US")["count"] == 0


# --- news_story -----------------------------------------------------------

def test_story_full_assembly(store):
    out = QueryService(store).news_story("s1")
    assert out["found"] is True
    assert [a["id"] for a in out["timeline"]] == ["a1", "a2"]  # oldest first
    assert out["sources"] == ["ap", "reuters"]  # sorted, distinct
    assert out["article_count"] == 2 and out["source_count"] == 2
    assert out["url"] == "https://ex/a2"
    assert out["latest_summary"]["headline_en"] == "Strikes hit Isfahan facility"
    assert len(out["summaries"]) == 1
    assert out["graph_neighbors"] is None  # needs the events module


def test_story_as_of_reconstructs_past_state(store):
    # Before a2 was fetched (BASE-5) and before the summary (BASE): only a1.
    out = QueryService(store).news_story("s1", as_of=BASE - 8)
    assert out["found"] is True
    assert [a["id"] for a in out["timeline"]] == ["a1"]
    assert out["summaries"] == [] and out["latest_summary"] is None
    assert out["url"] == "https://ex/a1"


def test_story_unknown_id_is_not_found(store):
    out = QueryService(store).news_story("nope")
    assert out["found"] is False and out["story_id"] == "nope"


def test_story_requires_id(store):
    with pytest.raises(ValueError, match="story_id"):
        QueryService(store).news_story("  ")


# --- news_digest ----------------------------------------------------------

def test_digest_groups_by_topic_and_ranks(store):
    out = QueryService(store).news_digest("day", as_of=BASE + 200)
    assert out["period"] == "day"
    assert out["story_count"] == 2  # s1 + s2, not the ancient s3
    # Cross-topic top list ranks the warning story above the info one.
    assert [s["story_id"] for s in out["top"]] == ["s1", "s2"]
    topics = {t["topic"]: t for t in out["topics"]}
    assert set(topics) == {"conflict", "energy", "economy"}
    assert topics["conflict"]["stories"][0]["story_id"] == "s1"
    assert topics["economy"]["stories"][0]["story_id"] == "s2"


def test_digest_unknown_period_clamps_to_day(store):
    out = QueryService(store).news_digest("fortnight", as_of=BASE + 200)
    assert out["period"] == "day"


def test_digest_hour_window_is_tighter(store):
    # s2 (BASE+100) is within the hour ending BASE+200; s1 (BASE) is 200s
    # before, still inside 3600s, so both land — but c1/s3 never do.
    out = QueryService(store).news_digest("hour", as_of=BASE + 200)
    ids = {s["story_id"] for s in out["top"]}
    assert ids == {"s1", "s2"}


def test_digest_as_of_hides_later_stories(store):
    out = QueryService(store).news_digest("day", as_of=BASE + 50)
    assert {s["story_id"] for s in out["top"]} == {"s1"}


def test_marker_topics_are_stripped_not_grouped(store):
    # The no-sampling fallback tags summaries topics=["machine_translation:none"]
    # — a provenance marker, not a topic. It must not become a digest bucket.
    store.write_summary(story_id="m1", headline_en="Untranslated breaking item",
                        severity="critical", topics=["machine_translation:none"],
                        sources=["reuters"], source_count=1, ts=BASE + 130)
    qs = QueryService(store)
    dig = qs.news_digest("day", as_of=BASE + 200)
    assert "machine_translation:none" not in {t["topic"] for t in dig["topics"]}
    story = next(s for s in dig["top"] if s["story_id"] == "m1")
    assert story["topics"] == []  # marker stripped off the topic surface
    assert story["markers"] == {"machine_translation": "none"}  # kept as provenance
    # A real topic alongside a marker survives; only the marker is removed.
    hit = qs.news_search("Isfahan")["results"][0]
    assert hit["topics"] == ["conflict", "energy"] and "markers" not in hit


def test_digest_story_without_topics_falls_under_general(store):
    store.write_summary(story_id="s4", headline_en="Untagged event",
                        severity="info", topics=[], sources=["x"],
                        source_count=1, ts=BASE + 120)
    out = QueryService(store).news_digest("day", as_of=BASE + 200)
    topics = {t["topic"] for t in out["topics"]}
    assert "general" in topics


# --- in-process MCP round-trip -------------------------------------------

def _parse(call_result):
    import json
    if isinstance(call_result, tuple):
        content, structured = call_result
        return structured if structured is not None else json.loads(content[0].text)
    return json.loads(call_result[0].text)


@pytest.mark.asyncio
async def test_register_adds_three_tools(store):
    svc = NewsMcpService(store=store)
    mcp = build_server(svc)
    register_query_tools(mcp, svc, store)
    tools = {t.name for t in await mcp.list_tools()}
    assert {"news_search", "news_story", "news_digest"} <= tools
    # Core tools are still there.
    assert {"news_status", "news_headlines", "news_watch"} <= tools


@pytest.mark.asyncio
async def test_round_trip_search_and_digest(store):
    svc = NewsMcpService(store=store)
    mcp = build_server(svc)
    register_query_tools(mcp, svc, store)
    found = _parse(await mcp.call_tool("news_search", {"query": "Isfahan"}))
    assert found["count"] == 1
    sid = found["results"][0]["story_id"]
    story = _parse(await mcp.call_tool("news_story", {"story_id": sid}))
    assert story["found"] is True and story["source_count"] == 2
    digest = _parse(await mcp.call_tool(
        "news_digest", {"period": "day", "as_of": BASE + 200}))
    assert digest["story_count"] == 2


def test_register_grows_persona(store):
    svc = NewsMcpService(store=store)
    mcp = build_server(svc)  # compiled persona, no override
    assert mcp.instructions == _PERSONA
    register_query_tools(mcp, svc, store)
    assert mcp.instructions == _PERSONA + _QUERY_PERSONA


def test_register_leaves_overridden_persona_untouched(store):
    svc = NewsMcpService(store=store)
    mcp = build_server(svc, instructions="CUSTOM_FILE_PERSONA")
    register_query_tools(mcp, svc, store)
    assert mcp.instructions == "CUSTOM_FILE_PERSONA"  # file override wins
