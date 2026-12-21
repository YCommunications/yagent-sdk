# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Sequential collector tests with injected sources, fetchers, and clock."""

from __future__ import annotations

import asyncio
import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news.collector import Collector, CollectorConfig  # noqa: E402
from y_news.mcp_server import NewsMcpService  # noqa: E402
from y_news.sources import FetchBatch, RssSource, SourceSpec  # noqa: E402

BASE = 1_700_000_000


class _Clock:
    def __init__(self, now=BASE):
        self.now = float(now)

    def __call__(self):
        return self.now

    def advance(self, seconds):
        self.now += seconds


def _source(name, *, enabled=True, interval=None, language="en"):
    block = {
        "name": name, "kind": "rss", "url": f"https://{name}.test/feed",
        "language": language, "region": "US", "enabled": enabled,
    }
    if interval is not None:
        block["min_interval_secs"] = interval
    return RssSource(SourceSpec.from_block(block))


def _headline(source, suffix="1", published=BASE):
    return {
        "id": f"{source}-{suffix}", "title": f"Headline {suffix}",
        "url": f"https://{source}.test/{suffix}", "source": source,
        "region": "US", "language": "en", "published": published,
        "summary": None,
    }


def _cfg(**kwargs):
    values = dict(
        inter_source_delay_secs=(0.0, 0.0), request_timeout_secs=0.1,
        min_source_interval_secs=0.0, backoff_max_secs=10.0,
        sweep_interval_secs=0.0,  # back-to-back sweeps unless a test sets one
    )
    values.update(kwargs)
    return CollectorConfig(**values)


@pytest.mark.asyncio
async def test_tick_is_round_robin_and_skips_disabled_sources():
    sources = [_source("a"), _source("off", enabled=False), _source("b")]
    order = []

    async def fetch(source):
        order.append(source.name)
        return FetchBatch([_headline(source.name)])

    collector = Collector(_cfg(), sources, fetcher=fetch)
    assert (await collector.tick()).source == "a"
    assert (await collector.tick()).source == "b"
    assert (await collector.tick()).source == "a"
    assert order == ["a", "b", "a"]
    assert collector.source_health()[1]["status"] == "disabled"


@pytest.mark.asyncio
async def test_exact_id_dedupe_only_sends_new_articles_to_callback():
    source = _source("a")
    batches = [
        FetchBatch([_headline("a", "1"), _headline("a", "2")]),
        FetchBatch([_headline("a", "1"), _headline("a", "2")]),
        FetchBatch([_headline("a", "2"), _headline("a", "3")]),
    ]
    admitted = []

    async def fetch(_source):
        return batches.pop(0)

    async def on_articles(items):
        admitted.append([item["id"] for item in items])

    collector = Collector(
        _cfg(), [source], fetcher=fetch, on_articles=on_articles,
        clock=_Clock())
    one = await collector.tick()
    two = await collector.tick()
    three = await collector.tick()
    assert [len(one.new_headlines), len(two.new_headlines),
            len(three.new_headlines)] == [2, 0, 1]
    assert admitted == [["a-1", "a-2"], ["a-3"]]
    assert collector.source_health()[0]["total_new_count"] == 3


@pytest.mark.asyncio
async def test_not_modified_preserves_latest_snapshot():
    source = _source("a")
    batches = [FetchBatch([_headline("a")]), FetchBatch(not_modified=True)]

    async def fetch(_source):
        return batches.pop(0)

    collector = Collector(_cfg(), [source], fetcher=fetch)
    await collector.tick()
    second = await collector.tick()
    assert second.not_modified is True
    assert [item["id"] for item in source.headlines()] == ["a-1"]
    health = collector.source_health()[0]
    assert health["status"] == "not_modified" and health["ok"] is True


@pytest.mark.asyncio
async def test_failure_backoff_is_exponential_capped_and_health_is_live():
    clock = _Clock()
    source = _source("a", interval=2)

    async def fail(_source):
        raise ConnectionError("upstream unavailable")

    collector = Collector(
        _cfg(backoff_max_secs=3), [source], fetcher=fail, clock=clock)
    first = await collector.tick()
    assert first.ok is False and "ConnectionError" in first.error
    health = collector.source_health()[0]
    assert health["status"] == "backoff"
    assert health["backing_off"] is True
    assert health["next_attempt"] == BASE + 2
    assert await collector.tick() is None

    clock.advance(2)
    await collector.tick()
    health = collector.source_health()[0]
    assert health["consecutive_failures"] == 2
    assert health["next_attempt"] == BASE + 5  # capped at three seconds


