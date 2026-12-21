# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Persistent forecast log.

Each successful `predict` writes a row; `score` reads back rows whose
horizon has elapsed, fetches the actual close from market_mcp, and
records hit / interval-coverage. This is what lets the demo show
"the system being checked against reality" — without it, every
forecast is a point estimate the Analyst has to take on faith.

Storage path follows the alerts_native convention so the Vault keeps
its persistent state in one place:

* macOS: ~/Library/Application Support/com.ycomm.y-agent-receptacle/forecast_log.db
* Linux: $XDG_DATA_HOME/y-agent-receptacle/forecast_log.db
         or ~/.local/share/y-agent-receptacle/forecast_log.db
* Windows: %ProgramData%/Y-agent/y-agent-receptacle/forecast_log.db, in the installed
         Vault's data folder, or under %LOCALAPPDATA% when there is none

Override with FORECAST_MCP_DB_PATH.

The schema is intentionally narrow — one row per prediction, scored
columns nullable until the horizon elapses. We do not store drivers
or warnings; the goal is calibration, not audit.
"""

from __future__ import annotations

import asyncio
import dataclasses
import datetime as dt
import logging
import os
import sqlite3
import sys
from pathlib import Path
from typing import Any, Iterable

log = logging.getLogger("forecast_mcp.storage")


def _windows_data_dir() -> Path:
    """Where the receptacle keeps alerts.db: the installed Vault's folder under
    %ProgramData%, or the receptacle's per-user default when there is none."""
    sub = Path("Y-agent") / "y-agent-receptacle"
    program_data = os.environ.get("ProgramData")
    if program_data and (Path(program_data) / sub).is_dir():
        return Path(program_data) / sub
    local = os.environ.get("LOCALAPPDATA")
    return (Path(local) if local else Path.home() / "AppData" / "Local") / sub


def default_db_path() -> Path:
    env = os.environ.get("FORECAST_MCP_DB_PATH")
    if env:
        return Path(env).expanduser()
    if sys.platform == "win32":
        return _windows_data_dir() / "forecast_log.db"
    home = Path.home()
    if sys.platform == "darwin":
        return home / "Library/Application Support/com.ycomm.y-agent-receptacle/forecast_log.db"
    xdg = os.environ.get("XDG_DATA_HOME")
    base = Path(xdg) if xdg else home / ".local/share"
    return base / "y-agent-receptacle/forecast_log.db"


_SCHEMA = """
CREATE TABLE IF NOT EXISTS forecasts (
    id              INTEGER PRIMARY KEY AUTOINCREMENT,
    symbol          TEXT NOT NULL,
    horizon         TEXT NOT NULL,
    horizon_seconds INTEGER NOT NULL,
    as_of_unix      INTEGER NOT NULL,
    last_close      REAL NOT NULL,
    point           REAL NOT NULL,
    p10             REAL NOT NULL,
    p90             REAL NOT NULL,
    direction       TEXT NOT NULL,
    confidence      REAL NOT NULL,
    model           TEXT NOT NULL,
    -- Filled in by score() once the horizon has elapsed.
    actual_close      REAL,
    actual_pct        REAL,
    inside_band       INTEGER,   -- 0/1
    correct_direction INTEGER,   -- 0/1
    scored_at_unix    INTEGER
);

CREATE INDEX IF NOT EXISTS ix_forecasts_symbol_horizon
    ON forecasts(symbol, horizon, as_of_unix);

CREATE INDEX IF NOT EXISTS ix_forecasts_unscored
    ON forecasts(scored_at_unix, as_of_unix);
"""


@dataclasses.dataclass(frozen=True)
class ForecastRow:
    id: int
    symbol: str
    horizon: str
    horizon_seconds: int
    as_of_unix: int
    last_close: float
    point: float
    p10: float
    p90: float
    direction: str
    confidence: float
    model: str
    actual_close: float | None
    actual_pct: float | None
    inside_band: int | None
    correct_direction: int | None
    scored_at_unix: int | None


