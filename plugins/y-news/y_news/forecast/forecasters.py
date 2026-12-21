# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Statistical baseline forecasters.

Every question gets answers from **independent components**, cheapest first, all
recorded per revision so ensembling is learnable later. These four need **no new
sampling** — only a populated ledger and the resolved-forecast corpus:

1. **base rate** — observed frequency of the outcome over comparable historical
   episodes (this is why ledger rows are retained indefinitely);
2. **recent frequency** — the same, windowed to the trailing weeks;
3. **transition frequency** — outcome rate conditioned on the episode's current
   ``stage`` (a small empirical table, not a model);
4. **Poisson intensity** — for count/recurrence questions, a per-type event rate
   with exponential recency weighting → P(threshold reached within the horizon).

Hawkes processes, learned ensemble weights, and isotonic/beta calibration are
**deferred** until the resolved corpus is large enough to need them:
the DB is days old, so every statistical component starts data-starved — which
is exactly why the deterministic accumulation machinery precedes any modeling.
Each component returns ``None`` (abstain) rather than a guess when it has no
signal, and the pooler simply proceeds without it.
"""

from __future__ import annotations

import math
from typing import Any, Optional

from .. import pipeline

_RECENT_WINDOW_SECS = 28 * 86400   # "trailing weeks" for recent frequency
_RATE_WINDOW_SECS = 14 * 86400     # Poisson rate estimation window
_MIN_CORPUS = 3                    # below this a frequency component abstains


def _p(yes: float, evidence: Optional[list[str]] = None) -> dict[str, Any]:
    yes = min(1.0, max(0.0, float(yes)))
    return {"probabilities": {"yes": yes, "no": 1.0 - yes},
            "evidence_ids": evidence or []}


class BaseRateForecaster:
    """Component 1: the family's historical outcome frequency (passed in by the
    engine as ``base_rate``). Always available — it is the floor every other
    component must beat."""

    name = "base_rate"

    def forecast(self, *, forecast, ledger, registry, as_of, base_rate,
                 **_: Any) -> Optional[dict[str, Any]]:
        return _p(base_rate)


class RecentFrequencyForecaster:
    """Component 2: outcome frequency windowed to the trailing weeks. Abstains
    until the recent corpus is non-trivial."""

    name = "recent_frequency"

    def forecast(self, *, forecast, ledger, registry, as_of, base_rate,
                 **_: Any) -> Optional[dict[str, Any]]:
        since = int(as_of) - _RECENT_WINDOW_SECS
        recent = [r for r in registry.resolved_forecasts(family=forecast["family"])
                  if (r.get("resolved_at") or 0) >= since]
        if len(recent) < _MIN_CORPUS:
            return None
        yes = sum(1 for r in recent if r["resolved_outcome"] == "yes")
        return _p(yes / len(recent))


class TransitionForecaster:
    """Component 3: outcome rate conditioned on the episode's current ``stage``
    (a small empirical table over resolved forecasts of the same family + stage).
    Abstains when that cell is empty."""

    name = "transition"

    def forecast(self, *, forecast, ledger, registry, as_of, base_rate,
                 **_: Any) -> Optional[dict[str, Any]]:
        stage = (forecast.get("resolution_rule") or {}).get("stage")
        if not stage:
            state = ledger.latest_episode_state(
                forecast.get("episode_id"), as_of=as_of) or {}
            stage = state.get("stage")
        if not stage:
            return None
        same: list[bool] = []
        for r in registry.resolved_forecasts(family=forecast["family"]):
            if (r.get("resolution_rule") or {}).get("stage") == stage:
                same.append(r["resolved_outcome"] == "yes")
        if len(same) < _MIN_CORPUS:
            return None
        return _p(sum(same) / len(same))


class PoissonForecaster:
    """Component 4: for count/recurrence families (escalation, actor_action,
    volume), a recency-weighted per-type event rate → P(the threshold is reached
    within the remaining horizon). Abstains for families where a Poisson arrival
    model does not apply (confirmation / new_actor / duration)."""

    name = "poisson"

    def forecast(self, *, forecast, ledger, registry, as_of, base_rate,
                 **_: Any) -> Optional[dict[str, Any]]:
        family = forecast["family"]
        rule = forecast.get("resolution_rule") or {}
        episode_id = forecast.get("episode_id")
        now = int(as_of)
        horizon = int(forecast.get("horizon_end") or now)
        remaining_days = max(0.0, (horizon - now) / 86400.0)
        if remaining_days <= 0:
            return None
        events = ledger.events_for_episode(str(episode_id), as_of=now)

        if family == "escalation":
            rate = self._rate(events, now, types=set(rule.get("event_types") or []))
            return _p(self._at_least_one(rate * remaining_days))
        if family == "actor_action":
            actor_toks = pipeline.tokenize(rule.get("actor"))
            rate = self._rate(events, now, types=set(rule.get("event_types") or []),
                              actor_tokens=actor_toks)
            return _p(self._at_least_one(rate * remaining_days))
        if family == "volume":
            created = int(rule.get("since", forecast.get("created_at") or now))
            already = sum(1 for e in events if created < e["observed_at"] <= now)
            needed = int(rule.get("threshold", 0)) - already
            if needed <= 0:
                return _p(0.98)  # already met — near-certain
            rate = self._rate(events, now)  # all-type episode rate
            return _p(self._survival(needed, rate * remaining_days))
        return None

    @staticmethod
    def _rate(events: list[dict[str, Any]], now: int, *,
              types: Optional[set[str]] = None,
              actor_tokens: Optional[set[str]] = None) -> float:
        """Recency-weighted per-day rate of matching events over the window."""
        since = now - _RATE_WINDOW_SECS
        weighted = 0.0
        for e in events:
            ts = e["observed_at"]
            if ts < since or ts > now:
                continue
            if types and e["event_type"] not in types:
                continue
            if actor_tokens and not (actor_tokens & pipeline.tokenize(e["actor"])):
                continue
            # Exponential recency weight (halflife = window/2).
            weighted += 0.5 ** ((now - ts) / (_RATE_WINDOW_SECS / 2))
        return weighted / (_RATE_WINDOW_SECS / 86400.0)

    @staticmethod
    def _at_least_one(mu: float) -> float:
        return 1.0 - math.exp(-max(0.0, mu))

    @staticmethod
    def _survival(k: int, mu: float) -> float:
        """P(N ≥ k) for N ~ Poisson(mu)."""
        mu = max(0.0, mu)
        if k <= 0:
            return 1.0
        cdf = 0.0
        term = math.exp(-mu)
        for i in range(k):
            if i > 0:
                term *= mu / i
            cdf += term
        return max(0.0, min(1.0, 1.0 - cdf))


def default_forecasters() -> list[Any]:
    """The statistical component set (order = cheapest-first record order)."""
    return [BaseRateForecaster(), RecentFrequencyForecaster(),
            TransitionForecaster(), PoissonForecaster()]


__all__ = [
    "BaseRateForecaster", "PoissonForecaster", "RecentFrequencyForecaster",
    "TransitionForecaster", "default_forecasters",
]
