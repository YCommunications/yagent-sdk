# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Backtest the configured backend over its own history.

A forecast is only useful if its confidence is honest. This module is
what makes that true. It produces real
(confidence_raw, was-the-call-right?) pairs by walking the lookback
window — at each step t we predict from history[:t] and compare to
history[t + horizon_steps]. The output, written to
`backtest_residuals.json`, is what `calibration.py` reads to map raw
confidence to historical hit-rate.

We deliberately keep the scoring identical to the live `score()` path
(`storage.evaluate`) so a 0.42 confidence on the demo means the same
thing as a 0.42 in the JSON.

Refresh cadence is "on demand". We run a one-off pass at server start
when the residuals file is missing or older than
FORECAST_BACKTEST_REFRESH_HOURS (default 24). That's cheap because each
symbol/horizon pass is ~hundreds of point-predictions on the naive
backend; Prophet is heavier so the refresh runs in a thread and the
server happily uses stale residuals until it lands.
"""

from __future__ import annotations

import datetime as dt
import json
import logging
import math
import os
import statistics
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable

from .backends import Backend, HistoryBar, RawForecast
from .storage import evaluate

log = logging.getLogger("forecast_mcp.backtest")


_DEFAULT_BUCKETS: tuple[tuple[float, float], ...] = (
    (0.00, 0.20),
    (0.20, 0.40),
    (0.40, 0.60),
    (0.60, 0.85),
)


@dataclass(frozen=True)
class _Sample:
    confidence_raw: float
    correct: bool
    inside_band: bool


def _bar_seconds(history: list[HistoryBar]) -> int:
    if len(history) < 2:
        return 3600
    return max(60, history[-1].ts_seconds - history[-2].ts_seconds)


def backtest_history(
    backend: Backend,
    history: list[HistoryBar],
    horizon_seconds: int,
    *,
    min_train_bars: int = 24,
    stride: int = 1,
    cap_samples: int = 200,
) -> list[_Sample]:
    """Slide through `history`, calling `backend.predict` repeatedly.

    Yields one sample per training-window-tail position where we have
    enough future bars to score the call. We cap the total to keep the
    nightly refresh bounded on Prophet, where each call is ~500 ms.
    """
    bar_s = _bar_seconds(history)
    horizon_steps = max(1, int(round(horizon_seconds / bar_s)))
    if len(history) < min_train_bars + horizon_steps + 1:
        return []

    samples: list[_Sample] = []
    # Step through the trailing portion so we test the regime closest to
    # what live `predict` will see.
    positions = list(range(min_train_bars, len(history) - horizon_steps, stride))
    if len(positions) > cap_samples:
        # Down-sample evenly — preserves coverage without quadratic cost.
        step = len(positions) / cap_samples
        positions = [positions[int(i * step)] for i in range(cap_samples)]

    for t in positions:
        train = history[:t]
        future_close = history[t + horizon_steps - 1].close
        last_close = train[-1].close
        try:
            raw: RawForecast = backend.predict(train, horizon_seconds)
        except Exception as e:
            log.debug("backtest: backend refused at t=%d: %s", t, e)
            continue
        _pct, inside, correct = evaluate(
            point=raw.point, p10=raw.p10, p90=raw.p90,
            direction=raw.direction,
            last_close=last_close, actual_close=future_close,
        )
        samples.append(_Sample(
            confidence_raw=float(raw.confidence_raw),
            correct=bool(correct),
            inside_band=bool(inside),
        ))
    return samples


def bucket_samples(
    samples: Iterable[_Sample],
    buckets: tuple[tuple[float, float], ...] = _DEFAULT_BUCKETS,
) -> list[dict[str, float]]:
    """Group samples into confidence buckets and report hit / coverage.

    Buckets are half-open [lo, hi); a sample with raw==0.0 lands in the
    first bucket, raw==0.85 in the last.
    """
    bins: list[list[_Sample]] = [[] for _ in buckets]
    for s in samples:
        for i, (lo, hi) in enumerate(buckets):
            if lo <= s.confidence_raw < hi or (i == len(buckets) - 1 and s.confidence_raw >= lo):
                bins[i].append(s)
                break

    out: list[dict[str, float]] = []
    for (lo, hi), group in zip(buckets, bins):
        n = len(group)
        if n == 0:
            out.append({"lo": lo, "hi": hi, "n": 0, "hit_rate": 0.0,
                        "interval_coverage": 0.0})
            continue
        hit = sum(1 for s in group if s.correct) / n
        cov = sum(1 for s in group if s.inside_band) / n
        out.append({
            "lo": float(lo), "hi": float(hi), "n": int(n),
            "hit_rate": round(hit, 4),
            "interval_coverage": round(cov, 4),
        })
    return out


def residuals_path() -> Path:
    env = os.environ.get("FORECAST_MCP_RESIDUALS")
    if env:
        return Path(env).expanduser()
    from .storage import default_db_path  # avoid a cycle
    return default_db_path().parent / "backtest_residuals.json"


def load_residuals(path: Path | None = None) -> dict[str, Any]:
    p = Path(path) if path is not None else residuals_path()
    if not p.exists():
        return {}
    try:
        return json.loads(p.read_text())
    except (OSError, json.JSONDecodeError) as e:
        log.warning("failed to read residuals %s: %s", p, e)
        return {}


def write_residuals(data: dict[str, Any], path: Path | None = None) -> Path:
    p = Path(path) if path is not None else residuals_path()
    p.parent.mkdir(parents=True, exist_ok=True)
    tmp = p.with_suffix(p.suffix + ".tmp")
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True))
    tmp.replace(p)
    return p


def make_key(symbol: str, horizon: str, model: str) -> str:
    return f"{symbol.upper()}|{horizon}|{model}"


def refresh_one(
    *,
    backend: Backend,
    symbol: str,
    horizon: str,
    horizon_seconds: int,
    history: list[HistoryBar],
    residuals: dict[str, Any] | None = None,
    path: Path | None = None,
) -> dict[str, Any] | None:
    """Synchronously refresh residuals for one (symbol, horizon, backend)."""
    samples = backtest_history(backend, history, horizon_seconds)
    if not samples:
        log.info("backtest: no usable samples for %s/%s on %s",
                 symbol, horizon, backend.name)
        return None
    buckets = bucket_samples(samples)
    raw_mean = statistics.fmean(s.confidence_raw for s in samples)
    hit_rate = sum(1 for s in samples if s.correct) / len(samples)
    coverage = sum(1 for s in samples if s.inside_band) / len(samples)
    entry = {
        "symbol": symbol.upper(),
        "horizon": horizon,
        "model": backend.name,
        "n_samples": len(samples),
        "raw_mean": round(raw_mean, 4),
        "actual_hit_rate": round(hit_rate, 4),
        "interval_coverage": round(coverage, 4),
        "buckets": buckets,
        "refreshed_at": int(time.time()),
    }
    if residuals is None:
        residuals = load_residuals(path)
    residuals[make_key(symbol, horizon, backend.name)] = entry
    write_residuals(residuals, path)
    return entry


def is_stale(
    *,
    key: str,
    residuals: dict[str, Any],
    refresh_hours: float = 24.0,
) -> bool:
    e = residuals.get(key)
    if not isinstance(e, dict):
        return True
    ts = float(e.get("refreshed_at", 0))
    age_h = (time.time() - ts) / 3600.0
    return age_h > refresh_hours


def refresh_hours_env() -> float:
    try:
        return float(os.environ.get("FORECAST_BACKTEST_REFRESH_HOURS", "24"))
    except ValueError:
        return 24.0
