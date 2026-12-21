# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""SQLite store tests: WAL schema, restart-safe dedupe, archive queries,
FTS5 sync, retention pruning, and the DB-backed service surface."""

from __future__ import annotations

import sqlite3
import sys
import threading
import time
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import alerts  # noqa: E402
from y_news import config as cfgmod  # noqa: E402
from y_news.collector import Collector, CollectorConfig  # noqa: E402
from y_news.mcp_server import NewsMcpService  # noqa: E402
from y_news.sources import (  # noqa: E402
    FetchBatch, RssSource, SourceSpec, format_news_time)
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000
DAY = 86400


def _headline(source, suffix="1", *, published=BASE, language="en",
              region="US", title=None, summary=None):
    return {
        "id": f"{source}-{suffix}", "title": title or f"Headline {suffix}",
        "url": f"https://{source}.test/{suffix}", "source": source,
        "region": region, "language": language, "published": published,
        "summary": summary,
    }


@pytest.fixture
def store(tmp_path):
    with Store(tmp_path / "news.db") as st:
        yield st


def test_open_creates_wal_schema_and_fts(store):
    assert store.conn.execute("PRAGMA journal_mode").fetchone()[0] == "wal"
    tables = {row[0] for row in store.conn.execute(
        "SELECT name FROM sqlite_master WHERE type='table'")}
    for table in ("article", "story", "summary", "watch", "alert_state",
                  "alert_outbox", "alert_delivery", "source_health"):
        assert table in tables
    assert "edge" not in tables  # the events module owns that migration
    assert store.fts_enabled is True


def test_write_articles_returns_only_new_and_survives_restart(tmp_path):
    db = tmp_path / "news.db"
    with Store(db) as store:
        first = store.write_articles(
            [_headline("a", "1"), _headline("a", "2")], fetched=BASE)
        again = store.write_articles(
            [_headline("a", "2"), _headline("a", "3")], fetched=BASE + 1)
        assert [h["id"] for h in first] == ["a-1", "a-2"]
        assert [h["id"] for h in again] == ["a-3"]

    # A fresh process (new Store, same path) still dedupes: restart-safe.
    with Store(db) as store:
        replay = store.write_articles(
            [_headline("a", "1"), _headline("a", "4")], fetched=BASE + 2)
        assert [h["id"] for h in replay] == ["a-4"]
        assert store.stats()["articles"] == 4
        assert store.recent_article_ids(since_ts=BASE + 2) == ["a-4"]
        # The collector's exact-news seed carries each row's fetch time, so
        # the restored keys age out when they would have in-process.
        a4 = store.get_article("a-4")
        assert store.recent_source_titles(since_ts=BASE + 2) == [
            ("a", a4["title"], BASE + 2)]


def test_query_headlines_filters_orders_and_limits(store):
    store.write_articles([
        _headline("a", "old", published=BASE - 500),
        _headline("a", "new", published=BASE + 500),
        _headline("b", "fr", language="fr", region="FR",
                  title="Élection présidentielle"),
        _headline("b", "ru", language="ru", region="RU",
                  title="Переговоры о перемирии"),
        # No published date → falls back to fetched for ordering.
        dict(_headline("c", "undated"), published=None),
    ], fetched=BASE)

    english = store.query_headlines(language="en", limit=10)
    # Undated items order by fetched (BASE), between the two published times.
    assert [h["id"] for h in english] == ["a-new", "c-undated", "a-old"]
    assert english[0]["published"] == BASE + 500

    assert [h["id"] for h in store.query_headlines(region="fr")] == ["b-fr"]
    # Topic match is casefolded Python, so non-ASCII search works.
    hits = store.query_headlines(topic="переговоры", language="ru")
    assert [h["id"] for h in hits] == ["b-ru"]
    assert store.query_headlines(topic="nomatch") == []
    assert len(store.query_headlines(limit=2)) == 2
    # Headline contract keys are intact.
    for key in ("id", "title", "url", "source", "region", "language",
                "published", "summary"):
        assert key in english[0]


def test_summary_fts_search_and_degraded_like_path(store):
    store.write_summary(
        story_id="s1", headline_en="Ceasefire talks begin in Cairo",
        summary_en="Multiple sources report negotiations.",
        severity="warning", entities=["Egypt", "Cairo"],
        topics=["conflict"], sources=["a", "b"], source_count=2, ts=BASE)
    hits = store.search_summaries("ceasefire cairo")
    assert len(hits) == 1 and hits[0]["story_id"] == "s1"
    assert store.search_summaries("volcano") == []
    assert store.search_summaries("   ") == []

    with pytest.raises(ValueError):
        store.write_summary(story_id="s2", headline_en="x", severity="huge")

    # The LIKE fallback used when FTS5 is unavailable finds the same row.
    store.fts_enabled = False
    hits = store.search_summaries("Ceasefire")
    assert len(hits) == 1 and hits[0]["story_id"] == "s1"


def test_prune_applies_retention_tiers(store):
    now = BASE + 200 * DAY
    store.write_articles(
        [_headline("a", "fresh")], fetched=now - 1 * DAY)
    store.write_articles(
        [_headline("a", "stale-unclustered")], fetched=now - 8 * DAY)
    store.write_articles(
        [_headline("a", "stale-clustered")], fetched=now - 8 * DAY)
    store.write_articles(
        [_headline("a", "ancient-clustered")], fetched=now - 181 * DAY)
    store.conn.execute(
        "UPDATE article SET story_id='s1' WHERE id IN "
        "('a-stale-clustered', 'a-ancient-clustered')")
    store.conn.commit()

    store.upsert_story("s1", first_ts=now - 8 * DAY, last_ts=now - 8 * DAY,
                       article_count=1, source_count=1)
    store.upsert_story("s-old", first_ts=now - 181 * DAY,
                       last_ts=now - 181 * DAY, article_count=1, source_count=1)
    store.write_summary(story_id="s1", headline_en="Recent story",
                        ts=now - 8 * DAY)
    store.write_summary(story_id="s-old", headline_en="Ancient story",
                        ts=now - 181 * DAY)
    store.conn.execute(
        "INSERT INTO watch (watch_id, session_id, subject, expires_at)"
        " VALUES ('w1', 'sess', 'iran war', ?)", (int(now - 1),))
    store.conn.commit()

    counts = store.prune(now=now, raw_retention_days=7,
                         summary_retention_days=180)
    assert counts["articles"] == 2      # stale-unclustered + ancient-clustered
    assert counts["summaries"] == 1 and counts["stories"] == 1
    assert counts["watches"] == 1

    kept = {row[0] for row in store.conn.execute("SELECT id FROM article")}
    assert kept == {"a-fresh", "a-stale-clustered"}
    # The FTS index followed the delete trigger.
    assert store.search_summaries("ancient") == []
    assert len(store.search_summaries("recent")) == 1


def test_source_health_upserts_in_place(store):
    snapshot = [{
        "name": "a", "kind": "rss", "host": "a.test", "enabled": True,
        "status": "ok", "ok": True, "backing_off": False,
        "consecutive_failures": 0, "last_attempt": BASE, "last_success": BASE,
        "latency_ms": 12.5, "next_attempt": None, "error": None,
        "last_item_count": 5, "last_new_count": 5, "total_new_count": 5,
    }]
    store.upsert_source_health(snapshot, now=BASE)
    snapshot[0].update(status="backoff", ok=False, error="HTTP 503",
                       consecutive_failures=2)
    store.upsert_source_health(snapshot, now=BASE + 60)
    rows = store.conn.execute("SELECT * FROM source_health").fetchall()
    assert len(rows) == 1
    assert rows[0]["status"] == "backoff" and rows[0]["ok"] == 0
    assert rows[0]["error"] == "HTTP 503"
    assert rows[0]["updated_at"] == BASE + 60


def test_source_last_success_is_what_the_collector_resumes_from(store):
    def row(name, last_success):
        return {"name": name, "kind": "rss", "host": f"{name}.test",
                "enabled": True, "status": "ok", "ok": True,
                "last_success": last_success}
    assert store.source_last_success() == {}          # a new archive
    store.upsert_source_health([row("a", BASE), row("b", None)], now=BASE)
    # `b` has never succeeded: absent, so its first poll takes the last day.
    assert store.source_last_success() == {"a": BASE}


def test_articles_keep_a_date_only_flag_and_serve_published_at(store):
    day = BASE - BASE % 86400
    store.write_articles([
        _headline("a", "1", published=BASE),
        {**_headline("a", "2", published=day), "published_date_only": True},
    ], fetched=BASE)
    rows = {h["id"]: h for h in store.query_headlines(limit=10)}
    assert rows["a-1"]["published_at"] == format_news_time(BASE)
    assert rows["a-2"]["published_at"] == "2023-11-14"   # the date, no 00:00
    assert store.get_article("a-2")["published_date_only"] == 1


def test_an_existing_archive_gains_the_date_only_column(tmp_path):
    path = tmp_path / "news.db"
    with Store(path) as st:
        st.write_articles([_headline("a", "1")], fetched=BASE)
    # An archive from before the column: drop it, as an older y-news wrote it.
    conn = sqlite3.connect(path)
    conn.execute("ALTER TABLE article DROP COLUMN published_date_only")
    conn.commit()
    conn.close()
    with Store(path) as st:
        assert st.get_article("a-1")["published_date_only"] == 0
        [row] = st.query_headlines(limit=1)
        assert row["published_at"] == format_news_time(BASE)


def test_thread_local_readers_see_loop_thread_writes(tmp_path):
    with Store(tmp_path / "news.db", thread_local=True) as store:
        store.write_articles([_headline("a")], fetched=BASE)
        seen: list[int] = []
        errors: list[Exception] = []

        def reader():
            try:
                seen.append(store.stats()["articles"])
            except Exception as exc:  # pragma: no cover - failure detail
                errors.append(exc)

        threads = [threading.Thread(target=reader) for _ in range(4)]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        assert errors == []
        assert seen == [1, 1, 1, 1]


@pytest.mark.asyncio
async def test_collector_persists_and_service_serves_archive(tmp_path):
    spec = SourceSpec.from_block({
        "name": "a", "kind": "rss", "url": "https://a.test/feed"})
    source = RssSource(spec)

    async def fetch(_source):
        return FetchBatch([_headline("a", "1"), _headline("a", "2")])

    with Store(tmp_path / "news.db", thread_local=True) as store:
        collector = Collector(
            CollectorConfig(inter_source_delay_secs=(0.0, 0.0),
                            min_source_interval_secs=0.0),
            [source], fetcher=fetch, on_articles=store.write_articles,
            clock=lambda: BASE)
        await collector.tick()
        await collector.tick()  # same ids again — must stay deduped

        service = NewsMcpService(sources=[source], store=store,
                                 health_provider=collector.source_health)
        result = service.news_headlines()
        assert result["archive"] is True and result["count"] == 2
        assert {h["id"] for h in result["headlines"]} == {"a-1", "a-2"}
        assert result["sources_queried"] == ["a"]

        status = service.news_status()
        assert status["store"]["articles"] == 2
        assert status["store"]["fts_enabled"] is True


def test_collector_seen_ids_seed_skips_archived_items():
    # Restart scenario: ids already in the DB are seeded and never re-forwarded.
    import asyncio

    spec = SourceSpec.from_block({
        "name": "a", "kind": "rss", "url": "https://a.test/feed"})
    source = RssSource(spec)
    admitted = []

    async def fetch(_source):
        return FetchBatch([_headline("a", "1"), _headline("a", "2")])

    async def scenario():
        collector = Collector(
            CollectorConfig(inter_source_delay_secs=(0.0, 0.0),
                            min_source_interval_secs=0.0),
            [source], fetcher=fetch, on_articles=admitted.extend,
            seen_ids=["a-1"], clock=lambda: BASE)
        return await collector.tick()

    result = asyncio.run(scenario())
    assert [h["id"] for h in result.new_headlines] == ["a-2"]
    assert [h["id"] for h in admitted] == ["a-2"]


def test_store_settings_resolves_db_path_against_config_dir(tmp_path):
    cfg_path = tmp_path / "config.json"
    cfg_path.write_text('{"store": {"db_path": "data/x.db", '
                        '"raw_retention_days": 3}}', encoding="utf-8")
    cfg = cfgmod.load_config(cfg_path)
    settings = cfgmod.store_settings(cfg)
    assert settings["db_path"] == str(tmp_path / "data" / "x.db")
    assert settings["raw_retention_days"] == 3.0
    assert settings["summary_retention_days"] == 180.0
    assert settings["prune_interval_secs"] == 3600.0


# --- watches + alert-state gate memory --------------------------------

def test_add_and_list_watches_scoped_by_session(store):
    w1 = store.add_watch(session_id="s1", subject="iran war", severity_min="warning",
                         created_at=BASE)
    store.add_watch(session_id="s2", subject="markets",
                    created_at=BASE)
    mine = store.list_watches(session_id="s1")
    assert [w["watch_id"] for w in mine] == [w1]
    assert mine[0]["relevance_min"] is None       # falls back to the config floor
    assert mine[0]["severity_min"] == "warning"
    # No scope → every session's watches.
    assert len(store.list_watches()) == 2


def test_list_watches_excludes_expired(store):
    store.add_watch(session_id="s1", subject="short",
                    created_at=BASE, expires_at=BASE + 10)
    store.add_watch(session_id="s1", subject="forever",
                    created_at=BASE)
    assert len(store.list_watches(now=BASE + 5)) == 2
    live = store.list_watches(now=BASE + 100)
    assert [w["subject"] for w in live] == ["forever"]


def test_remove_watch_is_session_scoped(store):
    wid = store.add_watch(session_id="s1", subject="iran",
                          created_at=BASE)
    # A different session cannot cancel it.
    assert store.remove_watch(wid, session_id="s2") is False
    assert store.remove_watch(wid, session_id="s1") is True
    assert store.list_watches() == []


def test_add_watch_rejects_bad_severity(store):
    with pytest.raises(ValueError, match="severity_min"):
        store.add_watch(session_id="s1", subject="x",
                        severity_min="urgent")


def test_alert_state_upsert_and_read(store):
    store.upsert_alert_state(story_id="st1", watch_key="global",
                             first_fired_ts=BASE, last_fired_ts=BASE,
                             last_severity="warning", last_source_count=3,
                             fire_count=1)
    row = store.get_alert_state("st1", "global")
    assert row["fire_count"] == 1 and row["last_severity"] == "warning"
    # Upsert overwrites on the (story_id, watch_key) primary key.
    store.upsert_alert_state(story_id="st1", watch_key="global",
                             first_fired_ts=BASE, last_fired_ts=BASE + 2000,
                             last_severity="critical", last_source_count=6,
                             fire_count=2)
    row = store.get_alert_state("st1", "global")
    assert row["fire_count"] == 2 and row["last_severity"] == "critical"
    assert store.get_alert_state("st1", "w:other") is None


def test_alert_outbox_is_restart_safe_and_session_targeted(tmp_path):
    db = tmp_path / "news.db"
    with Store(db) as st:
        st.enqueue_alert({"id": "mine", "severity": "warning",
                          "summary": "for s1", "session_id": "s1", "ts": BASE})
        st.enqueue_alert({"id": "global", "severity": "critical",
                          "summary": "for everyone", "ts": BASE + 1})

    # A fresh Store instance sees the durable outbox. A consumer responsible
    # for s2 cannot lease s1's subject alert, but still sees broadcasts.
    with Store(db) as st:
        s2 = st.lease_alerts(breaking_scope="all", consumer_id="pump-s2", session_ids=["s2"],
                             now=BASE + 2)
        assert [a["id"] for a in s2] == ["global"]
        assert st.ack_alerts(consumer_id="pump-s2",
                             alert_ids=[s2[0]["alert_id"]], now=BASE + 3) == 1

        s1 = st.lease_alerts(breaking_scope="all", consumer_id="pump-s1", session_ids=["s1"],
                             now=BASE + 2)
        assert [a["id"] for a in s1] == ["mine", "global"]


def test_lease_alerts_takes_no_write_lock_on_an_empty_queue(tmp_path):
    """The empty path must not touch the database's single write lock.

    news_wait_alert calls this on a sub-second cadence per consumer and the
    queue is empty almost every time. Opening BEGIN IMMEDIATE for that took
    the write lock ~120 times per poll purely to discover there was nothing to
    lease, contending with the collector's writer for the whole window — here,
    a rival holding the lock made it wait out busy_timeout and then fail.
    """
    db = tmp_path / "news.db"
    store = Store(db).open()
    rival = sqlite3.connect(str(db))
    try:
        rival.execute("PRAGMA journal_mode=WAL;")
        rival.execute("BEGIN IMMEDIATE")          # hold the write lock
        started = time.monotonic()
        assert store.lease_alerts(consumer_id="pump", now=BASE) == []
        assert time.monotonic() - started < 1.0   # not busy_timeout then raise
    finally:
        rival.rollback()
        rival.close()
        store.close()


def test_unacked_alert_lease_reappears_but_acked_alert_does_not(store):
    store.enqueue_alert({"id": "a1", "severity": "warning",
                         "summary": "retry me", "ts": BASE})
    first = store.lease_alerts(breaking_scope="all", consumer_id="pump", session_ids=[],
                               lease_secs=10, now=BASE)
    assert [a["id"] for a in first] == ["a1"]
    assert store.lease_alerts(breaking_scope="all", consumer_id="pump", session_ids=[],
                              now=BASE + 5) == []
    retry = store.lease_alerts(breaking_scope="all", consumer_id="pump", session_ids=[],
                               now=BASE + 11)
    assert [a["id"] for a in retry] == ["a1"]
    assert store.ack_alerts(consumer_id="pump", alert_ids=["a1"],
                            now=BASE + 12) == 1
    assert store.lease_alerts(breaking_scope="all", consumer_id="pump", session_ids=[],
                              now=BASE + 200) == []


def test_alerts_are_deliverable_for_max_age_then_pruned(store):
    store.enqueue_alert({"id": "old", "severity": "warning",
                         "summary": "a day stale", "ts": BASE})
    store.enqueue_alert({"id": "new", "severity": "warning",
                         "summary": "fresh", "ts": BASE + 90_000})
    store.upsert_alert_state(story_id="st1", watch_key="global",
                             first_fired_ts=BASE, last_fired_ts=BASE,
                             last_severity="warning", last_source_count=1,
                             fire_count=1)
    now = BASE + 86_400 + 10
    # The pump was away for over a day: only the fresh one is still owed.
    backlog = store.alert_backlog(now=now, max_age_secs=86_400)
    assert backlog["undelivered"] == 1
    leased = store.lease_alerts(breaking_scope="all", consumer_id="pump",
                                session_ids=[], max_age_secs=86_400, now=now)
    assert [a["id"] for a in leased] == ["new"]
    counts = store.prune(now=now, alert_retention_secs=86_400)
    assert counts["alerts"] == 1
    assert store.pending_alert_count() == 1
    # Gate memory keeps its long horizon: the story must not alert again.
    assert store.get_alert_state("st1", "global") is not None


def test_prune_removes_expired_watches(store):
    store.add_watch(session_id="s1", subject="gone",
                    created_at=BASE, expires_at=BASE + 10)
    counts = store.prune(now=BASE + 100)
    assert counts["watches"] == 1
    assert store.list_watches(now=BASE + 100) == []


def test_open_dedupes_legacy_duplicate_watches(tmp_path):
    # Watches created before the (session, subject) upsert fix could pile up —
    # each duplicate is an extra gate key, i.e. an extra alert per story.
    # Reopening the store keeps the OLDEST row per (session, casefold subject)
    # and drops the duplicates' orphaned alert_state episodes with them.
    with Store(tmp_path / "news.db") as st:
        keep = st.add_watch(session_id="s1", subject="Iran war", created_at=BASE)
        dup1 = st.add_watch(session_id="s1", subject="Iran war", created_at=BASE + 2)
        dup2 = st.add_watch(session_id="s1", subject="iran WAR",   # casefold-equal
                            created_at=BASE + 4)
        other = st.add_watch(session_id="s2", subject="Iran war",  # other session
                             created_at=BASE + 6)
        st.upsert_alert_state(story_id="st1", watch_key=f"w:{dup1}",
                              first_fired_ts=BASE, last_fired_ts=BASE,
                              last_severity="critical", last_source_count=1,
                              fire_count=1)
    with Store(tmp_path / "news.db") as st:
        wids = {w["watch_id"] for w in st.list_watches(now=BASE + 10)}
        assert wids == {keep, other}
        assert st.get_alert_state("st1", f"w:{dup1}") is None
        assert dup2 not in wids


def test_open_dedupe_keeps_live_watch_over_expired_original(tmp_path):
    # Regression: the (session, subject) upsert only matches LIVE watches, so
    # re-adding a subject whose watch expired but was not yet pruned creates a
    # second row. Reopening (a service restart) must keep the live re-add —
    # keeping the older expired row deleted the user's watch outright once the
    # next prune removed the expired one.
    with Store(tmp_path / "news.db") as st:
        expired = st.add_watch(session_id="s1", subject="bitcoin price",
                               created_at=BASE, expires_at=BASE + 10)
        live = st.add_watch(session_id="s1", subject="Bitcoin price",
                            created_at=BASE + 20)
    with Store(tmp_path / "news.db") as st:
        wids = {w["watch_id"] for w in st.list_watches()}
        assert wids == {live}
        st.prune()
        assert {w["watch_id"] for w in st.list_watches()} == {live}
        assert expired not in {w["watch_id"] for w in st.list_watches(now=BASE)}


# --- alert routing: recipient_session_ids (issue: news on the wrong session) --

def _outbox(st, **kw):
    alert = {"severity": "warning", "summary": "s", "ts": BASE}
    alert.update(kw)
    return st.enqueue_alert(alert, now=BASE)


def test_lease_alerts_routes_each_finding_to_its_recipients(store):
    """Targeted alerts route to their owner; broadcasts to news subscribers.

    The wrong-session bug: a session the installer seeded into every pump's
    alert_session_ids (it was the first one paired) received breaking-news
    broadcasts although it never subscribed to a news subject."""
    store.add_watch(session_id="news", subject="iran",
                    created_at=BASE)
    _outbox(store, id="mine", session_id="news")
    _outbox(store, id="everyone")

    leased = store.lease_alerts(consumer_id="pump",
                                session_ids=["net", "news"],
                                recipients=["net", "news"],
                                breaking_scope="watchers", now=BASE + 1)
    routed = {a["id"]: a["recipient_session_ids"] for a in leased}
    assert routed == {"mine": ["news"], "everyone": ["news"]}


def test_lease_alerts_breaking_scope_all_keeps_the_old_fan_out(store):
    store.add_watch(session_id="news", subject="iran",
                    created_at=BASE)
    _outbox(store, id="everyone")
    leased = store.lease_alerts(consumer_id="pump",
                                session_ids=["net", "news"],
                                recipients=["net", "news"],
                                breaking_scope="all", now=BASE + 1)
    assert leased[0]["recipient_session_ids"] == ["net", "news"]


def test_lease_alerts_broadcast_reaches_nobody_when_nobody_watches(store):
    """No recipient holds a watch: nobody asked for news, so a broadcast must
    not fall back to every session the pump serves (the old fallback paged
    sessions that had never subscribed to anything)."""
    _outbox(store, id="everyone")
    assert store.lease_alerts(consumer_id="pump",
                              session_ids=["net", "news"],
                              recipients=["net", "news"],
                              breaking_scope="watchers", now=BASE + 1) == []
    # Acked as suppressed, not left to re-lease on every poll.
    assert store.lease_alerts(consumer_id="pump",
                              session_ids=["net", "news"],
                              recipients=["net", "news"],
                              breaking_scope="watchers", now=BASE + 200) == []


def test_lease_alerts_default_scope_delivers_no_broadcast(store):
    """Default "off": even a watcher gets only their own subject matches, and
    an unrouted lease (no recipients) cannot leak a broadcast either."""
    store.add_watch(session_id="news", subject="iran", created_at=BASE)
    _outbox(store, id="mine", session_id="news")
    _outbox(store, id="everyone")
    leased = store.lease_alerts(consumer_id="pump",
                                session_ids=["net", "news"],
                                recipients=["net", "news"], now=BASE + 1)
    assert [a["id"] for a in leased] == ["mine"]
    _outbox(store, id="everyone-2")
    unrouted = store.lease_alerts(consumer_id="admin", session_ids=None,
                                  now=BASE + 2)
    assert "everyone-2" not in [a["id"] for a in unrouted]


def test_lease_alerts_drops_and_acks_a_broadcast_nobody_is_left_for(store):
    """Everyone already had this story as a subject match. The finding must be
    acked as suppressed, NOT returned with an empty recipient list — the pump
    skips an empty one without acking, so it would re-lease on every poll."""
    store.add_watch(session_id="news", subject="iran",
                    created_at=BASE)
    _outbox(store, id="everyone", exclude_session_ids=["news"])
    assert store.lease_alerts(consumer_id="pump", session_ids=["news"],
                              recipients=["news"], now=BASE + 1) == []
    # Gone for good, not merely leased: it does not come back after the lease.
    assert store.lease_alerts(consumer_id="pump", session_ids=["news"],
                              recipients=["news"], now=BASE + 10_000) == []
    assert store.pending_alert_count(consumer_id="pump") == 0


def test_lease_alerts_without_recipients_stays_unrouted(store):
    """Administrative/legacy callers keep the old shape: no routing, no
    filtering — an empty list says 'no routing info', not 'nobody'."""
    store.add_watch(session_id="news", subject="iran",
                    created_at=BASE)
    _outbox(store, id="everyone")
    for kwargs in ({"session_ids": []}, {}):
        leased = store.lease_alerts(consumer_id="pump-" + str(len(kwargs)),
                                    breaking_scope="all", now=BASE + 1,
                                    **kwargs)
        assert [a["id"] for a in leased] == ["everyone"]
        assert "recipient_session_ids" not in leased[0]


def test_watch_sessions_lists_live_subscribers_only(store):
    store.add_watch(session_id="news", subject="iran",
                    created_at=BASE)
    store.add_watch(session_id="gone", subject="mars",
                    created_at=BASE, expires_at=BASE + 10)
    assert store.watch_sessions(now=BASE + 5) == ["gone", "news"]
    assert store.watch_sessions(now=BASE + 100) == ["news"]


def test_story_alert_scopes_reports_who_already_got_a_story(store):
    fp = alerts.alert_fingerprint(headline="Trump signs sanctions bill",
                                  entities=["Trump"], topics=["sanctions"])
    store.record_alert_fingerprint("w:1", "st1", fp, BASE,
                                   headline_en="h", session_id="news")
    store.record_alert_fingerprint("global", "st1", fp, BASE,
                                   headline_en="h", session_id=None)
    store.record_alert_fingerprint("w:1", "st2", fp, BASE,
                                   headline_en="h", session_id="news")
    assert sorted(store.story_alert_scopes("st1", since_ts=BASE)) == [
        ("global", None, BASE), ("w:1", "news", BASE)]
    assert store.story_alert_scopes("st1", since_ts=BASE + 1) == []
