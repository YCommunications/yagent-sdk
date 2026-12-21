# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""SQLite store — the restart-safe news archive, WAL mode.

WAL so MCP readers run concurrently
with the single writer; **all writes happen on the collector's event-loop
thread**, while the MCP server's thread-pool tool calls opt into
``thread_local=True`` so each worker thread reads over its own connection
instead of serializing on one shared mutex.

Core schema: ``article`` (raw fetched items, any language),
``story`` (cross-source event clusters, filled by the summary pipeline), ``summary`` (English
summaries of important stories, filled by the summary pipeline) with an FTS5 index for the
optional ``news_search``, ``watch`` (user subscriptions), ``alert_state``
(alert gate memory) and ``source_health`` (persisted collector health). The
``edge`` table is deliberately absent — it belongs to the optional events module's
own migration.

Retention: raw ``article`` rows are only interesting until they are clustered/summarized, so
unclustered rows prune after ``raw_retention_days`` while ``summary``/``story``
rows — the archive itself — live ``summary_retention_days``.
"""

from __future__ import annotations

import json
import sqlite3
import threading
import time
import uuid
from pathlib import Path
from typing import Any, Iterable, Optional

from .sources import Headline, format_news_time

SEVERITY_ORDER = ("info", "warning", "critical")

# --- Schema -----------------------------------------------------------------

_SCHEMA = """
CREATE TABLE IF NOT EXISTS article (        -- one row per fetched item (raw)
  id           TEXT PRIMARY KEY,            -- sources.stable_headline_id
  source       TEXT NOT NULL,
  url          TEXT,
  title        TEXT,
  raw_summary  TEXT,
  language     TEXT,
  region       TEXT,
  published    INTEGER,                     -- unix seconds, feed-declared
  published_date_only INTEGER NOT NULL DEFAULT 0, -- feed gave no time of day
  fetched      INTEGER NOT NULL,            -- unix seconds, our clock
  state        TEXT NOT NULL DEFAULT 'new', -- new|scored|summary_pending|
                                            -- summarized|ignored|failed|expired
  significance REAL,                        -- pre-score + LLM score
  story_id     TEXT,                        -- cluster assignment
  gate_attempts INTEGER NOT NULL DEFAULT 0  -- persisted sampling-loop bound
);
CREATE INDEX IF NOT EXISTS ix_article_fetched   ON article(fetched);
CREATE INDEX IF NOT EXISTS ix_article_published ON article(published);
CREATE INDEX IF NOT EXISTS ix_article_state     ON article(state);
CREATE INDEX IF NOT EXISTS ix_article_story     ON article(story_id);

CREATE TABLE IF NOT EXISTS story (          -- one cross-source event cluster
  story_id      TEXT PRIMARY KEY,
  first_ts      INTEGER,
  last_ts       INTEGER,
  article_count INTEGER NOT NULL DEFAULT 0,
  source_count  INTEGER NOT NULL DEFAULT 0,
  top_entities  TEXT,                       -- JSON list
  status        TEXT NOT NULL DEFAULT 'developing'  -- developing|stable
);
CREATE INDEX IF NOT EXISTS ix_story_last_ts ON story(last_ts);

CREATE TABLE IF NOT EXISTS summary (        -- English summaries (the archive)
  story_id     TEXT NOT NULL,
  ts           INTEGER NOT NULL,
  headline_en  TEXT NOT NULL,
  summary_en   TEXT,
  severity     TEXT NOT NULL DEFAULT 'info',
  entities     TEXT,                        -- JSON list
  topics       TEXT,                        -- JSON list
  sources      TEXT,                        -- JSON list of source names
  source_count INTEGER,
  first_seen   INTEGER
);
CREATE INDEX IF NOT EXISTS ix_summary_ts    ON summary(ts);
CREATE INDEX IF NOT EXISTS ix_summary_story ON summary(story_id, ts);

CREATE TABLE IF NOT EXISTS watch (          -- user subject subscriptions
  watch_id     TEXT PRIMARY KEY,
  session_id   TEXT NOT NULL,
  subject      TEXT NOT NULL,
  keywords     TEXT,                        -- vestigial: pre-relevance watches
                                             -- carried an LLM-expanded term
                                             -- list; matching is the
                                             -- summarizer's 0-1 score now
  severity_min TEXT,
  created_at   INTEGER,
  expires_at   INTEGER
);

