# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast registry tables.

The governing rule for the whole module: **never create a forecast unless
y-news knows exactly how and when it will be resolved.** So a forecast is a
*row*, not a sentence — an operationalized question with a closed outcome set, a
horizon, and a stored ``resolution_rule`` predicate the resolver settles
automatically from arriving ledger rows.

Owns its own migration; ``modules.forecast`` implies
``modules.events`` (the registry reads the ledger).
"""

from __future__ import annotations

import sqlite3

# The six auto-resolvable families. Free-text questions are NOT
# allowed — only families the resolver can settle deterministically.
FAMILIES = (
    "confirmation",   # independent confirmation of a developing story within N h
    "escalation",     # severity escalation (warning→critical) within 24 h / 7 d
    "actor_action",   # a specified actor performs a specified event class by T
    "new_actor",      # a new actor/region enters the episode within N days
    "volume",         # event volume for a topic/region exceeds its threshold
    "duration",       # episode still active after N days
)

FORECAST_STATUS = ("open", "resolved", "expired", "ambiguous")

_SCHEMA = """
CREATE TABLE IF NOT EXISTS forecast (   -- one operationalized question
  forecast_id     TEXT PRIMARY KEY,
  episode_id      TEXT,
  family          TEXT NOT NULL,
  question        TEXT NOT NULL,
  outcomes        TEXT NOT NULL,        -- JSON closed set, e.g. ["yes","no"]
  resolution_rule TEXT NOT NULL,        -- JSON predicate over future ledger rows
  dedupe_key      TEXT,                 -- (episode, family, subject) uniqueness
  created_at      INTEGER NOT NULL,
  horizon_end     INTEGER NOT NULL,
  status          TEXT NOT NULL DEFAULT 'open'
);
CREATE INDEX IF NOT EXISTS ix_forecast_status  ON forecast(status);
CREATE INDEX IF NOT EXISTS ix_forecast_episode ON forecast(episode_id);
CREATE INDEX IF NOT EXISTS ix_forecast_horizon ON forecast(horizon_end);
CREATE UNIQUE INDEX IF NOT EXISTS ux_forecast_dedupe
  ON forecast(dedupe_key) WHERE dedupe_key IS NOT NULL;

CREATE TABLE IF NOT EXISTS forecast_revision (  -- IMMUTABLE, append-only
  forecast_id             TEXT NOT NULL,
  as_of                   INTEGER NOT NULL,
  probabilities_raw       TEXT NOT NULL,   -- JSON {outcome: p}
  probabilities_calibrated TEXT,           -- JSON {outcome: p} after pooling
  component_forecasts     TEXT,            -- JSON {name: {outcome: p}}
  evidence_ids            TEXT,            -- JSON list of event ids seen
  drivers                 TEXT,            -- JSON {for:[], against:[], unknowns:[]}
  PRIMARY KEY (forecast_id, as_of)
);

CREATE TABLE IF NOT EXISTS forecast_resolution (  -- outcome + resolving evidence
  forecast_id  TEXT PRIMARY KEY,
  resolved_at  INTEGER NOT NULL,
  outcome      TEXT NOT NULL,           -- one of the forecast's outcomes
  evidence_ids TEXT                     -- JSON list of the ledger rows that settled it
);

CREATE TABLE IF NOT EXISTS forecast_score (  -- per-revision skill
  forecast_id     TEXT NOT NULL,
  revision_as_of  INTEGER NOT NULL,
  brier           REAL,
  log_loss        REAL,
  lead_time       INTEGER,              -- horizon_end − revision.as_of
  PRIMARY KEY (forecast_id, revision_as_of)
);
"""


def migrate(conn: sqlite3.Connection) -> None:
    """Create the forecast tables if absent (idempotent)."""
    conn.executescript(_SCHEMA)
    conn.commit()


__all__ = ["FAMILIES", "FORECAST_STATUS", "migrate"]