def _row(c: sqlite3.Row) -> ForecastRow:
    return ForecastRow(
        id=int(c["id"]),
        symbol=str(c["symbol"]),
        horizon=str(c["horizon"]),
        horizon_seconds=int(c["horizon_seconds"]),
        as_of_unix=int(c["as_of_unix"]),
        last_close=float(c["last_close"]),
        point=float(c["point"]),
        p10=float(c["p10"]),
        p90=float(c["p90"]),
        direction=str(c["direction"]),
        confidence=float(c["confidence"]),
        model=str(c["model"]),
        actual_close=None if c["actual_close"] is None else float(c["actual_close"]),
        actual_pct=None if c["actual_pct"] is None else float(c["actual_pct"]),
        inside_band=None if c["inside_band"] is None else int(c["inside_band"]),
        correct_direction=None if c["correct_direction"] is None else int(c["correct_direction"]),
        scored_at_unix=None if c["scored_at_unix"] is None else int(c["scored_at_unix"]),
    )


class ForecastLog:
    """Thin async wrapper over a per-process sqlite3 connection.

    SQLite is fine here: writes are single-row inserts at predict cadence
    (one per second at most) and reads are bounded by `score`. We funnel
    all DB I/O through asyncio.to_thread so the event loop stays free.

    Audit H22: ``check_same_thread=False`` lets concurrent ``to_thread``
    workers touch the same ``sqlite3.Connection``, but the Python binding
    is NOT safe for concurrent ``execute()`` on a single connection — two
    parallel statements can corrupt the cursor or interleave with a
    commit. Every ``_do`` is now wrapped in ``async with self._mu`` so DB
    I/O is serialised at the asyncio layer; the underlying ``to_thread``
    can still hop threads, but only one statement runs at a time per
    connection. ``self._mu`` also continues to guard open/close.
    """

    def __init__(self, path: Path | None = None) -> None:
        self._path = Path(path) if path is not None else default_db_path()
        self._conn: sqlite3.Connection | None = None
        self._mu = asyncio.Lock()

    @property
    def path(self) -> Path:
        return self._path

    async def open(self) -> None:
        async with self._mu:
            if self._conn is not None:
                return
            self._path.parent.mkdir(parents=True, exist_ok=True)
            self._conn = await asyncio.to_thread(self._open_sync)

    def _open_sync(self) -> sqlite3.Connection:
        c = sqlite3.connect(str(self._path), check_same_thread=False, timeout=5.0)
        c.row_factory = sqlite3.Row
        c.execute("PRAGMA journal_mode=WAL")
        c.execute("PRAGMA synchronous=NORMAL")
        c.executescript(_SCHEMA)
        c.commit()
        return c

    async def close(self) -> None:
        async with self._mu:
            if self._conn is None:
                return
            c, self._conn = self._conn, None
            await asyncio.to_thread(c.close)

    async def append(
        self,
        *,
        symbol: str,
        horizon: str,
        horizon_seconds: int,
        as_of_unix: int,
        last_close: float,
        point: float,
        p10: float,
        p90: float,
        direction: str,
        confidence: float,
        model: str,
    ) -> int:
        await self.open()
        assert self._conn is not None
        c = self._conn
        def _do() -> int:
            cur = c.execute(
                "INSERT INTO forecasts ("
                " symbol, horizon, horizon_seconds, as_of_unix, last_close,"
                " point, p10, p90, direction, confidence, model"
                ") VALUES (?,?,?,?,?,?,?,?,?,?,?)",
                (symbol, horizon, horizon_seconds, as_of_unix, last_close,
                 point, p10, p90, direction, confidence, model),
            )
            c.commit()
            return int(cur.lastrowid or 0)
        async with self._mu:
            return await asyncio.to_thread(_do)

    async def update_actual(
        self,
        row_id: int,
        *,
        actual_close: float,
        actual_pct: float,
        inside_band: bool,
        correct_direction: bool,
        scored_at_unix: int,
    ) -> None:
        await self.open()
        assert self._conn is not None
        c = self._conn
        def _do() -> None:
            c.execute(
                "UPDATE forecasts SET actual_close=?, actual_pct=?,"
                " inside_band=?, correct_direction=?, scored_at_unix=? WHERE id=?",
                (actual_close, actual_pct,
                 1 if inside_band else 0,
                 1 if correct_direction else 0,
                 scored_at_unix, row_id),
            )
            c.commit()
        async with self._mu:
            await asyncio.to_thread(_do)

    async def pending_scoring(
        self, *, now_unix: int, symbol: str | None = None
    ) -> list[ForecastRow]:
        """Rows whose horizon has elapsed but actuals aren't yet recorded."""
        await self.open()
        assert self._conn is not None
        c = self._conn
        sql = (
            "SELECT * FROM forecasts WHERE scored_at_unix IS NULL"
            "  AND (as_of_unix + horizon_seconds) <= ?"
        )
        params: list[Any] = [now_unix]
        if symbol:
            sql += " AND symbol = ?"
            params.append(symbol)
        sql += " ORDER BY as_of_unix ASC LIMIT 200"
        def _do() -> list[ForecastRow]:
            cur = c.execute(sql, tuple(params))
            return [_row(r) for r in cur.fetchall()]
        async with self._mu:
            return await asyncio.to_thread(_do)

    async def recent(
        self,
        *,
        symbol: str,
        since_unix: int,
        horizon: str | None = None,
    ) -> list[ForecastRow]:
        await self.open()
        assert self._conn is not None
        c = self._conn
        sql = (
            "SELECT * FROM forecasts WHERE symbol=? AND as_of_unix >= ?"
        )
        params: list[Any] = [symbol, since_unix]
        if horizon:
            sql += " AND horizon=?"
            params.append(horizon)
        sql += " ORDER BY as_of_unix DESC LIMIT 500"
        def _do() -> list[ForecastRow]:
            cur = c.execute(sql, tuple(params))
            return [_row(r) for r in cur.fetchall()]
        async with self._mu:
            return await asyncio.to_thread(_do)

    async def last_for(
        self, *, symbol: str, horizon: str | None = None
    ) -> ForecastRow | None:
        await self.open()
        assert self._conn is not None
        c = self._conn
        sql = "SELECT * FROM forecasts WHERE symbol=?"
        params: list[Any] = [symbol]
        if horizon:
            sql += " AND horizon=?"
            params.append(horizon)
        sql += " ORDER BY as_of_unix DESC LIMIT 1"
        def _do() -> ForecastRow | None:
            r = c.execute(sql, tuple(params)).fetchone()
            return _row(r) if r is not None else None
        async with self._mu:
            return await asyncio.to_thread(_do)


