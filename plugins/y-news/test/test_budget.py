# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Context budget (y_news.budget): every tool result fits the model's window.

A 32k-token model choked on ``news_digest`` (~210 KB for one day) and
``news_events`` (~140 KB): the combined report was never written. These tests
pin the two halves of the fix — tools retrieve less (digest, story) and the
generic ``fit`` safety net drops whole rows, never cuts JSON — plus the FastMCP
hook that routes every registered tool through it.
"""

from __future__ import annotations

import json
import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import budget  # noqa: E402
from y_news.mcp_server import NewsMcpService, build_server  # noqa: E402
from y_news.query_tools import QueryService, register_query_tools  # noqa: E402
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000


# --- sizing ---------------------------------------------------------------

def test_default_budget_is_64_kb_at_32k_tokens():
    # 2/3 of a 32k window: ~22k tokens, 64 KB of compact JSON.
    assert budget.result_max_bytes() == 21845 * 3 == 65535
    assert budget.result_max_bytes(131072) == 87381 * 3
    assert budget.result_max_bytes(32768, result_tokens=1000) == 3000 + 1096
    assert budget.result_max_bytes(32768, result_tokens=2000) == 6000
    assert budget.result_max_bytes(100) == budget.MIN_RESULT_BYTES


def test_size_counts_utf8_bytes_of_compact_json():
    assert budget.size({"a": [1, 2]}) == len('{"a":[1,2]}')
    assert budget.size({"t": "日本"}) == len('{"t":""}') + 6


# --- fit ------------------------------------------------------------------

def _rows(n, width=100):
    return [{"i": i, "text": "x" * width} for i in range(n)]


def test_fit_returns_payload_untouched_when_it_fits():
    payload = {"rows": _rows(3)}
    assert budget.fit(payload, 10_000) is payload


def test_fit_drops_whole_rows_from_the_end_and_says_so():
    payload = {"rows": _rows(200), "note": "tool hint"}
    out = budget.fit(payload, 5000)
    assert budget.size(out) <= 5000
    kept = [r["i"] for r in out["rows"]]
    assert kept == list(range(len(kept)))          # head kept, ranked order
    assert all(r["text"] == "x" * 100 for r in out["rows"])  # rows intact
    assert out["context_trimmed"]["omitted"] == {"rows": 200 - len(kept)}
    # The tool's own hint survives; the trim note is appended to it.
    assert out["note"].startswith("tool hint ")
    assert "left out" in out["note"]
    assert len(payload["rows"]) == 200              # caller's dict unchanged


def test_fit_keep_policies():
    tail = budget.fit({"rows": _rows(100)}, 3000, keep={"rows": budget.TAIL})
    assert tail["rows"][-1]["i"] == 99 and tail["rows"][0]["i"] > 0
    ends = budget.fit({"rows": _rows(100)}, 3000, keep={"rows": budget.ENDS})
    idx = [r["i"] for r in ends["rows"]]
    assert idx[0] == 0 and idx[-1] == 99            # first report + latest


def test_fit_water_fills_the_biggest_list_first():
    out = budget.fit({"big": _rows(100), "small": _rows(3)}, 4000)
    assert len(out["small"]) == 3                   # untouched
    assert out["context_trimmed"]["omitted"] == {"big": 100 - len(out["big"])}


def test_fit_shortens_strings_when_rows_cannot_go():
    out = budget.fit({"rows": [{"text": "y" * 20_000}]}, 5000)
    assert budget.size(out) <= 5000
    assert out["rows"][0]["text"].endswith("…")
    assert out["context_trimmed"]["shortened_strings"] == 1


def test_fit_passes_chart_payloads_through():
    chart = {"image_b64": "A" * 50_000, "image_type": "png"}
    assert budget.fit(chart, 5000) is chart


def test_fit_count_finds_the_largest_k_that_fits():
    build = lambda k: {"rows": _rows(k)}   # noqa: E731
    k, out = budget.fit_count(build, 500, 5000)
    assert 1 <= k < 500 and len(out["rows"]) == k
    assert budget.size(out) <= 5000
    assert budget.size(build(k + 1)) > 5000 - 600   # k+1 no longer fits


# --- tools retrieve less ----------------------------------------------------

@pytest.fixture
def busy_store(tmp_path):
    """A day with 300 stories over 40 topics: topic t0 covers the most."""
    with Store(tmp_path / "news.db") as st:
        for i in range(300):
            topics = [f"t{i % 40}", f"t{i % 7}"] if i % 3 else [f"t{i % 40}"]
            st.write_summary(
                story_id=f"s{i}", headline_en=f"Headline number {i} " * 3,
                summary_en="Something happened somewhere today. " * 8,
                severity=("critical" if i % 50 == 0 else "info"),
                entities=["Alpha", "Beta", "Gamma"], topics=topics,
                sources=["reuters"], source_count=1 + i % 4,
                first_seen=BASE - 100, ts=BASE - i)
        yield st


def test_digest_fits_the_budget_and_favours_covered_topics(busy_store):
    limit = budget.result_max_bytes()
    out = QueryService(busy_store, result_max_bytes=limit).news_digest(
        "day", as_of=BASE + 10)
    assert budget.size(out) <= limit
    assert "context_trimmed" not in out              # sized, not cut
    assert out["story_count"] == 300 and len(out["top"]) == 12
    assert all("entities" not in s for s in out["top"])
    shown = {t["topic"]: t for t in out["topics"]}
    # Proportional slots: a heavily covered topic shows more stories than a
    # thin one, and topics are ordered by coverage.
    totals = [t["total"] for t in out["topics"]]
    assert totals == sorted(totals, reverse=True)
    biggest = out["topics"][0]
    assert biggest["count"] >= out["topics"][-1]["count"]
    assert biggest["count"] > 1
    # Topic buckets carry short references, not whole stories.
    ref = biggest["stories"][0]
    assert set(ref) == {"story_id", "headline_en", "severity", "source_count",
                        "url", "published_at"}
    if out.get("topics_omitted"):
        assert len(shown) + out["topics_omitted"] == 47
        assert "topics shown" in out["note"]


def test_digest_with_room_to_spare_is_complete(busy_store):
    out = QueryService(busy_store, result_max_bytes=10_000_000).news_digest(
        "day", as_of=BASE + 10)
    assert "topics_omitted" not in out and "note" not in out
    assert all(t["count"] == min(8, t["total"]) for t in out["topics"])


def test_story_keeps_first_and_latest_reports(tmp_path):
    with Store(tmp_path / "news.db") as st:
        for i in range(300):
            st.write_articles([{
                "id": f"a{i}", "source": f"src{i % 9}",
                "url": f"https://example.org/{i}", "title": f"Report {i} " * 4,
                "region": "IR", "language": "en", "published": None,
                "summary": "s"}], fetched=BASE + i)
            st.conn.execute("UPDATE article SET story_id='s1' WHERE id=?",
                            (f"a{i}",))
        st.conn.commit()
        st.write_summary(story_id="s1", headline_en="One long story",
                         summary_en="Summary.", severity="warning",
                         topics=["conflict"], sources=["src0"], source_count=9,
                         first_seen=BASE, ts=BASE + 400)
        out = QueryService(st, result_max_bytes=6000).news_story("s1")
    assert budget.size(out) <= 6000
    ids = [a["id"] for a in out["timeline"]]
    assert ids[0] == "a0" and ids[-1] == "a299"      # first report + latest
    assert out["article_count"] == 300 and out["source_count"] == 9
    assert out["context_trimmed"]["omitted"]["timeline"] == 300 - len(ids)


# --- every registered tool is budgeted ---------------------------------------

def _parse(call_result):
    if isinstance(call_result, tuple):
        content, structured = call_result
        return structured if structured is not None else json.loads(
            content[0].text)
    return json.loads(call_result[0].text)


@pytest.mark.asyncio
async def test_install_budgets_tools_and_keeps_their_schema(tmp_path):
    with Store(tmp_path / "news.db") as st:
        st.write_articles([{
            "id": f"h{i}", "source": "reuters", "url": f"https://ex/{i}",
            "title": f"Headline {i} " * 6, "region": "US", "language": "en",
            "published": BASE + i, "summary": "Long feed summary. " * 20}
            for i in range(100)], fetched=BASE)
        svc = NewsMcpService(store=st)
        mcp = build_server(svc)
        register_query_tools(mcp, svc, st)   # registered after install()
        tools = {t.name: t for t in await mcp.list_tools()}
        assert set(tools["news_headlines"].inputSchema["properties"]) == {
            "topic", "region", "language", "limit"}
        assert set(tools["news_digest"].inputSchema["properties"]) == {
            "period", "as_of"}
        assert tools["news_digest"].outputSchema   # structured output kept
        previous = budget.max_bytes()
        try:
            budget.configure(result_tokens=2000)   # 6000 bytes
            out = _parse(await mcp.call_tool("news_headlines", {"limit": 100}))
        finally:
            budget._max_bytes = previous
        assert budget.size(out) <= 6000
        assert 0 < len(out["headlines"]) < 100
        # Newest first, so the newest headlines are the ones kept.
        assert out["headlines"][0]["id"] == "h99"
        assert out["context_trimmed"]["omitted"]["headlines"] == (
            100 - len(out["headlines"]))


def test_alert_lease_tools_are_not_budgeted(tmp_path):
    with Store(tmp_path / "news.db") as st:
        mcp = build_server(NewsMcpService(store=st))
        manager = mcp._tool_manager
        assert not hasattr(manager.get_tool("news_wait_alert").fn,
                           "__wrapped__")
        assert not hasattr(manager.get_tool("news_ack_alert").fn,
                           "__wrapped__")
        assert hasattr(manager.get_tool("news_headlines").fn, "__wrapped__")