@pytest.mark.asyncio
async def test_hard_timeout_is_recorded_without_raising():
    async def slow(_source):
        await asyncio.sleep(10)
        return FetchBatch()

    collector = Collector(
        _cfg(request_timeout_secs=0.02), [_source("slow")], fetcher=slow)
    result = await collector.tick()
    assert result.ok is False and result.error == "timeout"
    assert collector.source_health()[0]["ok"] is False


@pytest.mark.asyncio
async def test_run_loop_never_fetches_sources_concurrently_and_stops():
    active = 0
    max_active = 0
    calls = 0

    async def fetch(source):
        nonlocal active, max_active, calls
        active += 1
        max_active = max(max_active, active)
        calls += 1
        await asyncio.sleep(0.005)
        active -= 1
        return FetchBatch([_headline(source.name, str(calls))])

    collector = Collector(
        _cfg(inter_source_delay_secs=(0.001, 0.002)),
        [_source("a"), _source("b")], fetcher=fetch)
    task = asyncio.create_task(collector.run())
    # Wait for the fetches rather than for a fixed time: every sleep here is
    # 1-5 ms, which the Windows event loop rounds up to its ~15.6 ms timer
    # tick, so a 60 ms window held only three fetches there.
    loop = asyncio.get_running_loop()
    deadline = loop.time() + 5
    while calls < 4 and loop.time() < deadline:
        await asyncio.sleep(0.01)
    collector.stop()
    await asyncio.wait_for(task, timeout=1)
    assert calls >= 4
    assert max_active == 1


@pytest.mark.asyncio
async def test_service_reads_collector_cache_and_reports_health():
    source = _source("a")

    async def fetch(_source):
        return FetchBatch([_headline("a")])

    collector = Collector(_cfg(), [source], fetcher=fetch, clock=_Clock())
    service = NewsMcpService(
        sources=[source], clock=lambda: BASE,
        health_provider=collector.source_health)
    await collector.tick()
    headlines = service.news_headlines()
    assert headlines["count"] == 1
    status = service.news_status()
    assert status["sources_healthy"] == 1
    assert status["sources_failing"] == 0
    assert status["source_health"][0]["last_new_count"] == 1


# --- Exact news + sweep cadence ---------------------------------------------

def _item(source, item_id, title, url=None, published=BASE):
    return {"id": item_id, "title": title,
            "url": url or f"https://{source}.test/{item_id}",
            "source": source, "region": "US", "language": "en",
            "published": published, "summary": None}


@pytest.mark.asyncio
async def test_reserved_items_are_dropped_before_they_are_stored():
    """BBC-style guid churn: the same article comes back under a new id. It
    must not be archived (or sent to the model) again — but a changed title
    under the same url is an update, and another outlet's identical title is
    corroboration, so both pass."""
    batches = {
        "a": [FetchBatch([_item("a", "g1", "Storm reaches category 5",
                                url="https://a.test/storm")]),
              FetchBatch([_item("a", "g2", "Storm reaches  Category 5",
                                url="https://a.test/storm"),
                          _item("a", "g3", "Storm weakens to category 4",
                                url="https://a.test/storm")])],
        "b": [FetchBatch([_item("b", "x1", "Storm reaches category 5")]),
              FetchBatch([])],
    }
    admitted = []

    async def fetch(source):
        return batches[source.name].pop(0)

    async def on_articles(items):
        admitted.extend(item["id"] for item in items)

    collector = Collector(_cfg(), [_source("a"), _source("b")],
                          fetcher=fetch, on_articles=on_articles,
                          clock=_Clock())
    await collector.sweep()
    await collector.sweep()
    assert admitted == ["g1", "x1", "g3"]
    health = {h["name"]: h for h in collector.source_health()}
    assert health["a"]["total_duplicate_count"] == 1

    # A restart seeds the same key from the archive.
    again = Collector(_cfg(), [_source("a")], on_articles=on_articles,
                      fetcher=lambda s: _async(FetchBatch(
                          [_item("a", "g9", "Storm reaches category 5")])),
                      seen_titles=[("a", "Storm reaches category 5", BASE)],
                      clock=_Clock())
    admitted.clear()
    await again.sweep()
    assert admitted == []


