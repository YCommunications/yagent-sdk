# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Confidence calibration post-process.

A forecast is only useful if its confidence is honest.

Pipeline:

1. NaN / range guard. We never claim ≥85% certainty (overconfident in
   any audited demo) and never claim ≤5%.
2. If we have a backtest residuals file for this (symbol, horizon,
   model), map the raw confidence to the bucketed historical hit-rate
   produced by `backtest.refresh_one`. So if the model claimed ~0.6 on
   100 past calls and was right 47% of the time, a raw 0.6 today
   surfaces as 0.47.
3. Otherwise — first run, missing file, key not yet covered — fall
   back to the v1 behaviour (clamp + round). The caller knows because
   the result tuple says so.

We expose the *evidence* the caller used so the response can carry it
("calibrated_from": "backtest:BTC|24h|naive,n=132"). That makes the
honesty story credible under scrutiny — the LLM can quote it verbatim.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Any

from .backtest import make_key


@dataclass(frozen=True)
class CalibratedConfidence:
    value: float        # what to surface in the response
    raw: float          # clamped+rounded raw, for diagnostics
    method: str         # "isotonic" | "clamp"
    n_samples: int      # 0 if method=="clamp"
    actual_hit_rate: float | None = None
    interval_coverage: float | None = None
    bucket: tuple[float, float] | None = None


def _clamp(raw: float) -> float:
    if raw != raw:    # NaN guard
        return 0.05
    return max(0.05, min(0.85, float(raw)))


def _bucket_lookup(buckets: list[dict[str, Any]], raw: float) -> dict[str, Any] | None:
    if not buckets:
        return None
    # Prefer the bucket the value falls in. Fall back to nearest non-empty.
    for b in buckets:
        lo, hi = float(b.get("lo", 0)), float(b.get("hi", 1))
        in_range = lo <= raw < hi or (b is buckets[-1] and raw >= lo)
        if in_range and int(b.get("n", 0)) > 0:
            return b
    # No populated bucket covered raw exactly — pick the nearest by
    # bucket centre that has samples. Better than returning None and
    # falling back to clamp, since *some* historical evidence is
    # better than *none*.
    candidates = [b for b in buckets if int(b.get("n", 0)) > 0]
    if not candidates:
        return None
    def _centre(b: dict[str, Any]) -> float:
        return (float(b.get("lo", 0)) + float(b.get("hi", 1))) / 2.0
    return min(candidates, key=lambda b: abs(_centre(b) - raw))


def calibrate_confidence_full(
    raw: float,
    *,
    symbol: str | None = None,
    horizon: str | None = None,
    model: str | None = None,
    residuals: dict[str, Any] | None = None,
) -> CalibratedConfidence:
    clamped = _clamp(raw)

    if residuals and symbol and horizon and model:
        entry = residuals.get(make_key(symbol, horizon, model))
        if isinstance(entry, dict):
            buckets = entry.get("buckets") or []
            chosen = _bucket_lookup(list(buckets), clamped)
            if chosen is not None:
                hit = float(chosen.get("hit_rate", 0.0))
                cov = float(chosen.get("interval_coverage", 0.0))
                # Isotonic-ish: surface the bucket's historical hit-rate,
                # re-clamped to the [0.05, 0.85] honesty band.
                surfaced = max(0.05, min(0.85, hit))
                return CalibratedConfidence(
                    value=round(surfaced, 2),
                    raw=round(clamped, 2),
                    method="isotonic",
                    n_samples=int(entry.get("n_samples", 0)),
                    actual_hit_rate=round(hit, 4),
                    interval_coverage=round(cov, 4),
                    bucket=(float(chosen.get("lo", 0.0)), float(chosen.get("hi", 1.0))),
                )

    return CalibratedConfidence(
        value=round(clamped, 2),
        raw=round(clamped, 2),
        method="clamp",
        n_samples=0,
    )


def calibrate_confidence(raw: float) -> float:
    """v1 API. Kept so existing callers (and tests) don't break."""
    return round(_clamp(raw), 2)
