# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Event-ledger tables + the launch taxonomy.

The module owns its own migration: ``migrate`` runs the
``CREATE TABLE IF NOT EXISTS`` script against the store's connection when
``modules.events`` is first enabled. Core ``store.py`` never creates these.
"""

from __future__ import annotations

import sqlite3

# --- launch taxonomy --------------------------------------------------------
#
# Deliberately TINY: a 7B-class local model cannot pick among 300
# CAMEO codes reliably, so this is ~15 coarse leaf types under five families.
# "Coarse-but-right beats fine-but-noisy" — the taxonomy can split later once
# the model proves reliable. ``OTHER`` is the always-valid catch-all so a real
# event is never dropped just because it does not fit a leaf.
EVENT_TYPES: frozenset[str] = frozenset({
    "CONFLICT.STRIKE", "CONFLICT.CLASH", "CONFLICT.ADVANCE",
    "CONFLICT.CASUALTIES",
    "DIPLOMACY.TALKS", "DIPLOMACY.AGREEMENT", "DIPLOMACY.STATEMENT",
    "POLICY.SANCTION", "POLICY.ELECTION", "POLICY.LEGAL",
    "DISASTER.NATURAL", "DISASTER.ACCIDENT",
    "ECONOMIC.MARKET", "ECONOMIC.ENERGY",
    "OTHER",
})

# Escalation ladder: a coarse severity rank per leaf type so the deterministic
# relation builder can call one event an ``escalates`` of an earlier one in the
# same episode (a strike after talks), or a ``de_escalates`` (talks after a
# strike). Higher = more severe. Unlisted types default to 1.
EVENT_SEVERITY: dict[str, int] = {
    "CONFLICT.CASUALTIES": 4, "CONFLICT.STRIKE": 4, "CONFLICT.ADVANCE": 3,
    "CONFLICT.CLASH": 3, "DISASTER.NATURAL": 3, "DISASTER.ACCIDENT": 2,
    "POLICY.SANCTION": 2, "ECONOMIC.ENERGY": 2, "ECONOMIC.MARKET": 2,
    "POLICY.LEGAL": 1, "POLICY.ELECTION": 1, "DIPLOMACY.STATEMENT": 1,
    "DIPLOMACY.TALKS": 0, "DIPLOMACY.AGREEMENT": 0, "OTHER": 1,
}

VALID_STATUS = ("reported", "confirmed", "disputed", "retracted")
VALID_STANCE = ("reports", "confirms", "disputes", "retracts")
VALID_RELATION = (
    "part_of_episode", "precedes", "responds_to", "escalates",
    "de_escalates", "contradicts", "influence_hypothesis",
)
EPISODE_STAGES = ("quiet", "building", "escalating", "peaking", "declining")


_SCHEMA = """
CREATE TABLE IF NOT EXISTS event (      -- atomic extracted fact
  event_id       TEXT PRIMARY KEY,
  story_id       TEXT,
  episode_id     TEXT,
  event_type     TEXT NOT NULL,
  actor          TEXT,
  action         TEXT,
  target         TEXT,
  location       TEXT,
  occurred_start INTEGER,
  occurred_end   INTEGER,
  observed_at    INTEGER NOT NULL,      -- our monotonic clock (leakage guard)
  status         TEXT NOT NULL DEFAULT 'reported',
  attributes     TEXT                   -- JSON, type-specific extras
);
CREATE INDEX IF NOT EXISTS ix_event_episode  ON event(episode_id);
CREATE INDEX IF NOT EXISTS ix_event_story    ON event(story_id);
CREATE INDEX IF NOT EXISTS ix_event_observed ON event(observed_at);
CREATE INDEX IF NOT EXISTS ix_event_type     ON event(event_type);

CREATE TABLE IF NOT EXISTS event_evidence (  -- event ←→ article (n:m)
  event_id              TEXT NOT NULL,
  article_id            TEXT NOT NULL,
  source_group          TEXT,
  stance                TEXT NOT NULL DEFAULT 'reports',
  extraction_confidence REAL,
  PRIMARY KEY (event_id, article_id)
);

CREATE TABLE IF NOT EXISTS event_relation (  -- typed DIRECTED graph
  src_event_id  TEXT NOT NULL,
  dst_event_id  TEXT NOT NULL,
  relation_type TEXT NOT NULL,
  hypothesis    INTEGER NOT NULL DEFAULT 0,  -- 1 = LLM guess, never causation
  confidence    REAL,
  evidence      TEXT,
  ts            INTEGER NOT NULL,
  PRIMARY KEY (src_event_id, dst_event_id, relation_type)
);
CREATE INDEX IF NOT EXISTS ix_relation_src ON event_relation(src_event_id);
CREATE INDEX IF NOT EXISTS ix_relation_dst ON event_relation(dst_event_id);

CREATE TABLE IF NOT EXISTS episode (    -- long-running process cluster
  episode_id   TEXT PRIMARY KEY,
  title        TEXT,
  top_entities TEXT,                    -- JSON list
  regions      TEXT,                    -- JSON list of ISO codes
  first_ts     INTEGER,
  last_ts      INTEGER,
  story_count  INTEGER NOT NULL DEFAULT 0,
  event_count  INTEGER NOT NULL DEFAULT 0,
  status       TEXT NOT NULL DEFAULT 'active'  -- active|dormant
);
CREATE INDEX IF NOT EXISTS ix_episode_last ON episode(last_ts);

CREATE TABLE IF NOT EXISTS episode_story (  -- episode ←→ story membership
  episode_id TEXT NOT NULL,
  story_id   TEXT NOT NULL,
  added_at   INTEGER,
  PRIMARY KEY (episode_id, story_id)
);
CREATE INDEX IF NOT EXISTS ix_episode_story_story ON episode_story(story_id);

CREATE TABLE IF NOT EXISTS episode_state (  -- periodic deterministic snapshot
  episode_id                TEXT NOT NULL,
  ts                        INTEGER NOT NULL,
  intensity                 REAL,      -- events in the recent window
  momentum                  REAL,      -- recent vs prior window ratio − 1
  geographic_spread         INTEGER,   -- distinct regions
  actor_expansion           INTEGER,   -- distinct actors
  independent_corroboration INTEGER,   -- max source groups on any event
  contradiction             INTEGER,   -- disputed/retracted/contradicts count
  stage                     TEXT,      -- quiet|building|escalating|peaking|declining
  features                  TEXT,      -- JSON extras (per-type counts, etc.)
  PRIMARY KEY (episode_id, ts)
);
CREATE INDEX IF NOT EXISTS ix_episode_state_ts ON episode_state(episode_id, ts);
"""


def migrate(conn: sqlite3.Connection) -> None:
    """Create the ledger tables if absent (idempotent). Runs once when the
    module is enabled; new reader connections then see the tables in the DB."""
    conn.executescript(_SCHEMA)
    conn.commit()


__all__ = [
    "EPISODE_STAGES", "EVENT_SEVERITY", "EVENT_TYPES", "VALID_RELATION",
    "VALID_STANCE", "VALID_STATUS", "migrate",
]