@pytest.mark.asyncio
async def test_exact_news_memory_ages_out_with_the_archive():
    """The seen maps forget what the archive forgets. In-process they used to
    remember forever while a restart reseeded only the retention window, so a
    title a source reuses (a daily briefing) was dropped for the life of the
    process and came back after every restart — and the sets only grew."""
    clock = _Clock()
    serial = iter(range(100))
    admitted = []

    async def fetch(source):
        return FetchBatch([_item("a", f"g{next(serial)}", "Morning briefing",
                                 published=clock.now)])

    collector = Collector(_cfg(), [_source("a")], fetcher=fetch, clock=clock,
                          on_articles=lambda items: admitted.extend(
                              i["id"] for i in items),
                          seen_ttl_secs=86400,
                          # Archived just past the window: already forgotten.
                          seen_titles=[("a", "Morning briefing",
                                        BASE - 86401)])
    await collector.sweep()
    assert admitted == ["g0"]
    clock.advance(3600)
    await collector.sweep()          # a re-serve inside the window: dropped
    assert admitted == ["g0"]
    clock.advance(86401)
    await collector.sweep()          # the next day's briefing: admitted
    assert admitted == ["g0", "g2"]
    # Pruned, not accumulated: only today's admission is left.
    assert len(collector._seen_keys) == 1
    assert set(collector._seen_ids) == {"g2"}


@pytest.mark.asyncio
async def test_items_are_seen_only_once_the_downstream_save_succeeded():
    attempts = []

    def on_articles(items):
        attempts.append([i["id"] for i in items])
        if len(attempts) == 1:
            raise RuntimeError("database is locked")

    batch = [_item("a", "g1", "Storm reaches category 5"),
             _item("a", "g2", "Storm reaches category 5")]  # guid churn
    collector = Collector(_cfg(), [_source("a")], on_articles=on_articles,
                          fetcher=lambda s: _async(FetchBatch(list(batch))),
                          clock=_Clock())
    await collector.sweep()          # the write fails...
    await collector.sweep()          # ...so the item is retried, not lost
    await collector.sweep()          # ...and once saved, never again
    assert attempts == [["g1"], ["g1"]]


async def _async(value):
    return value


@pytest.mark.asyncio
async def test_sweeps_start_on_the_interval_and_never_overlap():
    starts = []
    active = max_active = 0

    async def fetch(source):
        nonlocal active, max_active
        if source.name == "a":
            starts.append(asyncio.get_running_loop().time())
        active += 1
        max_active = max(max_active, active)
        await asyncio.sleep(0.01)
        active -= 1
        return FetchBatch([])

    collector = Collector(_cfg(sweep_interval_secs=0.1),
                          [_source("a"), _source("b")], fetcher=fetch)
    task = asyncio.create_task(collector.run())
    await asyncio.sleep(0.35)
    collector.stop()
    await asyncio.wait_for(task, timeout=1)
    # Every sweep polls every source; sweeps begin ~0.1s apart, measured from
    # the START of the previous one (not from its end).
    assert max_active == 1
    assert 3 <= len(starts) <= 5
    gaps = [b - a for a, b in zip(starts, starts[1:])]
    assert all(0.08 <= g <= 0.16 for g in gaps), gaps


@pytest.mark.asyncio
async def test_an_overrunning_sweep_is_followed_at_once_not_overlapped():
    active = max_active = calls = 0

    async def fetch(source):
        nonlocal active, max_active, calls
        calls += 1
        active += 1
        max_active = max(max_active, active)
        await asyncio.sleep(0.04)  # two sources = 0.08s > the 0.05s interval
        active -= 1
        return FetchBatch([])

    collector = Collector(_cfg(sweep_interval_secs=0.05),
                          [_source("a"), _source("b")], fetcher=fetch)
    task = asyncio.create_task(collector.run())
    await asyncio.sleep(0.3)
    collector.stop()
    await asyncio.wait_for(task, timeout=1)
    assert max_active == 1
    assert calls >= 6  # back to back: no idle gap after an overrun


def test_a_source_due_a_few_seconds_into_the_next_sweep_is_taken_on_it():
    clock = _Clock()
    source = _source("a", interval=300)
    collector = Collector(_cfg(sweep_interval_secs=300.0), [source],
                          clock=clock)
    collector._health["a"].next_attempt = BASE + 300  # polled at BASE
    clock.now = BASE + 296  # jitter put the next sweep 4s early
    assert collector._due_in_sweep(source)
    clock.now = BASE + 100  # but not a whole sweep early
    assert not collector._due_in_sweep(source)


# --- Admission window by published date -------------------------------------

HOUR = 3600


def _record(admitted):
    return lambda items: admitted.extend(i["id"] for i in items)