CREATE TABLE IF NOT EXISTS subject_profile ( -- LLM paraphrase of a subject
  subject_key  TEXT PRIMARY KEY,            -- subject.strip().casefold()
  subject      TEXT NOT NULL,               -- the user's own wording
  paraphrase   TEXT,                        -- one English sentence
  aspects      TEXT,                        -- JSON list: what counts
  exclusions   TEXT,                        -- JSON list: what does not
  terms        TEXT,                        -- JSON list: identifying words
  updated_at   INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS alert_state (    -- gate memory: one row per
  story_id     TEXT NOT NULL,               -- (story, watch-or-global) episode
  watch_key    TEXT NOT NULL,               -- watch_id or 'global'
  first_fired_ts    INTEGER,
  last_fired_ts     INTEGER,
  last_severity     TEXT,
  last_source_count INTEGER,                -- escalation re-fire baseline
  fire_count   INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (story_id, watch_key)
);

CREATE TABLE IF NOT EXISTS alert_fingerprint ( -- content dedupe across stories:
  watch_key       TEXT NOT NULL,             -- one row per (watch-or-global,
  story_id        TEXT NOT NULL,             -- story) that actually fired
  tokens          TEXT NOT NULL,             -- JSON merged bag (legacy/back-compat)
  entity_tokens   TEXT,                      -- JSON: who/where identity tokens
  headline_tokens TEXT,                      -- JSON: specific (non-generic) tokens
  topic_tokens    TEXT,                      -- JSON: gate topic labels
  headline_en     TEXT,                      -- the English headline (judge text)
  session_id      TEXT,                      -- recipient session; NULL = broadcast
  seen_headline_tokens TEXT,                 -- JSON: union over every development fired
  fired_ts        INTEGER NOT NULL,
  PRIMARY KEY (watch_key, story_id)
);
CREATE INDEX IF NOT EXISTS ix_alert_fingerprint_key
  ON alert_fingerprint(watch_key, fired_ts);
-- Cross-LEVEL lookup: "has this exact story already reached anyone?" (the
-- primary key leads with watch_key, so a story_id probe would scan).
CREATE INDEX IF NOT EXISTS ix_alert_fingerprint_story
  ON alert_fingerprint(story_id, fired_ts);

CREATE TABLE IF NOT EXISTS alert_outbox (   -- durable proactive-alert payloads
  alert_id          TEXT PRIMARY KEY,
  target_session_id TEXT,                   -- NULL means broadcast
  severity          TEXT NOT NULL,
  payload           TEXT NOT NULL,          -- complete finding JSON
  created_at        INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS ix_alert_outbox_created
  ON alert_outbox(created_at, alert_id);
CREATE INDEX IF NOT EXISTS ix_alert_outbox_target
  ON alert_outbox(target_session_id, created_at);

CREATE TABLE IF NOT EXISTS alert_delivery ( -- per logical pump lease + ack
  alert_id     TEXT NOT NULL,
  consumer_id  TEXT NOT NULL,
  leased_until INTEGER,
  acked_at     INTEGER,
  attempts     INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY (alert_id, consumer_id)
);
CREATE INDEX IF NOT EXISTS ix_alert_delivery_consumer
  ON alert_delivery(consumer_id, acked_at, leased_until);

CREATE TABLE IF NOT EXISTS source_health (  -- last persisted collector view
  name    TEXT PRIMARY KEY,
  kind    TEXT, host TEXT, enabled INTEGER,
  status  TEXT, ok INTEGER, backing_off INTEGER,
  consecutive_failures INTEGER,
  last_attempt INTEGER, last_success INTEGER, latency_ms REAL,
  next_attempt INTEGER, error TEXT,
  last_item_count INTEGER, last_new_count INTEGER, total_new_count INTEGER,
  updated_at INTEGER NOT NULL
);
"""

# FTS5 over the summary archive. Created separately so a Python
# build without the FTS5 module still gets a fully working store — only
# search_summaries degrades (to a LIKE scan).
_FTS_SCHEMA = """
CREATE VIRTUAL TABLE IF NOT EXISTS summary_fts USING fts5(
  headline_en, summary_en, entities,
  content='summary', content_rowid='rowid'
);
CREATE TRIGGER IF NOT EXISTS summary_fts_ai AFTER INSERT ON summary BEGIN
  INSERT INTO summary_fts(rowid, headline_en, summary_en, entities)
  VALUES (new.rowid, new.headline_en, new.summary_en, new.entities);
END;
CREATE TRIGGER IF NOT EXISTS summary_fts_ad AFTER DELETE ON summary BEGIN
  INSERT INTO summary_fts(summary_fts, rowid, headline_en, summary_en, entities)
  VALUES ('delete', old.rowid, old.headline_en, old.summary_en, old.entities);
END;
CREATE TRIGGER IF NOT EXISTS summary_fts_au AFTER UPDATE ON summary BEGIN
  INSERT INTO summary_fts(summary_fts, rowid, headline_en, summary_en, entities)
  VALUES ('delete', old.rowid, old.headline_en, old.summary_en, old.entities);
  INSERT INTO summary_fts(rowid, headline_en, summary_en, entities)
  VALUES (new.rowid, new.headline_en, new.summary_en, new.entities);
END;
"""

# Columns added after a table first ships get ALTERed in here (see
# _migrate) — CREATE TABLE IF NOT EXISTS never alters an
# existing table. The summary pipeline persists its per-article LLM output (the
# significance gate's severity/entities/topics + the English headline) on the
# article row so clustering and (re)summarization are restart-safe and never
# re-sample an already-scored item.
_MIGRATION_COLS: dict[str, tuple[tuple[str, str], ...]] = {
    "article": (
        ("severity", "TEXT"), ("entities", "TEXT"), ("topics", "TEXT"),
        ("headline_en", "TEXT"), ("scored_at", "INTEGER"),
        ("gate_attempts", "INTEGER NOT NULL DEFAULT 0"),
        # 1 = the feed dated the item with a calendar day only, so alerts and
        # reports show its date without a made-up 00:00.
        ("published_date_only", "INTEGER NOT NULL DEFAULT 0"),
    ),
    # Title-token bag for same-language cluster matching (entities alone miss
    # echoes the gate under-tagged); JSON list, maintained by the summary pipeline.
    "story": (
        ("title_tokens", "TEXT"),
    ),
    # Split-signal dedupe fingerprint (entity/headline/topic bags stored apart so
    # paraphrase in one can't dilute the others). Legacy rows carry only the
    # merged ``tokens`` bag and degrade to a headline-only match; they age out of
    # the (short) dedupe window fast.
    # ``headline_en`` is the readable English headline the semantic same-event
    # judge (alerts._semantic_dup) reads — the token bags identify the event but
    # a model needs prose to compare meaning. Legacy rows have NULL and are
    # simply skipped as judge candidates (they still dedupe lexically).
    # ``session_id`` is the recipient the alert went to (NULL = broadcast /
    # breaking), so cross-story dedupe can be scoped to what one recipient
    # actually received — a duplicate is suppressed regardless of the *level*
    # (breaking vs subject-match) it arrives at. Legacy rows have NULL and read
    # as broadcasts.
    # ``seen_headline_tokens`` is the union of the headline tokens of EVERY
    # development of this story that fired under this key — the row itself only
    # keeps the latest. The matcher tests a re-summarized story's new headline
    # against it to decide whether it reports something the recipient has not
    # been told yet (alerts.AlertMatcher, "new development"). Legacy rows have
    # NULL and fall back to ``headline_tokens``.
    "alert_fingerprint": (
        ("entity_tokens", "TEXT"), ("headline_tokens", "TEXT"),
        ("topic_tokens", "TEXT"), ("headline_en", "TEXT"),
        ("session_id", "TEXT"), ("seen_headline_tokens", "TEXT"),
    ),
    # Forecast-mode watches. `mode` observed|forecast|both (NULL =
    # observed, the default); a forecast watch fires when a matching
    # forecast's P(yes) crosses `probability_min` (rising edge) or moves by
    # `probability_delta_min` since the last fire. Legacy rows read as observed.
    "watch": (
        ("mode", "TEXT"), ("probability_min", "REAL"),
        ("probability_delta_min", "REAL"),
        # per-watch relevance floor on the summarizer's 0-1 scale. NULL
        # means "use the configured default", so existing watches need no
        # backfill when the keyword matcher is replaced by the scored one.
        ("relevance_min", "REAL"),
    ),
}


def _migrate(conn: sqlite3.Connection) -> None:
    for table, cols in _MIGRATION_COLS.items():
        have = {row[1] for row in conn.execute(f"PRAGMA table_info({table})")}
        for name, decl in cols:
            if name not in have:
                conn.execute(f"ALTER TABLE {table} ADD COLUMN {name} {decl}")
    _dedupe_watches(conn)


def _dedupe_watches(conn: sqlite3.Connection) -> None:
    """Collapse duplicate (session, subject) watch rows to the OLDEST one.

    ``news_watch add`` upserts by (session, subject) now, but watches created
    before that fix could pile up — and every duplicate is an extra gate key,
    i.e. an extra alert per matching story. Python-side casefold because the
    subject can be any language and SQLite lower() is ASCII-only. Orphaned
    ``alert_state`` episodes of the dropped rows go with them.

    A LIVE row always wins over an expired one: the upsert only matches live
    watches, so re-adding a subject whose watch has expired (but not yet been
    pruned) creates a second row — keeping the expired original would delete
    the user's live re-subscription on the next restart."""
    now = int(time.time())
    rows = conn.execute(
        "SELECT watch_id, session_id, subject, "
        "(expires_at IS NOT NULL AND expires_at <= ?) AS expired FROM watch "
        "ORDER BY expired, created_at, watch_id", (now,)).fetchall()
    seen: set[tuple[str, str]] = set()
    for row in rows:
        key = (str(row[1]), str(row[2] or "").strip().casefold())
        if key in seen:
            conn.execute("DELETE FROM watch WHERE watch_id = ?", (row[0],))
            conn.execute("DELETE FROM alert_state WHERE watch_key = ?",
                         (f"w:{row[0]}",))
        else:
            seen.add(key)


def _json_or_none(value: Any) -> Optional[str]:
    if value is None:
        return None
    if isinstance(value, str):
        return value
    return json.dumps(value, ensure_ascii=False)


def _json_list(value: Any) -> list[str]:
    """Decode a stored JSON list column into a list of strings ([] on garbage)."""
    if not value:
        return []
    try:
        data = json.loads(value)
    except (json.JSONDecodeError, ValueError, TypeError):
        return []
    return [str(v) for v in data] if isinstance(data, list) else []


_WATCH_MODES = ("observed", "forecast", "both")


def _norm_mode(value: Any) -> Optional[str]:
    """Normalize a watch mode; unknown/None → None (reads as observed)."""
    if value is None:
        return None
    mode = str(value).strip().lower()
    return mode if mode in _WATCH_MODES else None


def _unit_or_none(value: Any) -> Optional[float]:
    """Clamp a probability field to [0, 1]; None/garbage → None."""
    if value is None:
        return None
    try:
        return min(1.0, max(0.0, float(value)))
    except (TypeError, ValueError):
        return None


def _load_list(value: Any) -> list[str]:
    """Decode a JSON-list column to a list of strings (tolerant of NULL/scalars)."""
    if value is None:
        return []
    if isinstance(value, list):
        return [str(v) for v in value]
    try:
        data = json.loads(value)
    except (json.JSONDecodeError, ValueError, TypeError):
        return []
    return [str(v) for v in data] if isinstance(data, list) else []


def _ack_suppressed(conn: sqlite3.Connection, alert_id: str, consumer: str,
                    ts: int) -> None:
    """Ack an alert nobody should receive, so it leaves the queue instead of
    being re-leased on every poll."""
    conn.execute(
        """
        INSERT INTO alert_delivery (
          alert_id, consumer_id, leased_until, acked_at, attempts
        ) VALUES (?, ?, NULL, ?, 0)
        ON CONFLICT(alert_id, consumer_id) DO UPDATE SET
          acked_at=excluded.acked_at, leased_until=NULL
        """, (alert_id, consumer, ts))


def _broadcast_audience(conn: sqlite3.Connection, audience: list[str],
                        scope: str, ts: int) -> list[str]:
    """Which of a pump's recipients a breaking broadcast may reach.

    ``scope="all"`` is the historic fan-out: every recipient the pump holds.
    ``"watchers"`` narrows it to the sessions that hold a live
    watch — the only subscription record y-news keeps. That is what stops a
    session listed in this pump's ``alert_session_ids`` purely because the
    installer seeded it there (it was the first session paired, so it went into
    *both* pumps) from receiving news it never subscribed to, while its own
    provider's alerts keep flowing. Order follows ``audience`` so routing is
    deterministic.

    There is no fallback to the full audience when nobody holds a watch: that
    fallback is exactly how sessions that never subscribed to anything got
    breaking news. ``"off"`` (the default) never gets here — :meth:`Store.
    lease_alerts` suppresses broadcasts before routing."""
    scope = str(scope or "off").lower()
    if scope == "all":
        return list(audience)
    if scope != "watchers":
        return []
    watchers = {row[0] for row in conn.execute(
        "SELECT DISTINCT session_id FROM watch "
        "WHERE expires_at IS NULL OR expires_at > ?", (int(ts),)) if row[0]}
    return [sid for sid in audience if sid in watchers]


def _fts_quote(query: str) -> str:
    """Turn free text into a safe FTS5 query: every term a quoted phrase."""
    terms = [t for t in str(query).split() if t]
    return " ".join('"{}"'.format(t.replace('"', '""')) for t in terms)


class Store:
    """SQLite-backed news archive. Open once; reuse connections."""

    def __init__(self, db_path: str | Path, *, thread_local: bool = False):
        self.db_path = str(db_path)
        # thread_local: hand every calling thread its OWN connection. The MCP
        # server dispatches tool calls across a thread pool; under WAL those
        # readers then run truly in parallel with the loop-thread writer.
        self._thread_local = thread_local
        self._conn: Optional[sqlite3.Connection] = None
        self._tls = threading.local()
        self._conns: list[sqlite3.Connection] = []
        self._conns_lock = threading.Lock()
        self.fts_enabled = False

    # -- lifecycle --------------------------------------------------------
    def _new_conn(self, *, schema: bool = False) -> sqlite3.Connection:
        conn = sqlite3.connect(self.db_path, check_same_thread=False)
        conn.row_factory = sqlite3.Row
        conn.execute("PRAGMA journal_mode=WAL;")
        conn.execute("PRAGMA synchronous=NORMAL;")
        # Single-writer discipline is by convention (loop thread only); the
        # busy timeout keeps a stray overlap a wait instead of an exception.
        conn.execute("PRAGMA busy_timeout=5000;")
        if schema:
            conn.executescript(_SCHEMA)
            try:
                conn.executescript(_FTS_SCHEMA)
                self.fts_enabled = True
            except sqlite3.OperationalError:
                self.fts_enabled = False  # no FTS5 module in this build
            _migrate(conn)
            conn.commit()
        elif self.fts_enabled is False:
            # Reader connections still need to know whether MATCH will work.
            row = conn.execute(
                "SELECT 1 FROM sqlite_master WHERE name='summary_fts'").fetchone()
            self.fts_enabled = row is not None
        with self._conns_lock:
            self._conns.append(conn)
        return conn

    def open(self) -> "Store":
        Path(self.db_path).parent.mkdir(parents=True, exist_ok=True)
        conn = self._new_conn(schema=True)
        if self._thread_local:
            self._tls.conn = conn
        else:
            self._conn = conn
        return self

    def close(self) -> None:
        with self._conns_lock:
            for conn in self._conns:
                try:
                    conn.close()
                except Exception:
                    pass
            self._conns.clear()
        self._conn = None
        self._tls = threading.local()

    def __enter__(self) -> "Store":
        return self.open()

    def __exit__(self, *exc: Any) -> None:
        self.close()

    @property
    def conn(self) -> sqlite3.Connection:
        if self._thread_local:
            conn = getattr(self._tls, "conn", None)
            if conn is None:
                conn = self._new_conn()  # schema already exists from open()
                self._tls.conn = conn
            return conn
        if self._conn is None:
            raise RuntimeError("Store is not open(); call open() first")
        return self._conn

    # -- writers (collector loop thread only) ------------------------------
    def write_articles(self, headlines: Iterable[Headline], *,
                       fetched: Optional[int] = None) -> list[Headline]:
        """Persist normalized headlines; return only the truly-new ones.

        ``INSERT OR IGNORE`` on the stable id makes this the restart-safe
        dedupe line: the collector's in-memory seen-set resets on
        restart, but re-fetched items land here as no-ops and are NOT returned,
        so the summary pipeline never re-processes an already-archived article.
        """
        now = int(fetched if fetched is not None else time.time())
        inserted: list[Headline] = []
        for item in headlines:
            item_id = str(item.get("id") or "")
            if not item_id:
                continue
            cur = self.conn.execute(
                """
                INSERT OR IGNORE INTO article (
                  id, source, url, title, raw_summary, language, region,
                  published, published_date_only, fetched, state
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'new')
                """,
                (
                    item_id, str(item.get("source") or ""), item.get("url"),
                    item.get("title"), item.get("summary"),
                    item.get("language"), item.get("region"),
                    item.get("published"),
                    1 if item.get("published_date_only") else 0, now,
                ),
            )
            if cur.rowcount == 1:
                inserted.append(item)
        self.conn.commit()
        return inserted

    def upsert_source_health(self, snapshot: Iterable[dict[str, Any]], *,
                             now: Optional[int] = None) -> None:
        """Persist the collector's live health snapshot."""
        ts = int(now if now is not None else time.time())
        rows = [
            (
                str(h.get("name") or ""), h.get("kind"), h.get("host"),
                1 if h.get("enabled") else 0, h.get("status"),
                None if h.get("ok") is None else (1 if h.get("ok") else 0),
                1 if h.get("backing_off") else 0,
                h.get("consecutive_failures"), h.get("last_attempt"),
                h.get("last_success"), h.get("latency_ms"),
                h.get("next_attempt"), h.get("error"),
                h.get("last_item_count"), h.get("last_new_count"),
                h.get("total_new_count"), ts,
            )
            for h in snapshot if h.get("name")
        ]
        if not rows:
            return
        self.conn.executemany(
            """
            INSERT INTO source_health (
              name, kind, host, enabled, status, ok, backing_off,
              consecutive_failures, last_attempt, last_success, latency_ms,
              next_attempt, error, last_item_count, last_new_count,
              total_new_count, updated_at
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(name) DO UPDATE SET
              kind=excluded.kind, host=excluded.host, enabled=excluded.enabled,
              status=excluded.status, ok=excluded.ok,
              backing_off=excluded.backing_off,
              consecutive_failures=excluded.consecutive_failures,
              last_attempt=excluded.last_attempt,
              last_success=excluded.last_success,
              latency_ms=excluded.latency_ms,
              next_attempt=excluded.next_attempt, error=excluded.error,
              last_item_count=excluded.last_item_count,
              last_new_count=excluded.last_new_count,
              total_new_count=excluded.total_new_count,
              updated_at=excluded.updated_at
            """,
            rows,
        )
        self.conn.commit()

    def upsert_story(self, story_id: str, *, first_ts: Optional[int],
                     last_ts: Optional[int], article_count: int,
                     source_count: int, top_entities: Any = None,
                     title_tokens: Any = None,
                     status: str = "developing") -> None:
        """Create or refresh one story cluster row ."""
        self.conn.execute(
            """
            INSERT INTO story (
              story_id, first_ts, last_ts, article_count, source_count,
              top_entities, title_tokens, status
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(story_id) DO UPDATE SET
              first_ts=COALESCE(story.first_ts, excluded.first_ts),
              last_ts=excluded.last_ts, article_count=excluded.article_count,
              source_count=excluded.source_count,
              top_entities=excluded.top_entities,
              title_tokens=excluded.title_tokens, status=excluded.status
            """,
            (story_id, first_ts, last_ts, int(article_count),
             int(source_count), _json_or_none(top_entities),
             _json_or_none(title_tokens), status),
        )
        self.conn.commit()

    def write_summary(self, *, story_id: str, headline_en: str,
                      summary_en: Optional[str] = None, severity: str = "info",
                      entities: Any = None, topics: Any = None,
                      sources: Any = None, source_count: Optional[int] = None,
                      first_seen: Optional[int] = None,
                      ts: Optional[int] = None) -> int:
        """Persist one English summary row ; returns its rowid."""
        if severity not in SEVERITY_ORDER:
            raise ValueError(
                f"severity must be one of {SEVERITY_ORDER}, not {severity!r}")
        cur = self.conn.execute(
            """
            INSERT INTO summary (
              story_id, ts, headline_en, summary_en, severity,
              entities, topics, sources, source_count, first_seen
            ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (story_id, int(ts if ts is not None else time.time()),
             headline_en, summary_en, severity, _json_or_none(entities),
             _json_or_none(topics), _json_or_none(sources), source_count,
             first_seen),
        )
        self.conn.commit()
        return int(cur.lastrowid or 0)

    def update_article_score(self, article_id: str, *, state: str,
                             significance: Optional[float] = None,
                             severity: Optional[str] = None,
                             entities: Any = None, topics: Any = None,
                             headline_en: Optional[str] = None,
                             story_id: Optional[str] = None,
                             scored_at: Optional[int] = None) -> None:
        """Persist the summary pipeline's verdict for one article.

        Only non-None fields are written (``COALESCE`` keeps the prior value),
        so a pre-score-only pass can set ``state``/``significance`` without
        clobbering a later gate's ``entities``/``headline_en``.
        """
        self.conn.execute(
            """
            UPDATE article SET
              state=?,
              significance=COALESCE(?, significance),
              severity=COALESCE(?, severity),
              entities=COALESCE(?, entities),
              topics=COALESCE(?, topics),
              headline_en=COALESCE(?, headline_en),
              story_id=COALESCE(?, story_id),
              scored_at=COALESCE(?, scored_at)
            WHERE id=?
            """,
            (state, significance, severity, _json_or_none(entities),
             _json_or_none(topics), headline_en, story_id, scored_at,
             article_id),
        )
        self.conn.commit()

    def get_article(self, article_id: str) -> Optional[sqlite3.Row]:
        return self.conn.execute(
            "SELECT * FROM article WHERE id = ?", (article_id,)).fetchone()

    def increment_gate_attempts(self, article_id: str) -> int:
        """Persist and return the article's gate-sampling attempt count.

        The increment commits before the model call, so a timeout, process
        crash, or service restart cannot erase an attempt and recreate an
        unbounded completion loop.
        """
        self.conn.execute(
            "UPDATE article SET gate_attempts = gate_attempts + 1 WHERE id = ?",
            (article_id,))
        row = self.conn.execute(
            "SELECT gate_attempts FROM article WHERE id = ?",
            (article_id,)).fetchone()
        self.conn.commit()
        return int(row[0]) if row is not None else 0

    def pending_article_ids(self, *, limit: int = 500,
                            since_ts: Optional[int] = None) -> list[str]:
        """Ids still owed model work, oldest first: ``state='new'`` (never
        gated) and ``'summary_pending'`` (gated, summary deferred).

        This is the durable half of the summary queue. The dispatcher's in-memory
        window is refilled from here, so an article shed on overflow or
        stranded by a restart is resumed rather than lost. ``since_ts`` bounds
        the backlog (``llm.queue_max_age_secs``)."""
        sql = ("SELECT id FROM article "
               "WHERE state IN ('new', 'summary_pending')")
        args: list[Any] = []
        if since_ts is not None:
            sql += " AND fetched >= ?"
            args.append(int(since_ts))
        sql += " ORDER BY fetched ASC LIMIT ?"
        args.append(int(limit))
        return [row[0] for row in self.conn.execute(sql, args).fetchall()]

    def expire_pending(self, *, before_ts: int) -> int:
        """Retire pending work fetched before ``before_ts`` as ``expired``.

        The model is not coming back for these in time to matter; marking them
        keeps them out of every later refill and leaves the reason visible."""
        cur = self.conn.execute(
            "UPDATE article SET state = 'expired' "
            "WHERE state IN ('new', 'summary_pending') AND fetched < ?",
            (int(before_ts),))
        self.conn.commit()
        return cur.rowcount

    def recent_titles(self, *, since_ts: int, until_ts: Optional[int] = None,
                      exclude_id: Optional[str] = None,
                      limit: int = 400) -> list[dict[str, Any]]:
        """Recent (id, source, title) for the pre-score corroboration signal.

        ``until_ts`` bounds the window from above, so an article that waited
        hours for the model is scored against the reports around its OWN fetch
        time, not against whatever arrived last."""
        sql = ("SELECT id, source, title FROM article "
               "WHERE fetched >= ? AND title IS NOT NULL")
        args: list[Any] = [int(since_ts)]
        if until_ts is not None:
            sql += " AND fetched <= ?"
            args.append(int(until_ts))
        sql += " ORDER BY fetched DESC LIMIT ?"
        args.append(int(limit))
        cur = self.conn.execute(sql, args)
        rows = [{"id": r[0], "source": r[1], "title": r[2]}
                for r in cur.fetchall()]
        if exclude_id is not None:
            rows = [r for r in rows if r["id"] != exclude_id]
        return rows

    def recent_stories(self, *, since_ts: int, limit: int = 200
                       ) -> list[sqlite3.Row]:
        """Stories touched since ``since_ts`` (clustering's candidate set)."""
        return self.conn.execute(
            "SELECT * FROM story WHERE COALESCE(last_ts, first_ts, 0) >= ? "
            "ORDER BY last_ts DESC LIMIT ?", (int(since_ts), int(limit))
        ).fetchall()

    def get_story(self, story_id: str) -> Optional[sqlite3.Row]:
        return self.conn.execute(
            "SELECT * FROM story WHERE story_id = ?", (story_id,)).fetchone()

    def articles_for_story(self, story_id: str, *, limit: int = 200,
                           as_of: Optional[int] = None) -> list[sqlite3.Row]:
        """All articles clustered into a story, oldest first (summary input).

        ``as_of`` bounds the timeline to items ``fetched <=``
        the cutoff — the temporal-leakage guard the forecasting module relies
        on. Omitted = every clustered article."""
        sql = "SELECT * FROM article WHERE story_id = ?"
        args: list[Any] = [story_id]
        if as_of is not None:
            sql += " AND fetched <= ?"
            args.append(int(as_of))
        sql += " ORDER BY COALESCE(published, fetched) ASC LIMIT ?"
        args.append(int(limit))
        return self.conn.execute(sql, args).fetchall()

    def latest_summary_ts(self, story_id: str, *,
                          model_only: bool = False) -> Optional[int]:
        """Newest summary ts for a story, or None (resummarize throttle).

        ``model_only`` skips the model-less breaking fallback's raw-title rows
        (``machine_translation:none``): those stand in while the model is
        away and must not throttle the real summary once it is back."""
        sql = "SELECT MAX(ts) FROM summary WHERE story_id = ?"
        if model_only:
            sql += (" AND COALESCE(topics, '') NOT LIKE "
                    "'%machine_translation:none%'")
        row = self.conn.execute(sql, (story_id,)).fetchone()
        return int(row[0]) if row and row[0] is not None else None

    # -- watches ---------------------------------------------
    def add_watch(self, *, session_id: str, subject: str,
                  relevance_min: Optional[float] = None,
                  severity_min: Optional[str] = None,
                  expires_at: Optional[int] = None,
                  created_at: Optional[int] = None,
                  watch_id: Optional[str] = None,
                  mode: Optional[str] = None,
                  probability_min: Optional[float] = None,
                  probability_delta_min: Optional[float] = None) -> str:
        """Create one subject subscription; returns its watch_id.

        ``relevance_min`` overrides the configured relevance floor this
        subject must clear (0-1, the summarizer's scale; None = the default);
        ``severity_min`` is a per-watch floor; ``expires_at`` an absolute
        unix deadline (None = never). ``mode``/``probability_min``/
        ``probability_delta_min`` carry the forecast-watch fields (None =
        the observed default). Writes stay on the loop thread like every
        other writer."""
        if severity_min is not None and severity_min not in SEVERITY_ORDER:
            raise ValueError(
                f"severity_min must be one of {SEVERITY_ORDER}, not "
                f"{severity_min!r}")
        wid = watch_id or uuid.uuid4().hex[:12]
        now = int(created_at if created_at is not None else time.time())
        self.conn.execute(
            "INSERT INTO watch (watch_id, session_id, subject, relevance_min, "
            "severity_min, created_at, expires_at, mode, probability_min, "
            "probability_delta_min) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (wid, str(session_id), str(subject), _unit_or_none(relevance_min),
             severity_min, now,
             int(expires_at) if expires_at else None,
             _norm_mode(mode),
             _unit_or_none(probability_min),
             _unit_or_none(probability_delta_min)))
        self.conn.commit()
        return wid

    def find_watch(self, session_id: str, subject: str, *,
                   now: Optional[int] = None) -> Optional[dict[str, Any]]:
        """A session's live watch for ``subject`` (trimmed, case-insensitive),
        or None. Unicode-correct casefold match — SQLite ``lower()`` is
        ASCII-only, and subjects can be any language."""
        target = str(subject).strip().casefold()
        for watch in self.list_watches(session_id=session_id, now=now):
            if str(watch["subject"]).strip().casefold() == target:
                return watch
        return None

    def update_watch(self, watch_id: str, *,
                     relevance_min: Optional[float] = None,
                     set_relevance: bool = False,
                     severity_min: Optional[str] = None,
                     set_severity: bool = False,
                     expires_at: Optional[int] = None,
                     set_expires: bool = False,
                     mode: Optional[str] = None, set_mode: bool = False,
                     probability_min: Optional[float] = None,
                     set_probability_min: bool = False,
                     probability_delta_min: Optional[float] = None,
                     set_probability_delta_min: bool = False) -> bool:
        """Update selected fields of an existing watch (see the upsert in
        ``NewsMcpService.news_watch``). Only the ``set_*`` fields are written,
        so re-adding a subject without a severity word preserves the prior
        floor instead of silently clearing it to NULL."""
        sets: list[str] = []
        args: list[Any] = []
        if set_relevance:
            sets.append("relevance_min = ?")
            args.append(_unit_or_none(relevance_min))
        if set_severity:
            if severity_min is not None and severity_min not in SEVERITY_ORDER:
                raise ValueError(
                    f"severity_min must be one of {SEVERITY_ORDER}, not "
                    f"{severity_min!r}")
            sets.append("severity_min = ?")
            args.append(severity_min)
        if set_expires:
            sets.append("expires_at = ?")
            args.append(int(expires_at) if expires_at else None)
        if set_mode:
            sets.append("mode = ?")
            args.append(_norm_mode(mode))
        if set_probability_min:
            sets.append("probability_min = ?")
            args.append(_unit_or_none(probability_min))
        if set_probability_delta_min:
            sets.append("probability_delta_min = ?")
            args.append(_unit_or_none(probability_delta_min))
        if not sets:
            return False
        args.append(watch_id)
        cur = self.conn.execute(
            f"UPDATE watch SET {', '.join(sets)} WHERE watch_id = ?", args)
        self.conn.commit()
        return cur.rowcount > 0

    def remove_watch(self, watch_id: str, *,
                     session_id: Optional[str] = None) -> bool:
        """Delete a watch. When ``session_id`` is given, only that session's own
        watch is removed (a peer cannot cancel another's subscription)."""
        if session_id is not None:
            cur = self.conn.execute(
                "DELETE FROM watch WHERE watch_id = ? AND session_id = ?",
                (watch_id, str(session_id)))
        else:
            cur = self.conn.execute(
                "DELETE FROM watch WHERE watch_id = ?", (watch_id,))
        self.conn.commit()
        return cur.rowcount > 0

    def list_watches(self, *, session_id: Optional[str] = None,
                     now: Optional[int] = None) -> list[dict[str, Any]]:
        """Non-expired watches, oldest first. Scoped to one session when given
        (the matcher passes ``session_id=None`` to sweep every subscription)."""
        ts = int(now if now is not None else time.time())
        clauses = ["(expires_at IS NULL OR expires_at > ?)"]
        args: list[Any] = [ts]
        if session_id is not None:
            clauses.append("session_id = ?")
            args.append(str(session_id))
        rows = self.conn.execute(
            "SELECT * FROM watch WHERE " + " AND ".join(clauses)
            + " ORDER BY created_at", args).fetchall()
        return [{
            "watch_id": r["watch_id"], "session_id": r["session_id"],
            "subject": r["subject"],
            "relevance_min": self._row_opt(r, "relevance_min"),
            "severity_min": r["severity_min"], "created_at": r["created_at"],
            "expires_at": r["expires_at"],
            # Forecast-watch fields (NULL on legacy/observed rows).
            "mode": self._row_opt(r, "mode") or "observed",
            "probability_min": self._row_opt(r, "probability_min"),
            "probability_delta_min": self._row_opt(r, "probability_delta_min"),
        } for r in rows]

    # -- subject profiles ----------------------------------------
    def list_subject_profiles(self) -> list[dict[str, Any]]:
        """Every cached subject profile (see :mod:`y_news.subjects`)."""
        rows = self.conn.execute(
            "SELECT * FROM subject_profile ORDER BY updated_at").fetchall()
        return [{
            "subject_key": r["subject_key"], "subject": r["subject"],
            "paraphrase": r["paraphrase"] or "",
            "aspects": _json_list(r["aspects"]),
            "exclusions": _json_list(r["exclusions"]),
            "terms": _json_list(r["terms"]),
            "updated_at": int(r["updated_at"] or 0),
        } for r in rows]

    def upsert_subject_profile(self, *, subject_key: str, subject: str,
                               paraphrase: str, aspects: Iterable[str],
                               exclusions: Iterable[str],
                               terms: Iterable[str], updated_at: int) -> None:
        self.conn.execute(
            "INSERT INTO subject_profile (subject_key, subject, paraphrase, "
            "aspects, exclusions, terms, updated_at) "
            "VALUES (?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(subject_key) DO UPDATE SET subject = excluded.subject, "
            "paraphrase = excluded.paraphrase, aspects = excluded.aspects, "
            "exclusions = excluded.exclusions, terms = excluded.terms, "
            "updated_at = excluded.updated_at",
            (subject_key, subject, paraphrase, json.dumps(list(aspects)),
             json.dumps(list(exclusions)), json.dumps(list(terms)),
             int(updated_at)))
        self.conn.commit()

    def delete_subject_profiles(self, subject_keys: Iterable[str]) -> int:
        """Drop profiles whose subject no longer has a live watch."""
        keys = [str(k) for k in subject_keys]
        if not keys:
            return 0
        cur = self.conn.execute(
            "DELETE FROM subject_profile WHERE subject_key IN ("
            + ",".join("?" * len(keys)) + ")", keys)
        self.conn.commit()
        return cur.rowcount

    @staticmethod
    def _row_opt(row: Any, key: str) -> Any:
        """Tolerate a pre-migration DB missing an added column."""
        try:
            return row[key]
        except (KeyError, IndexError):
            return None

    # -- alert gate memory -----------------------------------
    def get_alert_state(self, story_id: str,
                        watch_key: str) -> Optional[sqlite3.Row]:
        """The gate episode row for one (story, watch-or-global) pair, or None."""
        return self.conn.execute(
            "SELECT * FROM alert_state WHERE story_id = ? AND watch_key = ?",
            (story_id, watch_key)).fetchone()

    def upsert_alert_state(self, *, story_id: str, watch_key: str,
                           first_fired_ts: Optional[int],
                           last_fired_ts: Optional[int],
                           last_severity: Optional[str],
                           last_source_count: Optional[int],
                           fire_count: int) -> None:
        """Persist a gate episode so dedupe/cooldown survives a restart (a story
        already alerted before the restart is not re-paged)."""
        self.conn.execute(
            """
            INSERT INTO alert_state (
              story_id, watch_key, first_fired_ts, last_fired_ts,
              last_severity, last_source_count, fire_count
            ) VALUES (?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(story_id, watch_key) DO UPDATE SET
              first_fired_ts=excluded.first_fired_ts,
              last_fired_ts=excluded.last_fired_ts,
              last_severity=excluded.last_severity,
              last_source_count=excluded.last_source_count,
              fire_count=excluded.fire_count
            """,
            (story_id, watch_key, first_fired_ts, last_fired_ts, last_severity,
             last_source_count, int(fire_count)))
        self.conn.commit()

    # -- alert content dedupe (cross-story) --------------------------------
    def record_alert_fingerprint(self, watch_key: str, story_id: str,
                                  fingerprint: Any, fired_ts: int,
                                  headline_en: Optional[str] = None,
                                  session_id: Optional[str] = None) -> None:
        """Remember the split-signal fingerprint of an alert that just fired.

        ``fingerprint`` is an :class:`~y_news.alerts.Fingerprint` (duck-typed:
        ``.entities`` / ``.headline`` / ``.topics`` token sets). Keyed on
        (watch_key, story_id) so a story's own escalation re-fire just refreshes
        its row; the matcher compares a new story against the *other* stories'
        rows to suppress near-duplicate news that clustering split. The merged
        ``tokens`` column is kept populated for backward compatibility.
        ``headline_en`` — the story's English headline — is stored so the
        semantic same-event judge has readable text to compare (tokens alone
        can't carry meaning across a full rewording). ``session_id`` is the
        recipient (None = a broadcast/breaking alert) so dedupe can be scoped to
        what one recipient received, independent of the alert *level*.
        ``seen_headline_tokens`` accumulates across re-fires, so a later
        development is measured against everything already delivered for the
        story, not only the last headline."""
        ent = sorted(set(fingerprint.entities))
        hdr = sorted(set(fingerprint.headline))
        top = sorted(set(fingerprint.topics))
        merged = sorted(set(ent) | set(hdr))
        prev = self.conn.execute(
            "SELECT seen_headline_tokens, headline_tokens FROM alert_fingerprint "
            "WHERE watch_key = ? AND story_id = ?",
            (watch_key, story_id)).fetchone()
        seen = set(hdr)
        if prev is not None:
            seen |= set(_load_list(prev["seen_headline_tokens"]
                                   or prev["headline_tokens"]))

        def _j(v: list[str]) -> str:
            return json.dumps(v, ensure_ascii=False)

        self.conn.execute(
            """
            INSERT INTO alert_fingerprint
              (watch_key, story_id, tokens, entity_tokens, headline_tokens,
               topic_tokens, headline_en, session_id, seen_headline_tokens,
               fired_ts)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(watch_key, story_id) DO UPDATE SET
              tokens=excluded.tokens, entity_tokens=excluded.entity_tokens,
              headline_tokens=excluded.headline_tokens,
              topic_tokens=excluded.topic_tokens,
              headline_en=excluded.headline_en,
              session_id=excluded.session_id,
              seen_headline_tokens=excluded.seen_headline_tokens,
              fired_ts=excluded.fired_ts
            """,
            (watch_key, story_id, _j(merged), _j(ent), _j(hdr), _j(top),
             (str(headline_en) if headline_en else None),
             (str(session_id) if session_id else None), _j(sorted(seen)),
             int(fired_ts)))
        self.conn.commit()

    def story_delivered_headlines(
            self, story_id: str, *, session_id: Optional[str], since_ts: int,
            broadcast_since_ts: int = 0) -> tuple[set[str], list[str]]:
        """What one recipient has already been told about *this* story:
        ``(union of headline tokens, English headlines newest first)``.

        Scoped like :meth:`recent_alert_fingerprints` — the session's own rows
        plus broadcasts — except that a broadcast only counts from
        ``broadcast_since_ts`` on: one that fired before the recipient's watch
        existed never reached them (a broadcast's audience is resolved at lease
        time), so it must not make their first match look like a repeat."""
        where = "story_id = ? AND fired_ts >= ? AND (session_id IS NULL AND fired_ts >= ?"
        args: list[Any] = [str(story_id), int(since_ts), int(broadcast_since_ts)]
        if session_id is not None:
            where += " OR session_id = ?"
            args.append(str(session_id))
        rows = self.conn.execute(
            "SELECT seen_headline_tokens, headline_tokens, tokens, headline_en "
            "FROM alert_fingerprint WHERE " + where + ") ORDER BY fired_ts DESC",
            args).fetchall()
        tokens: set[str] = set()
        headlines: list[str] = []
        for r in rows:
            tokens |= set(_load_list(r["seen_headline_tokens"]
                                     or r["headline_tokens"] or r["tokens"]))
            if r["headline_en"] and r["headline_en"] not in headlines:
                headlines.append(r["headline_en"])
        return tokens, headlines

    def story_alert_scopes(self, story_id: str, *, since_ts: int
                           ) -> list[tuple[str, Optional[str], int]]:
        """``(watch_key, session_id, fired_ts)`` for every alert already fired
        for *this exact* story at or after ``since_ts``.

        The cross-*level* counterpart to :meth:`recent_alert_fingerprints`,
        which deliberately skips same-story rows because it exists to catch
        stories clustering split apart. One story can still be delivered twice
        to one recipient the other way round — as a breaking broadcast *and* as
        a subject match, or through two of that session's watches — and the
        matcher uses this to let only the first one through. ``session_id`` is
        NULL for a broadcast, i.e. an alert every subscribed recipient received;
        ``fired_ts`` lets the caller tell whether a watch even existed yet when
        that broadcast went out."""
        rows = self.conn.execute(
            "SELECT watch_key, session_id, fired_ts FROM alert_fingerprint "
            "WHERE story_id = ? AND fired_ts >= ?",
            (str(story_id), int(since_ts))).fetchall()
        return [(r["watch_key"], r["session_id"], int(r["fired_ts"] or 0))
                for r in rows]

    def watch_sessions(self, *, now: Optional[int] = None) -> list[str]:
        """Y sessions holding at least one non-expired watch, oldest watch first.

        The subscription record y-news actually keeps: a session that has never
        asked for a subject is not a news user, and :meth:`lease_alerts` uses
        this to keep breaking broadcasts off it (see ``breaking_scope``)."""
        ts = int(now if now is not None else time.time())
        rows = self.conn.execute(
            "SELECT session_id, MIN(created_at) AS first_seen FROM watch "
            "WHERE (expires_at IS NULL OR expires_at > ?) AND session_id <> '' "
            "GROUP BY session_id ORDER BY first_seen, session_id",
            (ts,)).fetchall()
        return [r["session_id"] for r in rows]

    def recent_alert_fingerprints(
            self, *, session_id: Optional[str], since_ts: int
    ) -> list[tuple[str, dict[str, set[str]], Optional[str]]]:
        """(story_id, {entities, headline, topics}, headline_en) for the alerts
        one *recipient* already received at or after ``since_ts`` — the candidate
        set the matcher dedupes a new story against, scoped by recipient rather
        than by alert level so the same news is suppressed whether it arrives as
        a breaking broadcast or a subject match.

        ``session_id`` not None → that session's own alerts PLUS every broadcast
        (breaking) it also receives. ``session_id`` None → a breaking alert's
        scope: broadcasts only (it reaches users who never saw another session's
        watch match, so it may only dedupe against other broadcasts).

        Legacy rows (pre-split-signal migration) carry only the merged ``tokens``
        bag; they surface it as ``headline`` with empty entities/topics so they
        degrade to the no-entity headline-only match. ``headline_en`` is None on
        rows predating that column (the semantic judge skips those candidates)."""
        if session_id is not None:
            where = "(session_id = ? OR session_id IS NULL) AND fired_ts >= ?"
            args: tuple[Any, ...] = (str(session_id), int(since_ts))
        else:
            where = "session_id IS NULL AND fired_ts >= ?"
            args = (int(since_ts),)
        rows = self.conn.execute(
            "SELECT story_id, tokens, entity_tokens, headline_tokens, "
            "topic_tokens, headline_en FROM alert_fingerprint "
            "WHERE " + where, args).fetchall()
        out: list[tuple[str, dict[str, set[str]], Optional[str]]] = []
        for r in rows:
            if r["entity_tokens"] is None and r["headline_tokens"] is None:
                # Legacy row: only the merged bag survives.
                bags = {"entities": set(), "topics": set(),
                        "headline": set(_load_list(r["tokens"]))}
            else:
                bags = {"entities": set(_load_list(r["entity_tokens"])),
                        "headline": set(_load_list(r["headline_tokens"])),
                        "topics": set(_load_list(r["topic_tokens"]))}
            out.append((r["story_id"], bags, r["headline_en"]))
        return out

    # -- durable alert delivery --------------------------------------------
    def enqueue_alert(self, alert: dict[str, Any], *,
                      now: Optional[int] = None) -> str:
        """Persist one alert in the delivery outbox and return its stable id.

        The finding's own ``id`` is deterministic for a gated episode and is
        therefore the idempotency key. Re-enqueueing the same finding after a
        retry or partial failure is harmless.
        """
        payload = dict(alert)
        alert_id = str(payload.get("id") or uuid.uuid4())
        payload["id"] = alert_id
        severity = str(payload.get("severity") or "info").lower()
        if severity not in SEVERITY_ORDER:
            raise ValueError(
                "alert severity must be one of: info, warning, critical")
        payload["severity"] = severity
        created_at = int(payload.get("ts") or now or time.time())
        payload["ts"] = created_at
        target = str(payload.get("session_id") or "").strip() or None
        if target == "global":
            target = None
        self.conn.execute(
            """
            INSERT OR IGNORE INTO alert_outbox (
              alert_id, target_session_id, severity, payload, created_at
            ) VALUES (?, ?, ?, ?, ?)
            """,
            (alert_id, target, severity,
             json.dumps(payload, ensure_ascii=False), created_at))
        self.conn.commit()
        return alert_id

    def lease_alerts(self, *, consumer_id: str,
                     severity_min: str = "info",
                     session_ids: Optional[Iterable[str]] = None,
                     recipients: Optional[Iterable[str]] = None,
                     breaking_scope: str = "off",
                     limit: int = 100, lease_secs: int = 90,
                     max_age_secs: Optional[int] = None,
                     now: Optional[int] = None) -> list[dict[str, Any]]:
        """Lease eligible alerts for one logical pump.

        A non-NULL ``session_ids`` scopes targeted findings to those Y
        sessions while still admitting broadcast alerts. Passing ``None`` is
        the backwards-compatible administrative view and can see all targets.
        Delivery is at-least-once: an unacked lease becomes visible again.

        ``recipients`` is the pump's *current* recipient list and turns on
        per-finding routing: every returned finding carries the subset of it
        that should actually receive that alert as ``recipient_session_ids``
        (the contract the bridge alert pump prefers over plain ``session_id``
        targeting), and an alert with nobody left to receive it is acked as
        suppressed rather than returned — an empty recipient list makes the pump
        skip *without* acking, which would re-lease the row on every poll
        forever. ``recipients=None`` disables the whole mechanism (legacy and
        administrative callers), exactly as before.

        Two things narrow a broadcast's audience. ``exclude_session_ids`` on the
        finding drops recipients that already received the same story by another
        route (``alerts.AlertMatcher`` sets it for a breaking copy of a story it
        just delivered as a subject match). ``breaking_scope`` decides who is a
        news subscriber at all: ``"off"`` (the default) delivers no broadcast
        to anyone — alerts are opt-in, one subject on one session, and a
        broadcast still queued (or leased by an administrative call with no
        routing) is acked as suppressed; ``"watchers"`` keeps breaking
        broadcasts to the polled sessions that hold a watch and to nobody when
        none does; ``"all"`` restores the fan-out-to-every-recipient behaviour.

        ``max_age_secs`` bounds how stale a delivered alert may be: an older row
        is never leased, however long the pump was away (:meth:`prune` removes
        it on the same horizon).
        """
        consumer = str(consumer_id).strip()
        if not consumer:
            raise ValueError("consumer_id must not be empty")
        severity = str(severity_min or "info").lower()
        if severity not in SEVERITY_ORDER:
            raise ValueError(
                "severity_min must be one of: info, warning, critical")
        ts = int(now if now is not None else time.time())
        lease_until = ts + max(1, int(lease_secs))
        limit = max(1, min(int(limit), 1000))
        floor = SEVERITY_ORDER.index(severity)
        sessions = ([str(value).strip() for value in session_ids
                     if str(value).strip()]
                    if session_ids is not None else None)
        # An EMPTY recipient list carries no routing information — it is the
        # administrative/legacy call shape, not "nobody wants this" — so it
        # disables per-finding routing exactly as None does. Reading it as an
        # empty audience would suppress-ack every broadcast in the queue.
        audience = ([str(value).strip() for value in recipients
                     if str(value).strip()] or None
                    if recipients is not None else None)

        severity_sql = (
            "CASE o.severity WHEN 'critical' THEN 2 "
            "WHEN 'warning' THEN 1 ELSE 0 END >= ?")
        clauses = [severity_sql,
                   "(d.acked_at IS NULL)",
                   "(d.leased_until IS NULL OR d.leased_until <= ?)"]
        args: list[Any] = [consumer, floor, ts]
        if max_age_secs is not None:
            clauses.append("o.created_at >= ?")
            args.append(ts - max(0, int(max_age_secs)))
        if sessions is not None:
            if sessions:
                placeholders = ",".join("?" for _ in sessions)
                clauses.append(
                    f"(o.target_session_id IS NULL OR "
                    f"o.target_session_id IN ({placeholders}))")
                args.extend(sessions)
            else:
                clauses.append("o.target_session_id IS NULL")
        args.append(limit)

        select_sql = ("SELECT o.* FROM alert_outbox o "
                      "LEFT JOIN alert_delivery d ON d.alert_id = o.alert_id "
                      "AND d.consumer_id = ? WHERE " + " AND ".join(clauses)
                      + " ORDER BY o.created_at, o.alert_id LIMIT ?")

        conn = self.conn
        # Read-only pre-check BEFORE taking the write lock. news_wait_alert
        # calls this on a sub-second cadence per consumer and the queue is
        # empty almost every time; opening BEGIN IMMEDIATE for that took the
        # database's single write lock ~120 times per poll purely to discover
        # there was nothing to lease, contending with the collector's writer
        # for the whole poll window. An empty pre-check now costs one WAL read
        # and no lock at all.
        #
        # It is deliberately NOT authoritative: the same SELECT is re-run
        # inside the transaction below, so two pollers sharing one consumer_id
        # still cannot double-lease a row. Closing the probe cursor explicitly
        # keeps its read statement from staying open across the BEGIN.
        probe = conn.execute(select_sql, args)
        has_rows = probe.fetchone() is not None
        probe.close()
        if not has_rows:
            return []

        findings: list[dict[str, Any]] = []
        conn.execute("BEGIN IMMEDIATE")
        try:
            rows = conn.execute(select_sql, args).fetchall()
            # Resolved once per lease, not per row: every broadcast in a batch
            # shares the same audience.
            broadcast_to: Optional[list[str]] = None
            broadcasts_off = str(breaking_scope or "off").lower() == "off"
            for row in rows:
                try:
                    finding = json.loads(row["payload"])
                except (json.JSONDecodeError, TypeError):
                    finding = {}
                if not isinstance(finding, dict):
                    finding = {}
                finding["alert_id"] = row["alert_id"]
                if broadcasts_off and not row["target_session_id"]:
                    # Nobody subscribed to broadcasts. Checked before the
                    # routing branch because an unrouted lease (no audience)
                    # would otherwise hand it to a pump that fans it out to
                    # every session it serves.
                    _ack_suppressed(conn, row["alert_id"], consumer, ts)
                    continue
                if audience is not None:
                    target = row["target_session_id"]
                    if target:
                        # A targeted alert is only ever for its owner. When that
                        # owner is not a current recipient we leave the call to
                        # the pump (it skips without acking, so the alert
                        # resurfaces when they come back) rather than reading an
                        # absent session as a refusal.
                        base = [str(target)]
                    else:
                        if broadcast_to is None:
                            broadcast_to = _broadcast_audience(
                                conn, audience, breaking_scope, ts)
                        base = broadcast_to
                    drop = {str(v) for v in
                            (finding.get("exclude_session_ids") or [])}
                    eligible = [sid for sid in base if sid not in drop]
                    if not eligible:
                        # Nobody is left: ack it as suppressed so it leaves the
                        # queue instead of being re-leased on every poll.
                        _ack_suppressed(conn, row["alert_id"], consumer, ts)
                        continue
                    finding["recipient_session_ids"] = eligible
                conn.execute(
                    """
                    INSERT INTO alert_delivery (
                      alert_id, consumer_id, leased_until, acked_at, attempts
                    ) VALUES (?, ?, ?, NULL, 1)
                    ON CONFLICT(alert_id, consumer_id) DO UPDATE SET
                      leased_until=excluded.leased_until,
                      attempts=alert_delivery.attempts + 1
                    """, (row["alert_id"], consumer, lease_until))
                findings.append(finding)
            conn.commit()
        except Exception:
            conn.rollback()
            raise
        return findings

    def ack_alerts(self, *, consumer_id: str, alert_ids: Iterable[str],
                   now: Optional[int] = None) -> int:
        """Acknowledge leases after every intended Y session accepted them."""
        consumer = str(consumer_id).strip()
        ids = list(dict.fromkeys(str(value).strip() for value in alert_ids
                                if str(value).strip()))
        if not consumer or not ids:
            return 0
        placeholders = ",".join("?" for _ in ids)
        cur = self.conn.execute(
            "UPDATE alert_delivery SET acked_at = ?, leased_until = NULL "
            f"WHERE consumer_id = ? AND alert_id IN ({placeholders}) "
            "AND acked_at IS NULL", [int(now if now is not None else time.time()),
                                     consumer, *ids])
        self.conn.commit()
        return cur.rowcount

    def pending_alert_count(self, *, consumer_id: Optional[str] = None) -> int:
        """Count retained outbox rows, or unacked rows for one consumer."""
        if consumer_id is None:
            return int(self.conn.execute(
                "SELECT COUNT(*) FROM alert_outbox").fetchone()[0])
        return int(self.conn.execute(
            "SELECT COUNT(*) FROM alert_outbox o LEFT JOIN alert_delivery d "
            "ON d.alert_id=o.alert_id AND d.consumer_id=? "
            "WHERE d.acked_at IS NULL", (str(consumer_id),)).fetchone()[0])

    def alert_backlog(self, *, now: Optional[int] = None,
                      max_age_secs: Optional[int] = None) -> dict[str, Any]:
        """Delivery backlog for news_status observability.

        Delivery is pull-based: enqueue_alert writes durably to alert_outbox and
        an alert only leaves the queue once the llm_bridge pump leases, sends,
        and acks it. This surfaces whether that drain is keeping up — a rising
        ``undelivered`` (or an old ``oldest_undelivered_age_secs``) is the
        tell-tale of a stalled pump / no recipient session, the exact blind spot
        that let a backlog build unseen.

        * ``total`` — retained outbox rows (delivered-but-unpruned included;
          they age out with ``summary_retention_days``).
        * ``undelivered`` — rows no consumer has acked yet, i.e. alerts still
          owed to a recipient. An alert :meth:`lease_alerts` suppressed (nobody
          was left to receive it) is acked and so counts as drained, not stuck.
        * ``oldest_undelivered_age_secs`` — age of the oldest undelivered row
          (present only when ``undelivered`` > 0).
        """
        ts = int(now if now is not None else time.time())
        total = int(self.conn.execute(
            "SELECT COUNT(*) FROM alert_outbox").fetchone()[0])
        # Past max_age_secs an alert can no longer be leased, so it is not
        # owed to anyone even before prune() gets to it.
        cutoff = ts - int(max_age_secs) if max_age_secs is not None else 0
        cnt, oldest = self.conn.execute(
            "SELECT COUNT(*), MIN(o.created_at) FROM alert_outbox o "
            "WHERE o.created_at >= ? AND NOT EXISTS (SELECT 1 FROM "
            "alert_delivery d WHERE d.alert_id = o.alert_id AND "
            "d.acked_at IS NOT NULL)", (cutoff,)
        ).fetchone()
        out: dict[str, Any] = {"total": total, "undelivered": int(cnt or 0)}
        if cnt and oldest is not None:
            out["oldest_undelivered_age_secs"] = max(0, ts - int(oldest))
        return out

    # -- retention -----------------------------------------------
    def prune(self, *, now: Optional[float] = None,
              raw_retention_days: float = 7.0,
              summary_retention_days: float = 180.0,
              alert_retention_secs: Optional[float] = None) -> dict[str, int]:
        """Prune returns per-table deleted-row counts.

        Raw ``article`` rows not attached to any story age out after
        ``raw_retention_days``; everything — including the ``summary`` /
        ``story`` archive and story-attached articles — ages out after
        ``summary_retention_days``. Expired watches and gate rows for
        pruned-away stories go with them. The delivery outbox alone follows
        ``alert_retention_secs`` when given (``alerts.max_age_secs``): an alert
        is only deliverable that long, whereas the gate memory
        (``alert_state`` / ``alert_fingerprint``) must outlive it so a long-
        running story does not alert again.
        """
        ts = float(now if now is not None else time.time())
        raw_cutoff = int(ts - max(0.0, raw_retention_days) * 86400)
        long_cutoff = int(ts - max(0.0, summary_retention_days) * 86400)
        alert_cutoff = (int(ts - max(0.0, float(alert_retention_secs)))
                        if alert_retention_secs is not None else long_cutoff)
        conn = self.conn
        counts = {
            "articles": conn.execute(
                "DELETE FROM article WHERE (fetched < ? AND story_id IS NULL)"
                " OR fetched < ?", (raw_cutoff, long_cutoff)).rowcount,
            "summaries": conn.execute(
                "DELETE FROM summary WHERE ts < ?", (long_cutoff,)).rowcount,
            "stories": conn.execute(
                "DELETE FROM story WHERE COALESCE(last_ts, first_ts, 0) < ?",
                (long_cutoff,)).rowcount,
            "watches": conn.execute(
                "DELETE FROM watch WHERE expires_at IS NOT NULL"
                " AND expires_at < ?", (int(ts),)).rowcount,
            "alert_states": conn.execute(
                "DELETE FROM alert_state WHERE last_fired_ts IS NOT NULL"
                " AND last_fired_ts < ?", (long_cutoff,)).rowcount,
            "alert_fingerprints": conn.execute(
                "DELETE FROM alert_fingerprint WHERE fired_ts < ?",
                (long_cutoff,)).rowcount,
            "alert_deliveries": conn.execute(
                "DELETE FROM alert_delivery WHERE alert_id IN "
                "(SELECT alert_id FROM alert_outbox WHERE created_at < ?)",
                (alert_cutoff,)).rowcount,
            "alerts": conn.execute(
                "DELETE FROM alert_outbox WHERE created_at < ?",
                (alert_cutoff,)).rowcount,
        }
        conn.commit()
        return counts

    # -- readers ------------------------------------------------------------
    def source_last_success(self) -> dict[str, int]:
        """Each source's last successful poll as last persisted — where the
        collector's admission window resumes after a restart. A source with
        no row (a new archive, a new source) is absent: its first poll."""
        cur = self.conn.execute(
            "SELECT name, last_success FROM source_health "
            "WHERE last_success IS NOT NULL")
        return {row[0]: int(row[1]) for row in cur.fetchall()}

    def recent_article_ids(self, *, since_ts: int) -> list[str]:
        """Ids fetched since ``since_ts`` — seeds the collector's seen-set so a
        restart doesn't recount archived items as new."""
        cur = self.conn.execute(
            "SELECT id FROM article WHERE fetched >= ?", (since_ts,))
        return [row[0] for row in cur.fetchall()]

    def recent_source_titles(self, *, since_ts: int
                             ) -> list[tuple[str, str, int]]:
        """(source, title, fetched) since ``since_ts`` — seeds the collector's
        exact-news set, so a re-served item stays a duplicate across restarts
        until it ages out exactly as it would have in-process."""
        cur = self.conn.execute(
            "SELECT source, title, fetched FROM article "
            "WHERE fetched >= ? AND title IS NOT NULL", (since_ts,))
        return [(row[0], row[1], int(row[2])) for row in cur.fetchall()]

    def query_headlines(self, *, topic: Optional[str] = None,
                        region: Optional[str] = None,
                        language: Optional[str] = None,
                        limit: int = 20) -> list[Headline]:
        """Newest-first archived headlines matching the tool filters.

        Region/language filter in SQL (indexed scan, newest first); the topic
        filter runs in Python over a bounded candidate window because SQLite's
        LIKE/lower() are ASCII-only and the archive is multilingual.

        Rows carry both the raw feed ``title``/``summary`` and the pipeline's
        ``headline_en`` (NULL until the gate has scored the item), so a caller
        serving a non-English archive row always has English text available.
        """
        limit = max(1, min(int(limit), 100))
        sql = "SELECT * FROM article"
        clauses: list[str] = []
        args: list[Any] = []
        if region:
            clauses.append("region = ? COLLATE NOCASE")
            args.append(str(region))
        if language:
            clauses.append("language = ? COLLATE NOCASE")
            args.append(str(language))
        if clauses:
            sql += " WHERE " + " AND ".join(clauses)
        sql += " ORDER BY COALESCE(published, fetched) DESC LIMIT ?"
        # With a topic to match we widen the scan window, then filter down.
        args.append(1000 if topic else limit)

        # Every whitespace-separated topic term must appear (AND, any order):
        # "iran war" hits a title carrying both words, where the literal
        # phrase almost never occurs. Single-term topics behave as before.
        topic_terms = topic.casefold().split() if topic else []
        out: list[Headline] = []
        for row in self.conn.execute(sql, args):
            if topic_terms:
                haystack = (f"{row['title'] or ''} "
                            f"{row['raw_summary'] or ''}").casefold()
                if not all(term in haystack for term in topic_terms):
                    continue
            out.append({
                "id": row["id"],
                "title": row["title"],
                # The gate's English rendering of `title` (NULL until the item
                # is scored, and always NULL with no bridge). Served alongside
                # the original so a non-English item has English text to
                # narrate from — news_headlines reads raw feed rows, so without
                # it every de/fr/es headline reached the user untranslated.
                "headline_en": row["headline_en"],
                "url": row["url"],
                "source": row["source"],
                "region": row["region"],
                "language": row["language"],
                "published": row["published"],
                # The news item's date and time as the agent reports it.
                "published_at": format_news_time(
                    row["published"], row["published_date_only"]),
                "summary": row["raw_summary"],
                "fetched": row["fetched"],
            })
            if len(out) >= limit:
                break
        return out

    @staticmethod
    def _summary_filters(prefix: str, *, since: Optional[int] = None,
                         until: Optional[int] = None,
                         region: Optional[str] = None,
                         as_of: Optional[int] = None
                         ) -> tuple[str, list[Any]]:
        """Build the shared read filter (``AND`` clauses + args) over the
        ``summary`` table addressed by ``prefix`` (``"s."`` when aliased, ``""``
        when not).

        The temporal cutoffs (``since``/``until``/``as_of``) all bound the
        summary's own write clock ``ts`` — monotonic and never retroactive,
        unlike a feed-declared ``published`` — so ``as_of`` is the honest
        "what did we know by t" guard. ``region`` matches stories
        carrying at least one article from that ISO region.
        """
        clauses: list[str] = []
        args: list[Any] = []
        if since is not None:
            clauses.append(f"{prefix}ts >= ?")
            args.append(int(since))
        if until is not None:
            clauses.append(f"{prefix}ts <= ?")
            args.append(int(until))
        if as_of is not None:
            clauses.append(f"{prefix}ts <= ?")
            args.append(int(as_of))
        if region:
            clauses.append(
                f"{prefix}story_id IN (SELECT story_id FROM article "
                "WHERE region = ? COLLATE NOCASE)")
            args.append(str(region))
        return ("".join(" AND " + c for c in clauses), args)

    def search_summaries(self, query: str, *, since: Optional[int] = None,
                         until: Optional[int] = None,
                         region: Optional[str] = None, limit: int = 20,
                         as_of: Optional[int] = None) -> list[dict[str, Any]]:
        """FTS5 search over the English summary archive (``news_search``).

        Optional ``since``/``until``/``region``/``as_of`` narrow the hits (see
        :meth:`_summary_filters`); with no filters this is the plain relevance
        search the pipeline tests use. Degrades to a LIKE scan when the SQLite
        build lacks FTS5.
        """
        limit = max(1, min(int(limit), 100))
        if self.fts_enabled:
            fts_query = _fts_quote(query)
            if not fts_query:
                return []
            extra, args = self._summary_filters(
                "s.", since=since, until=until, region=region, as_of=as_of)
            rows = self.conn.execute(
                "SELECT s.rowid, s.* FROM summary_fts f "
                "JOIN summary s ON s.rowid = f.rowid "
                "WHERE summary_fts MATCH ?" + extra
                + " ORDER BY rank LIMIT ?",
                [fts_query, *args, limit]).fetchall()
        else:  # degraded but functional without the FTS5 module
            like = f"%{query}%"
            extra, args = self._summary_filters(
                "", since=since, until=until, region=region, as_of=as_of)
            rows = self.conn.execute(
                "SELECT rowid, * FROM summary "
                "WHERE (headline_en LIKE ? OR summary_en LIKE ?)" + extra
                + " ORDER BY ts DESC LIMIT ?",
                [like, like, *args, limit]).fetchall()
        return [dict(row) for row in rows]

    def summaries_for_story(self, story_id: str, *,
                            as_of: Optional[int] = None
                            ) -> list[dict[str, Any]]:
        """A story's summary revisions, oldest first (``news_story``).

        ``as_of`` drops revisions written after the cutoff, so the returned
        history is exactly what was on record at that instant."""
        sql = "SELECT rowid, * FROM summary WHERE story_id = ?"
        args: list[Any] = [story_id]
        if as_of is not None:
            sql += " AND ts <= ?"
            args.append(int(as_of))
        sql += " ORDER BY ts ASC, rowid ASC"
        return [dict(row) for row in self.conn.execute(sql, args)]

    def recent_summaries(self, *, since: Optional[int] = None,
                         until: Optional[int] = None,
                         as_of: Optional[int] = None,
                         limit: int = 200) -> list[dict[str, Any]]:
        """One row per story — its newest summary within the window — newest
        first (``news_digest``).

        A developing story is re-summarized over its life; the
        digest wants each story once, at its latest known state, so this keeps
        only the top-``ts`` revision per ``story_id`` (ties broken by rowid).
        """
        limit = max(1, min(int(limit), 500))
        extra, args = self._summary_filters(
            "", since=since, until=until, as_of=as_of)
        where = (" WHERE" + extra[len(" AND"):]) if extra else ""
        rows = self.conn.execute(
            "SELECT story_id, ts, headline_en, summary_en, severity, "
            "entities, topics, sources, source_count, first_seen FROM ("
            "  SELECT rowid AS _rid, *, ROW_NUMBER() OVER ("
            "    PARTITION BY story_id ORDER BY ts DESC, rowid DESC) AS _rn"
            "  FROM summary" + where + ") WHERE _rn = 1 "
            "ORDER BY ts DESC LIMIT ?",
            [*args, limit]).fetchall()
        return [dict(row) for row in rows]

    def story_urls(self, story_ids: Iterable[str], *,
                   as_of: Optional[int] = None) -> dict[str, str]:
        """Representative (most-recent) article url per story, for citation in
        the Read tools. Skips stories with no url'd article by the cutoff."""
        return {sid: c["url"] for sid, c in
                self.story_citations(story_ids, as_of=as_of).items()}

    def story_citations(self, story_ids: Iterable[str], *,
                        as_of: Optional[int] = None
                        ) -> dict[str, dict[str, Any]]:
        """Per story, its representative (most-recent) url'd article as
        ``{url, published, published_at}`` — the link the read tools cite and
        that article's date and time. Skips stories with no url'd article by
        the cutoff."""
        ids = [str(s) for s in story_ids if s]
        if not ids:
            return {}
        placeholders = ",".join("?" * len(ids))
        # SQLite fills the bare columns from the row that holds the MAX.
        sql = ("SELECT story_id, url, published, published_date_only, "
               "MAX(COALESCE(published, fetched)) "
               f"FROM article WHERE story_id IN ({placeholders}) "
               "AND url IS NOT NULL AND url != ''")
        args: list[Any] = list(ids)
        if as_of is not None:
            sql += " AND fetched <= ?"
            args.append(int(as_of))
        sql += " GROUP BY story_id"
        return {row[0]: {"url": row[1], "published": row[2],
                         "published_at": format_news_time(row[2], row[3])}
                for row in self.conn.execute(sql, args)}

    def stats(self) -> dict[str, Any]:
        """Row counts + archive bounds for news_status."""
        conn = self.conn
        counts = {
            table: conn.execute(f"SELECT COUNT(*) FROM {table}").fetchone()[0]
            for table in ("article", "summary", "story", "watch")
        }
        # Separate single-aggregate queries so each rides the fetched index.
        oldest = conn.execute("SELECT MIN(fetched) FROM article").fetchone()[0]
        newest = conn.execute("SELECT MAX(fetched) FROM article").fetchone()[0]
        return {
            "db_path": self.db_path,
            "articles": counts["article"],
            "summaries": counts["summary"],
            "stories": counts["story"],
            "watches": counts["watch"],
            "alerts": conn.execute(
                "SELECT COUNT(*) FROM alert_outbox").fetchone()[0],
            "oldest_fetched": oldest,
            "newest_fetched": newest,
            "fts_enabled": self.fts_enabled,
        }


__all__ = ["SEVERITY_ORDER", "Store"]
