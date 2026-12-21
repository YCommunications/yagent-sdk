# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Scoring + calibration.

Evaluation lives *here*, not in a separate evaluation module: the ``as_of`` guard plus recorded
``fetched``/``observed_at`` timestamps make backtesting a query pattern.
Brier + log-loss per revision, calibration-by-bucket / ECE / base-rate skill per
family and horizon — the numbers behind ``news_chart kind=forecast``.
"""

from __future__ import annotations

import math
from typing import Any, Optional

_EPS = 1e-6


def _clamp(p: float) -> float:
    return min(1.0 - _EPS, max(_EPS, float(p)))


def brier_score(prob_yes: float, outcome_yes: bool) -> float:
    """Binary Brier: (p − y)². Lower is better; 0.25 is the always-0.5 baseline."""
    y = 1.0 if outcome_yes else 0.0
    return (float(prob_yes) - y) ** 2


def log_loss(prob_of_actual: float) -> float:
    """−ln p assigned to the outcome that actually happened (clamped)."""
    return -math.log(_clamp(prob_of_actual))


def prob_yes(probabilities: dict[str, Any]) -> float:
    """Extract P(yes) from a {outcome: p} dict, defaulting to 0.5."""
    try:
        return float(probabilities.get("yes", 0.5))
    except (TypeError, ValueError):
        return 0.5


def score_revision(probabilities: dict[str, Any], outcome: str,
                   horizon_end: int, revision_as_of: int) -> dict[str, Any]:
    """Brier / log-loss / lead-time for one revision against the outcome."""
    py = prob_yes(probabilities)
    outcome_yes = str(outcome) == "yes"
    p_actual = py if outcome_yes else 1.0 - py
    return {
        "brier": round(brier_score(py, outcome_yes), 6),
        "log_loss": round(log_loss(p_actual), 6),
        "lead_time": int(horizon_end) - int(revision_as_of),
    }


def score_forecast(registry: Any, forecast: dict[str, Any],
                   outcome: str) -> int:
    """Record a Brier/log-loss/lead-time score for every revision of a resolved
    forecast (calibrated probabilities when present, else raw). Returns the
    number of revisions scored."""
    horizon = int(forecast["horizon_end"])
    n = 0
    for rev in registry.revisions(forecast["forecast_id"]):
        probs = rev.get("probabilities_calibrated") or rev["probabilities_raw"]
        s = score_revision(probs, outcome, horizon, rev["as_of"])
        registry.record_score(
            forecast["forecast_id"], revision_as_of=rev["as_of"],
            brier=s["brier"], log_loss=s["log_loss"], lead_time=s["lead_time"])
        n += 1
    return n


def calibration(registry: Any, *, family: Optional[str] = None,
                bins: int = 10) -> dict[str, Any]:
    """Calibration-by-bucket + ECE + base-rate skill over resolved forecasts.

    Uses each resolved forecast's LATEST revision (its final standing call) —
    predicted P(yes) vs the realized outcome. The Brier skill score compares the
    model's mean Brier to the base-rate (always-predict-the-observed-frequency)
    baseline; > 0 means the forecaster beat the base rate."""
    pairs: list[tuple[float, bool]] = []
    briers: list[float] = []
    for fc in registry.resolved_forecasts(family=family):
        rev = registry.latest_revision(fc["forecast_id"])
        if rev is None:
            continue
        probs = rev.get("probabilities_calibrated") or rev["probabilities_raw"]
        py = prob_yes(probs)
        outcome_yes = fc["resolved_outcome"] == "yes"
        pairs.append((py, outcome_yes))
        briers.append(brier_score(py, outcome_yes))

    n = len(pairs)
    if n == 0:
        return {"family": family, "count": 0, "buckets": [],
                "ece": None, "base_rate": None, "mean_brier": None,
                "brier_skill_score": None}

    base_rate = sum(1 for _, y in pairs if y) / n
    buckets = _bucketize(pairs, bins)
    ece = sum(b["weight"] * abs(b["mean_pred"] - b["empirical"])
              for b in buckets)
    mean_brier = sum(briers) / n
    base_brier = base_rate * (1 - base_rate)  # variance = Brier of base rate
    bss = (1.0 - mean_brier / base_brier) if base_brier > 0 else None
    return {
        "family": family, "count": n,
        "base_rate": round(base_rate, 4),
        "mean_brier": round(mean_brier, 6),
        "brier_skill_score": (round(bss, 4) if bss is not None else None),
        "ece": round(ece, 4), "buckets": buckets,
    }


def _bucketize(pairs: list[tuple[float, bool]], bins: int) -> list[dict[str, Any]]:
    bins = max(1, int(bins))
    total = len(pairs)
    grouped: list[list[tuple[float, bool]]] = [[] for _ in range(bins)]
    for py, y in pairs:
        idx = min(bins - 1, int(py * bins))
        grouped[idx].append((py, y))
    out: list[dict[str, Any]] = []
    for i, group in enumerate(grouped):
        if not group:
            continue
        preds = [p for p, _ in group]
        emp = sum(1 for _, y in group if y) / len(group)
        out.append({
            "bucket": i, "lo": round(i / bins, 3), "hi": round((i + 1) / bins, 3),
            "n": len(group), "weight": len(group) / total,
            "mean_pred": round(sum(preds) / len(preds), 4),
            "empirical": round(emp, 4),
        })
    return out


__all__ = [
    "brier_score", "calibration", "log_loss", "prob_yes", "score_forecast",
    "score_revision",
]