@pytest.mark.asyncio
async def test_first_poll_takes_the_last_day_and_never_undated_items():
    """A fresh archive used to take everything a feed listed — 634 of 1648
    articles on a new archive were over a day old, some years old (most-read
    boxes, archive links). Now: the last day only, and nothing undated."""
    clock = _Clock()
    admitted = []
    items = [
        _item("a", "fresh", "Fresh", published=BASE - 2 * HOUR),
        _item("a", "day-old", "Nearly a day old", published=BASE - 23 * HOUR),
        _item("a", "old", "Over a day old", published=BASE - 25 * HOUR),
        _item("a", "ancient", "Years old", published=BASE - 3 * 365 * 86400),
        _item("a", "undated", "No date at all", published=None),
    ]
    collector = Collector(_cfg(), [_source("a")], clock=clock,
                          fetcher=lambda s: _async(FetchBatch(list(items))),
                          on_articles=_record(admitted))
    [result] = await collector.sweep()
    assert admitted == ["fresh", "day-old"]
    assert (result.skipped_stale, result.skipped_undated) == (2, 1)
    # Refused ids are remembered: not weighed, or counted, again.
    clock.advance(300)
    await collector.sweep()
    health = collector.source_health()[0]
    assert (health["total_stale_count"], health["total_undated_count"]) == (2, 1)
    assert admitted == ["fresh", "day-old"]


@pytest.mark.asyncio
async def test_later_polls_take_what_came_out_since_the_last_one():
    """After its first poll a source admits what was published since its
    previous poll, less the overlap for items a feed lists late — not the
    whole day again, so a day-old item resurfacing in the feed stays out."""
    clock = _Clock()
    admitted = []
    batches = [
        FetchBatch([_item("a", "first", "First", published=BASE - HOUR)]),
        FetchBatch([
            # Listed late: published 40 min before the last poll.
            _item("a", "late", "Listed late", published=BASE - 40 * 60),
            # A day-old item surfacing in a most-read box.
            _item("a", "resurfaced", "Resurfaced", published=BASE - 20 * HOUR),
            _item("a", "new", "New", published=BASE + 200),
        ]),
    ]
    collector = Collector(_cfg(), [_source("a")], clock=clock,
                          fetcher=lambda s: _async(batches.pop(0)),
                          on_articles=_record(admitted))
    await collector.sweep()
    clock.advance(300)
    await collector.sweep()
    assert admitted == ["first", "late", "new"]


@pytest.mark.asyncio
async def test_restart_resumes_from_the_last_poll_but_at_most_8_hours_back():
    items = [
        _item("a", "h1", "One hour old", published=BASE - HOUR),
        _item("a", "h7", "Seven hours old", published=BASE - 7 * HOUR),
        _item("a", "h9", "Nine hours old", published=BASE - 9 * HOUR),
        _item("a", "h20", "Twenty hours old", published=BASE - 20 * HOUR),
    ]

    async def after(last_success):
        admitted = []
        collector = Collector(
            _cfg(), [_source("a")], clock=_Clock(),
            fetcher=lambda s: _async(FetchBatch(list(items))),
            on_articles=_record(admitted), last_success=last_success)
        await collector.sweep()
        return admitted

    # Down for 20 h: catch up on the last 8 h, not the 20 since the last poll.
    assert await after({"a": BASE - 20 * HOUR}) == ["h1", "h7"]
    # Down for 2 h: since the last poll, less the 1 h overlap.
    assert await after({"a": BASE - 2 * HOUR}) == ["h1"]
    # A persisted time ahead of this clock does not shut everything out.
    assert await after({"a": BASE + 10 * HOUR}) == ["h1"]
    # Never polled (a new archive, or a source just added): the last day.
    assert await after({}) == ["h1", "h7", "h9", "h20"]


@pytest.mark.asyncio
async def test_a_date_without_a_time_counts_as_any_hour_of_that_day():
    day_start = BASE - BASE % 86400       # 00:00 UTC of BASE's calendar day
    items = [
        {**_item("a", "today", "Dated today", published=day_start),
         "published_date_only": True},
        _item("a", "midnight", "Timed at midnight", published=day_start),
        {**_item("a", "older", "Dated two days ago",
                 published=day_start - 2 * 86400),
         "published_date_only": True},
    ]
    admitted = []
    collector = Collector(_cfg(), [_source("a")], clock=_Clock(),
                          fetcher=lambda s: _async(FetchBatch(items)),
                          on_articles=_record(admitted),
                          last_success={"a": BASE - 300})
    await collector.sweep()
    assert admitted == ["today"]
