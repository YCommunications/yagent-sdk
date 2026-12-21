# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast registry data access — over the store connection.

Create forecasts, append **immutable** revisions, record resolutions and scores,
and read them back. Same pattern as :class:`~y_news.events.ledger.Ledger`: holds
the core store and issues everything on ``store.conn``.
"""

from __future__ import annotations

import json
import time
import uuid
from typing import Any, Optional

from .schema import FORECAST_STATUS


def _dumps(value: Any) -> Optional[str]:
    if value is None:
        return None
    if isinstance(value, str):
        return value
    return json.dumps(value, ensure_ascii=False)


def _loads(value: Any, default: Any) -> Any:
    if value is None:
        return default
    if not isinstance(value, str):
        return value
    try:
        return json.loads(value)
    except (json.JSONDecodeError, ValueError):
        return default


class ForecastRegistry:
    """Reads/writes for the forecast/revision/resolution/score tables."""

    def __init__(self, store: Any, *, clock=time.time):
        self._store = store
        self._clock = clock

    @property
    def conn(self):
        return self._store.conn

    # -- forecasts --------------------------------------------------------
    def create_forecast(self, *, family: str, question: str,
                        outcomes: list[str], resolution_rule: dict[str, Any],
                        horizon_end: int, episode_id: Optional[str] = None,
                        dedupe_key: Optional[str] = None,
                        created_at: Optional[int] = None,
                        forecast_id: Optional[str] = None) -> Optional[str]:
        """Register one operationalized question; return its id, or None when a
        forecast with the same ``dedupe_key`` is already open (idempotent
        generation — one live question per (episode, family, subject))."""
        now = int(created_at if created_at is not None else self._clock())
        fid = forecast_id or f"fc_{uuid.uuid4().hex[:20]}"
        try:
            self.conn.execute(
                """
                INSERT INTO forecast (forecast_id, episode_id, family, question,
                  outcomes, resolution_rule, dedupe_key, created_at,
                  horizon_end, status)
                VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, 'open')
                """,
                (fid, episode_id, family, question, _dumps(outcomes),
                 _dumps(resolution_rule), dedupe_key, now, int(horizon_end)))
            self.conn.commit()
            return fid
        except Exception:
            # UNIQUE(dedupe_key) violation → a live question already exists.
            self.conn.rollback()
            return None

    def get_forecast(self, forecast_id: str) -> Optional[dict[str, Any]]:
        row = self.conn.execute(
            "SELECT * FROM forecast WHERE forecast_id = ?",
            (forecast_id,)).fetchone()
        return self._forecast_dict(row) if row is not None else None

    def open_forecasts(self, *, as_of: Optional[int] = None,
                       limit: int = 500) -> list[dict[str, Any]]:
        sql = "SELECT * FROM forecast WHERE status = 'open'"
        args: list[Any] = []
        if as_of is not None:
            sql += " AND created_at <= ?"
            args.append(int(as_of))
        sql += " ORDER BY created_at ASC LIMIT ?"
        args.append(int(limit))
        return [self._forecast_dict(r) for r in self.conn.execute(sql, args)]

    def list_forecasts(self, *, episode_id: Optional[str] = None,
                      status: Optional[str] = None,
                      family: Optional[str] = None,
                      limit: int = 100) -> list[dict[str, Any]]:
        clauses: list[str] = []
        args: list[Any] = []
        for col, val in (("episode_id", episode_id), ("status", status),
                         ("family", family)):
            if val is not None:
                clauses.append(f"{col} = ?")
                args.append(str(val))
        where = (" WHERE " + " AND ".join(clauses)) if clauses else ""
        args.append(int(limit))
        rows = self.conn.execute(
            "SELECT * FROM forecast" + where
            + " ORDER BY created_at DESC LIMIT ?", args).fetchall()
        return [self._forecast_dict(r) for r in rows]

    def dedupe_key_open(self, dedupe_key: str) -> bool:
        return self.conn.execute(
            "SELECT 1 FROM forecast WHERE dedupe_key = ? AND status = 'open'",
            (dedupe_key,)).fetchone() is not None

    def set_status(self, forecast_id: str, status: str) -> None:
        if status not in FORECAST_STATUS:
            raise ValueError(f"unknown forecast status {status!r}")
        self.conn.execute(
            "UPDATE forecast SET status = ? WHERE forecast_id = ?",
            (status, forecast_id))
        self.conn.commit()

    @staticmethod
    def _forecast_dict(row: Any) -> dict[str, Any]:
        return {
            "forecast_id": row["forecast_id"], "episode_id": row["episode_id"],
            "family": row["family"], "question": row["question"],
            "outcomes": _loads(row["outcomes"], ["yes", "no"]),
            "resolution_rule": _loads(row["resolution_rule"], {}),
            "dedupe_key": row["dedupe_key"], "created_at": row["created_at"],
            "horizon_end": row["horizon_end"], "status": row["status"],
        }

    # -- revisions (immutable) --------------------------------------------
    def append_revision(self, forecast_id: str, *, as_of: int,
                        probabilities_raw: dict[str, float],
                        probabilities_calibrated: Optional[dict[str, float]] = None,
                        component_forecasts: Optional[dict[str, Any]] = None,
                        evidence_ids: Optional[list[str]] = None,
                        drivers: Optional[dict[str, Any]] = None) -> bool:
        """Append one immutable revision. Never overwrites a prediction: a
        second call at the same ``as_of`` is ignored (INSERT OR IGNORE)."""
        cur = self.conn.execute(
            """
            INSERT OR IGNORE INTO forecast_revision (forecast_id, as_of,
              probabilities_raw, probabilities_calibrated, component_forecasts,
              evidence_ids, drivers)
            VALUES (?, ?, ?, ?, ?, ?, ?)
            """,
            (forecast_id, int(as_of), _dumps(probabilities_raw),
             _dumps(probabilities_calibrated), _dumps(component_forecasts),
             _dumps(evidence_ids), _dumps(drivers)))
        self.conn.commit()
        return cur.rowcount > 0

    def revisions(self, forecast_id: str, *,
                  as_of: Optional[int] = None) -> list[dict[str, Any]]:
        sql = "SELECT * FROM forecast_revision WHERE forecast_id = ?"
        args: list[Any] = [forecast_id]
        if as_of is not None:
            sql += " AND as_of <= ?"
            args.append(int(as_of))
        sql += " ORDER BY as_of ASC"
        return [self._revision_dict(r) for r in self.conn.execute(sql, args)]

    def latest_revision(self, forecast_id: str, *,
                        as_of: Optional[int] = None
                        ) -> Optional[dict[str, Any]]:
        revs = self.revisions(forecast_id, as_of=as_of)
        return revs[-1] if revs else None

    def latest_revision_ts(self, forecast_id: str) -> Optional[int]:
        row = self.conn.execute(
            "SELECT MAX(as_of) FROM forecast_revision WHERE forecast_id = ?",
            (forecast_id,)).fetchone()
        return int(row[0]) if row and row[0] is not None else None

    @staticmethod
    def _revision_dict(row: Any) -> dict[str, Any]:
        return {
            "forecast_id": row["forecast_id"], "as_of": row["as_of"],
            "probabilities_raw": _loads(row["probabilities_raw"], {}),
            "probabilities_calibrated": _loads(
                row["probabilities_calibrated"], None),
            "component_forecasts": _loads(row["component_forecasts"], {}),
            "evidence_ids": _loads(row["evidence_ids"], []),
            "drivers": _loads(row["drivers"], {}),
        }

    # -- resolutions + scores ---------------------------------------------
    def record_resolution(self, forecast_id: str, *, outcome: str,
                         resolved_at: int,
                         evidence_ids: Optional[list[str]] = None) -> None:
        self.conn.execute(
            "INSERT OR REPLACE INTO forecast_resolution (forecast_id, "
            "resolved_at, outcome, evidence_ids) VALUES (?, ?, ?, ?)",
            (forecast_id, int(resolved_at), str(outcome), _dumps(evidence_ids)))
        self.conn.commit()

    def get_resolution(self, forecast_id: str) -> Optional[dict[str, Any]]:
        row = self.conn.execute(
            "SELECT * FROM forecast_resolution WHERE forecast_id = ?",
            (forecast_id,)).fetchone()
        if row is None:
            return None
        return {"forecast_id": row["forecast_id"],
                "resolved_at": row["resolved_at"], "outcome": row["outcome"],
                "evidence_ids": _loads(row["evidence_ids"], [])}

    def record_score(self, forecast_id: str, *, revision_as_of: int,
                    brier: Optional[float], log_loss: Optional[float],
                    lead_time: Optional[int]) -> None:
        self.conn.execute(
            "INSERT OR REPLACE INTO forecast_score (forecast_id, "
            "revision_as_of, brier, log_loss, lead_time) VALUES (?, ?, ?, ?, ?)",
            (forecast_id, int(revision_as_of), brier, log_loss, lead_time))
        self.conn.commit()

    def scores(self, *, since: Optional[int] = None,
               limit: int = 2000) -> list[dict[str, Any]]:
        sql = ("SELECT s.*, f.family, f.horizon_end FROM forecast_score s "
               "JOIN forecast f ON f.forecast_id = s.forecast_id")
        args: list[Any] = []
        if since is not None:
            sql += " WHERE s.revision_as_of >= ?"
            args.append(int(since))
        sql += " ORDER BY s.revision_as_of DESC LIMIT ?"
        args.append(int(limit))
        return [{
            "forecast_id": r["forecast_id"], "revision_as_of": r["revision_as_of"],
            "brier": r["brier"], "log_loss": r["log_loss"],
            "lead_time": r["lead_time"], "family": r["family"],
            "horizon_end": r["horizon_end"],
        } for r in self.conn.execute(sql, args)]

    def resolved_forecasts(self, *, family: Optional[str] = None,
                          limit: int = 2000) -> list[dict[str, Any]]:
        """Resolved forecasts joined to their resolution — the backtest corpus."""
        sql = ("SELECT f.*, r.outcome AS resolved_outcome, "
               "r.resolved_at AS resolved_at FROM forecast f "
               "JOIN forecast_resolution r ON r.forecast_id = f.forecast_id")
        args: list[Any] = []
        if family is not None:
            sql += " WHERE f.family = ?"
            args.append(str(family))
        sql += " ORDER BY r.resolved_at DESC LIMIT ?"
        args.append(int(limit))
        out: list[dict[str, Any]] = []
        for r in self.conn.execute(sql, args):
            d = self._forecast_dict(r)
            d["resolved_outcome"] = r["resolved_outcome"]
            d["resolved_at"] = r["resolved_at"]
            out.append(d)
        return out

    def stats(self) -> dict[str, int]:
        counts = {row[0]: row[1] for row in self.conn.execute(
            "SELECT status, COUNT(*) FROM forecast GROUP BY status")}
        return {
            "open": int(counts.get("open", 0)),
            "resolved": int(counts.get("resolved", 0)),
            "expired": int(counts.get("expired", 0)),
            "ambiguous": int(counts.get("ambiguous", 0)),
            "revisions": int(self.conn.execute(
                "SELECT COUNT(*) FROM forecast_revision").fetchone()[0]),
        }


__all__ = ["ForecastRegistry"]
