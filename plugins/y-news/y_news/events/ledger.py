# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Ledger data access — over the shared store connection.

Holds a reference to the core :class:`~y_news.store.Store` and issues all its
reads/writes on ``store.conn`` (the loop-thread connection for the ingest hook;
each worker thread's own connection for the read tools, exactly like
``QueryService``). All writes stay on the collector loop thread by the same
single-writer convention as the rest of the store.

Everything returns plain dicts / ids so it is unit-testable with a bare
in-memory :class:`Store` and no MCP machinery.
"""

from __future__ import annotations

import json
import time
import uuid
from typing import Any, Iterable, Optional

from .. import pipeline
from .extract import EventCandidate
from .schema import VALID_STANCE, VALID_STATUS

# Episode clustering: a story joins the best recent episode whose entity-set
# Jaccard clears this bar, else it opens a new one (looser than story-level
# clustering — an episode spans many distinct sub-stories of one process).
_EPISODE_ENTITY_THRESHOLD = 0.2


def _dumps(value: Any) -> Optional[str]:
    if value is None:
        return None
    if isinstance(value, str):
        return value
    return json.dumps(value, ensure_ascii=False)


def _loads_list(value: Any) -> list[str]:
    if value is None:
        return []
    if isinstance(value, list):
        return [str(v) for v in value]
    try:
        data = json.loads(value)
    except (json.JSONDecodeError, ValueError, TypeError):
        return []
    return [str(v) for v in data] if isinstance(data, list) else []


def _norm(entities: Any) -> set[str]:
    out: set[str] = set()
    for ent in _loads_list(entities):
        out |= pipeline.tokenize(ent)
    return out


class Ledger:
    """Reads/writes for the event/episode ledger over ``store.conn``."""

    def __init__(self, store: Any, *, clock=time.time):
        self._store = store
        self._clock = clock

    @property
    def conn(self):
        return self._store.conn

    # -- episodes ---------------------------------------------------------
    def assign_episode(self, *, story_id: str, entities: Any,
                       regions: Optional[Iterable[str]] = None,
                       first_ts: Optional[int] = None,
                       last_ts: Optional[int] = None,
                       window_days: int = 30,
                       now: Optional[int] = None) -> str:
        """Open or extend the episode this story belongs to; return its id.

        Entity-overlap clustering over episodes touched in the trailing
        ``window_days`` — the summary machinery re-run one level up. Idempotent per
        (episode, story): re-ingesting a story just refreshes the aggregates."""
        now = int(now if now is not None else self._clock())
        my_ents = _norm(entities)
        since = now - int(window_days) * 86400
        best_id: Optional[str] = None
        best_score = 0.0
        for row in self.conn.execute(
                "SELECT episode_id, top_entities FROM episode "
                "WHERE COALESCE(last_ts, first_ts, 0) >= ? "
                "ORDER BY last_ts DESC LIMIT 300", (since,)):
            score = pipeline.jaccard(my_ents, _norm(row["top_entities"]))
            if score >= _EPISODE_ENTITY_THRESHOLD and score > best_score:
                best_score, best_id = score, row["episode_id"]
        episode_id = best_id or f"ep_{story_id[:24]}"
        self._upsert_membership(episode_id, story_id, now)
        self._refresh_episode(episode_id, now, window_days=window_days,
                              seed_entities=my_ents, regions=regions,
                              first_ts=first_ts, last_ts=last_ts)
        return episode_id

    def _upsert_membership(self, episode_id: str, story_id: str,
                           now: int) -> None:
        self.conn.execute(
            "INSERT OR IGNORE INTO episode_story (episode_id, story_id, "
            "added_at) VALUES (?, ?, ?)", (episode_id, story_id, now))

    def _refresh_episode(self, episode_id: str, now: int, *, window_days: int,
                         seed_entities: set[str],
                         regions: Optional[Iterable[str]],
                         first_ts: Optional[int],
                         last_ts: Optional[int]) -> None:
        """Recompute an episode's aggregates from its member stories."""
        story_ids = [r["story_id"] for r in self.conn.execute(
            "SELECT story_id FROM episode_story WHERE episode_id = ?",
            (episode_id,))]
        entities: list[str] = []
        regions_set: set[str] = {str(r).strip() for r in (regions or [])
                                 if str(r).strip()}
        times: list[int] = []
        for sid in story_ids:
            story = self._store.get_story(sid)
            if story is not None:
                entities = pipeline.merge_entities(
                    entities, _loads_list(story["top_entities"]))
                for key in ("first_ts", "last_ts"):
                    val = story[key]
                    if val:
                        times.append(int(val))
            for row in self.conn.execute(
                    "SELECT DISTINCT region FROM article WHERE story_id = ? "
                    "AND region IS NOT NULL", (sid,)):
                if row["region"]:
                    regions_set.add(str(row["region"]))
        ev_count = int(self.conn.execute(
            "SELECT COUNT(*) FROM event WHERE episode_id = ?",
            (episode_id,)).fetchone()[0])
        f_ts = min(times) if times else (first_ts or now)
        l_ts = max(times) if times else (last_ts or now)
        title = " / ".join(entities[:3]) if entities else episode_id
        # An episode goes dormant once nothing has touched it for the window.
        status = "active" if l_ts >= now - int(window_days) * 86400 else "dormant"
        self.conn.execute(
            """
            INSERT INTO episode (episode_id, title, top_entities, regions,
              first_ts, last_ts, story_count, event_count, status)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(episode_id) DO UPDATE SET
              title=excluded.title, top_entities=excluded.top_entities,
              regions=excluded.regions,
              first_ts=MIN(episode.first_ts, excluded.first_ts),
              last_ts=MAX(episode.last_ts, excluded.last_ts),
              story_count=excluded.story_count,
              event_count=excluded.event_count, status=excluded.status
            """,
            (episode_id, title, _dumps(entities[:16]),
             _dumps(sorted(regions_set)), f_ts, l_ts, len(story_ids),
             ev_count, status))
        self.conn.commit()

    def refresh_episode(self, episode_id: str, *,
                        now: Optional[int] = None,
                        window_days: int = 30) -> None:
        """Recompute an episode's aggregates (e.g. after inserting events)."""
        now = int(now if now is not None else self._clock())
        self._refresh_episode(episode_id, now, window_days=window_days,
                              seed_entities=set(), regions=None,
                              first_ts=None, last_ts=None)

    def get_episode(self, episode_id: str) -> Optional[dict[str, Any]]:
        row = self.conn.execute(
            "SELECT * FROM episode WHERE episode_id = ?",
            (episode_id,)).fetchone()
        return self._episode_dict(row) if row is not None else None

    def recent_episodes(self, *, since: Optional[int] = None,
                        status: Optional[str] = None,
                        as_of: Optional[int] = None,
                        limit: int = 100) -> list[dict[str, Any]]:
        clauses: list[str] = []
        args: list[Any] = []
        if since is not None:
            clauses.append("COALESCE(last_ts, first_ts, 0) >= ?")
            args.append(int(since))
        if as_of is not None:
            clauses.append("COALESCE(first_ts, 0) <= ?")
            args.append(int(as_of))
        if status is not None:
            clauses.append("status = ?")
            args.append(str(status))
        where = (" WHERE " + " AND ".join(clauses)) if clauses else ""
        args.append(int(limit))
        rows = self.conn.execute(
            "SELECT * FROM episode" + where
            + " ORDER BY last_ts DESC LIMIT ?", args).fetchall()
        return [self._episode_dict(r) for r in rows]

    def search_episodes(self, query: str, *, since: Optional[int] = None,
                       as_of: Optional[int] = None,
                       limit: int = 20) -> list[dict[str, Any]]:
        """Episodes whose title/entities/regions overlap the free-text query,
        best-match first. Powers topic→forecast discovery ("predict the Iran
        war") without an FTS index — the episode set is small."""
        terms = pipeline.tokenize(query)
        region_terms = {t.strip().casefold() for t in str(query).split()
                        if t.strip()}
        if not terms and not region_terms:
            return []
        candidates = self.recent_episodes(since=since, as_of=as_of, limit=500)
        scored: list[tuple[float, dict[str, Any]]] = []
        for ep in candidates:
            hay = pipeline.tokenize(ep["title"])
            for ent in ep["top_entities"]:
                hay |= pipeline.tokenize(ent)
            overlap = len(terms & hay)
            region_hit = any(str(r).casefold() in region_terms
                             for r in ep["regions"])
            score = overlap + (0.5 if region_hit else 0.0)
            if score > 0:
                scored.append((score, ep))
        scored.sort(key=lambda kv: (-kv[0], -(kv[1]["last_ts"] or 0)))
        return [ep for _, ep in scored[:limit]]

    def episode_story_ids(self, episode_id: str) -> list[str]:
        return [r["story_id"] for r in self.conn.execute(
            "SELECT story_id FROM episode_story WHERE episode_id = ?",
            (episode_id,))]

    @staticmethod
    def _episode_dict(row: Any) -> dict[str, Any]:
        return {
            "episode_id": row["episode_id"], "title": row["title"],
            "top_entities": _loads_list(row["top_entities"]),
            "regions": _loads_list(row["regions"]),
            "first_ts": row["first_ts"], "last_ts": row["last_ts"],
            "story_count": row["story_count"],
            "event_count": row["event_count"], "status": row["status"],
        }

    # -- events -----------------------------------------------------------
    def existing_event_keys(self, episode_id: str, *, since: int) -> set[tuple]:
        """Dedupe keys of the episode's recent events (see
        :meth:`EventCandidate.dedupe_key`)."""
        keys: set[tuple] = set()
        for row in self.conn.execute(
                "SELECT event_type, actor, target, observed_at FROM event "
                "WHERE episode_id = ? AND observed_at >= ?",
                (episode_id, int(since))):
            keys.add((episode_id, row["event_type"],
                      frozenset(pipeline.tokenize(row["actor"])),
                      frozenset(pipeline.tokenize(row["target"])),
                      int(row["observed_at"]) // 86400))
        return keys

    def insert_event(self, cand: EventCandidate, *, story_id: str,
                     episode_id: str, observed_at: int,
                     status: str = "reported") -> str:
        if status not in VALID_STATUS:
            status = "reported"
        event_id = f"ev_{uuid.uuid4().hex[:20]}"
        self.conn.execute(
            """
            INSERT INTO event (event_id, story_id, episode_id, event_type,
              actor, action, target, location, occurred_start, occurred_end,
              observed_at, status, attributes)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (event_id, story_id, episode_id, cand.event_type, cand.actor,
             cand.action, cand.target, cand.location, cand.occurred_start,
             cand.occurred_end, int(observed_at), status,
             _dumps(cand.attributes or None)))
        self.conn.commit()
        return event_id

    def add_evidence(self, event_id: str, article_id: str, *,
                     source_group: Optional[str] = None,
                     stance: str = "reports",
                     confidence: Optional[float] = None) -> None:
        if stance not in VALID_STANCE:
            stance = "reports"
        self.conn.execute(
            "INSERT OR IGNORE INTO event_evidence (event_id, article_id, "
            "source_group, stance, extraction_confidence) VALUES (?, ?, ?, ?, ?)",
            (event_id, article_id, source_group, stance, confidence))
        self.conn.commit()

    def events_for_episode(self, episode_id: str, *,
                           as_of: Optional[int] = None) -> list[dict[str, Any]]:
        sql = "SELECT * FROM event WHERE episode_id = ?"
        args: list[Any] = [episode_id]
        if as_of is not None:
            sql += " AND observed_at <= ?"
            args.append(int(as_of))
        sql += " ORDER BY observed_at ASC"
        return [self._event_dict(r) for r in self.conn.execute(sql, args)]

    def events_since(self, *, since: int, event_type: Optional[str] = None,
                     as_of: Optional[int] = None,
                     limit: int = 500) -> list[dict[str, Any]]:
        clauses = ["observed_at >= ?"]
        args: list[Any] = [int(since)]
        if event_type:
            clauses.append("event_type = ?")
            args.append(str(event_type))
        if as_of is not None:
            clauses.append("observed_at <= ?")
            args.append(int(as_of))
        args.append(int(limit))
        rows = self.conn.execute(
            "SELECT * FROM event WHERE " + " AND ".join(clauses)
            + " ORDER BY observed_at DESC LIMIT ?", args).fetchall()
        return [self._event_dict(r) for r in rows]

    def event_source_groups(self, event_id: str) -> int:
        """Distinct independent source groups backing an event (corroboration)."""
        row = self.conn.execute(
            "SELECT COUNT(DISTINCT source_group) FROM event_evidence "
            "WHERE event_id = ? AND source_group IS NOT NULL",
            (event_id,)).fetchone()
        return int(row[0]) if row else 0

    @staticmethod
    def _event_dict(row: Any) -> dict[str, Any]:
        attributes: dict[str, Any] = {}
        if row["attributes"]:
            try:
                loaded = json.loads(row["attributes"])
                if isinstance(loaded, dict):
                    attributes = loaded
            except (json.JSONDecodeError, ValueError):
                pass
        return {
            "event_id": row["event_id"], "story_id": row["story_id"],
            "episode_id": row["episode_id"], "event_type": row["event_type"],
            "actor": row["actor"], "action": row["action"],
            "target": row["target"], "location": row["location"],
            "occurred_start": row["occurred_start"],
            "occurred_end": row["occurred_end"],
            "observed_at": row["observed_at"], "status": row["status"],
            "attributes": attributes,
        }

    # -- relations --------------------------------------------------------
    def upsert_relation(self, src_event_id: str, dst_event_id: str, *,
                        relation_type: str, hypothesis: bool = False,
                        confidence: Optional[float] = None,
                        evidence: Optional[str] = None,
                        now: Optional[int] = None) -> None:
        now = int(now if now is not None else self._clock())
        self.conn.execute(
            """
            INSERT INTO event_relation (src_event_id, dst_event_id,
              relation_type, hypothesis, confidence, evidence, ts)
            VALUES (?, ?, ?, ?, ?, ?, ?)
            ON CONFLICT(src_event_id, dst_event_id, relation_type)
            DO UPDATE SET confidence=excluded.confidence,
              evidence=COALESCE(excluded.evidence, event_relation.evidence),
              ts=excluded.ts
            """,
            (src_event_id, dst_event_id, relation_type, 1 if hypothesis else 0,
             confidence, evidence, now))
        self.conn.commit()

    def relations_for(self, event_ids: Iterable[str]) -> list[dict[str, Any]]:
        ids = [str(e) for e in event_ids if e]
        if not ids:
            return []
        placeholders = ",".join("?" * len(ids))
        rows = self.conn.execute(
            f"SELECT * FROM event_relation WHERE src_event_id IN ({placeholders})"
            f" OR dst_event_id IN ({placeholders})", ids + ids).fetchall()
        return [{
            "src_event_id": r["src_event_id"], "dst_event_id": r["dst_event_id"],
            "relation_type": r["relation_type"],
            "hypothesis": bool(r["hypothesis"]), "confidence": r["confidence"],
            "evidence": r["evidence"], "ts": r["ts"],
        } for r in rows]

    def relation_exists(self, src_event_id: str, dst_event_id: str,
                        relation_type: str) -> bool:
        return self.conn.execute(
            "SELECT 1 FROM event_relation WHERE src_event_id = ? AND "
            "dst_event_id = ? AND relation_type = ?",
            (src_event_id, dst_event_id, relation_type)).fetchone() is not None

    # -- episode state ----------------------------------------------------
    def insert_episode_state(self, episode_id: str, snapshot: dict[str, Any], *,
                             ts: Optional[int] = None) -> None:
        ts = int(ts if ts is not None else self._clock())
        self.conn.execute(
            """
            INSERT OR REPLACE INTO episode_state (episode_id, ts, intensity,
              momentum, geographic_spread, actor_expansion,
              independent_corroboration, contradiction, stage, features)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (episode_id, ts, snapshot.get("intensity"),
             snapshot.get("momentum"), snapshot.get("geographic_spread"),
             snapshot.get("actor_expansion"),
             snapshot.get("independent_corroboration"),
             snapshot.get("contradiction"), snapshot.get("stage"),
             _dumps(snapshot.get("features"))))
        self.conn.commit()

    def latest_episode_state(self, episode_id: str, *,
                             as_of: Optional[int] = None
                             ) -> Optional[dict[str, Any]]:
        sql = "SELECT * FROM episode_state WHERE episode_id = ?"
        args: list[Any] = [episode_id]
        if as_of is not None:
            sql += " AND ts <= ?"
            args.append(int(as_of))
        sql += " ORDER BY ts DESC LIMIT 1"
        row = self.conn.execute(sql, args).fetchone()
        return self._state_dict(row) if row is not None else None

    def episode_states(self, episode_id: str, *, since: Optional[int] = None,
                       limit: int = 200) -> list[dict[str, Any]]:
        sql = "SELECT * FROM episode_state WHERE episode_id = ?"
        args: list[Any] = [episode_id]
        if since is not None:
            sql += " AND ts >= ?"
            args.append(int(since))
        sql += " ORDER BY ts ASC LIMIT ?"
        args.append(int(limit))
        return [self._state_dict(r) for r in self.conn.execute(sql, args)]

    def latest_episode_ts(self, episode_id: str) -> Optional[int]:
        row = self.conn.execute(
            "SELECT MAX(ts) FROM episode_state WHERE episode_id = ?",
            (episode_id,)).fetchone()
        return int(row[0]) if row and row[0] is not None else None

    @staticmethod
    def _state_dict(row: Any) -> dict[str, Any]:
        features: dict[str, Any] = {}
        if row["features"]:
            try:
                loaded = json.loads(row["features"])
                if isinstance(loaded, dict):
                    features = loaded
            except (json.JSONDecodeError, ValueError):
                pass
        return {
            "episode_id": row["episode_id"], "ts": row["ts"],
            "intensity": row["intensity"], "momentum": row["momentum"],
            "geographic_spread": row["geographic_spread"],
            "actor_expansion": row["actor_expansion"],
            "independent_corroboration": row["independent_corroboration"],
            "contradiction": row["contradiction"], "stage": row["stage"],
            "features": features,
        }


__all__ = ["Ledger"]
