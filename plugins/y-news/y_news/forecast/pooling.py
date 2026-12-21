# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Ensemble pooling (engineering weights).

Fixed-weight **logistic** pooling (a weighted average in log-odds space) over
whatever components produced a forecast, then two safety post-processes a 7B
model's poor calibration demands:

* **shrinkage toward the base rate** while ``calibration_sample_size`` is small,
  so an over-confident component cannot dominate before the corpus can correct
  it;
* **probability caps** away from 0/1.

Starting weights: the base-rate *family* 0.5, transition 0.25, LLM
0.25 — learnable later. Only components present in a given revision participate;
their weights are renormalized.
"""

from __future__ import annotations

import math
from typing import Any, Optional

_EPS = 1e-6

# Component → starting weight. base_rate + recent_frequency + poisson ≈ the
# "base-rate family" 0.5; transition 0.25; llm 0.25.
DEFAULT_WEIGHTS: dict[str, float] = {
    "base_rate": 0.20,
    "recent_frequency": 0.15,
    "poisson": 0.15,
    "transition": 0.25,
    "llm": 0.25,
}
_SHRINK_N = 20      # sample size at which raw and base-rate are weighted equally
# Even at a cold start (no resolved corpus), let the evidence move the needle
# rather than collapsing every forecast onto the base rate — the shrinkage stays
# heavy (raw gets only this floor weight) but never zero, so a strong signal is
# not fully muted before any question has resolved.
_ALPHA_FLOOR = 0.34


def _clamp(p: float) -> float:
    return min(1.0 - _EPS, max(_EPS, float(p)))


def _logit(p: float) -> float:
    p = _clamp(p)
    return math.log(p / (1.0 - p))


def _sigmoid(x: float) -> float:
    return 1.0 / (1.0 + math.exp(-x))


def pool(components: dict[str, dict[str, Any]], *, base_rate: float = 0.5,
         sample_size: int = 0, cap: float = 0.97,
         weights: Optional[dict[str, float]] = None,
         shrink_n: int = _SHRINK_N) -> tuple[dict[str, float], dict[str, float]]:
    """Pool component P(yes) forecasts into (raw, calibrated) ``{yes,no}`` dicts.

    ``components`` maps component name → its ``{yes,no}`` forecast. Returns the
    raw logistic-pooled distribution and the calibrated (shrunk + capped) one.
    With no components, both fall back to the base rate.
    """
    weights = weights or DEFAULT_WEIGHTS
    present = {name: probs for name, probs in components.items()
               if isinstance(probs, dict) and "yes" in probs}
    if not present:
        raw_yes = _clamp(base_rate)
    else:
        total_w = 0.0
        acc = 0.0
        for name, probs in present.items():
            w = float(weights.get(name, 0.1))
            if w <= 0:
                continue
            acc += w * _logit(float(probs.get("yes", 0.5)))
            total_w += w
        raw_yes = _sigmoid(acc / total_w) if total_w > 0 else _clamp(base_rate)

    # Shrink toward the base rate while the resolved corpus is small (with a
    # floor so evidence is never fully muted at cold start).
    alpha = sample_size / (sample_size + shrink_n) if sample_size >= 0 else 1.0
    alpha = max(_ALPHA_FLOOR, alpha)
    cal_yes = alpha * raw_yes + (1.0 - alpha) * _clamp(base_rate)
    cap = min(0.999, max(0.5, float(cap)))
    cal_yes = min(cap, max(1.0 - cap, cal_yes))

    raw = {"yes": round(raw_yes, 4), "no": round(1.0 - raw_yes, 4)}
    cal = {"yes": round(cal_yes, 4), "no": round(1.0 - cal_yes, 4)}
    return raw, cal


__all__ = ["DEFAULT_WEIGHTS", "pool"]