def evaluate(
    *,
    point: float,
    p10: float,
    p90: float,
    direction: str,
    last_close: float,
    actual_close: float,
) -> tuple[float, bool, bool]:
    """Shared helper so score() and backtest agree on what 'correct' means."""
    pct = (actual_close - last_close) / max(abs(last_close), 1e-9) * 100.0
    inside = (min(p10, p90) <= actual_close <= max(p10, p90))
    if direction == "up":
        correct = actual_close > last_close * 1.001
    elif direction == "down":
        correct = actual_close < last_close * 0.999
    else:  # flat
        correct = abs(pct) < 1.0
    return pct, inside, correct


def iso_to_unix(iso: str) -> int:
    t = dt.datetime.fromisoformat(iso.replace("Z", "+00:00"))
    return int(t.replace(tzinfo=dt.timezone.utc).timestamp())


def score_lookback_unix(
    now_unix: int,
    hours: int,
    horizon: str | None,
    horizon_seconds: dict[str, int],
) -> int:
    """Floor `as_of_unix` for the scorecard's `recent()` query.

    A forecast only becomes scorable once its horizon elapses, so the
    floor must reach back an extra horizon's worth beyond the reporting
    window. Otherwise a 24h-horizon forecast ages out of a 24h window at
    the exact instant it becomes scorable, and the scorecard reads empty
    forever even though every `predict` logged a row. When mixing
    horizons (`horizon is None`) we pad by the widest so neither horizon
    is clipped.
    """
    pad = horizon_seconds[horizon] if horizon else max(horizon_seconds.values())
    return now_unix - int(hours) * 3600 - pad
