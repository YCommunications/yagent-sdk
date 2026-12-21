# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast engine — the maintenance-cadence loop.

One :meth:`run_once` pass:

1. **generate** — register any new auto-resolvable template questions for active
   episodes (idempotent via the registry's dedupe-key uniqueness);
2. **revise** — for every open forecast whose revision is due, run each
   independent forecaster component, pool them (logistic + base-rate shrinkage +
   caps), and append an **immutable** revision recording every component;
3. **resolve** — settle any open forecast whose predicate is met (or whose
   horizon passed), record the resolution, and score every revision.

Components are cheapest-first and independent: the statistical
baselines are sync; the LLM forecaster is async and rides the shared
sampler budget. The engine awaits whichever a component returns.
"""

from __future__ import annotations

import inspect
import logging
import time
from typing import Any, Callable, Optional

from . import scoring
from .pooling import pool
from .registry import ForecastRegistry
from .resolver import Resolver
from .templates import TemplateGenerator

log = logging.getLogger("y_news.forecast.engine")


class ForecastEngine:
    """Generate → revise → resolve → score, on the store maintenance cadence."""

    def __init__(self, registry: ForecastRegistry, ledger: Any, *,
                 components: Optional[list[Any]] = None,
                 cfg: Optional[dict[str, Any]] = None,
                 clock: Callable[[], float] = time.time):
        self._registry = registry
        self._ledger = ledger
        self._cfg = dict(cfg or {})
        self._clock = clock
        self._components = list(components or [])
        self._resolver = Resolver(ledger, clock=clock)
        self._generator = TemplateGenerator(
            ledger, families=self._cfg.get("families"), clock=clock)
        self._revision_interval = int(
            self._cfg.get("revision_interval_secs", 1800))
        self._cap = float(self._cfg.get("probability_cap", 0.97))
        self._window_days = int(self._cfg.get("episode_window_days", 30))

    async def run_once(self, *, now: Optional[int] = None) -> dict[str, int]:
        now = int(now if now is not None else self._clock())
        counts = {"created": 0, "revised": 0, "resolved": 0, "scored": 0}
        counts["created"] = self._generate(now)
        # Resolve BEFORE revising so a settled question is not revised again;
        # then revise everything still open.
        resolved, scored = self._resolve_open(now)
        counts["resolved"], counts["scored"] = resolved, scored
        counts["revised"] = await self._revise_open(now)
        return counts

    # -- generate ---------------------------------------------------------
    def _generate(self, now: int) -> int:
        created = 0
        for spec in self._generator.generate(now=now,
                                              window_days=self._window_days):
            if self._registry.dedupe_key_open(spec.dedupe_key):
                continue
            fid = self._registry.create_forecast(
                family=spec.family, question=spec.question,
                outcomes=spec.outcomes, resolution_rule=spec.resolution_rule,
                horizon_end=spec.horizon_end, episode_id=spec.episode_id,
                dedupe_key=spec.dedupe_key, created_at=now)
            if fid:
                created += 1
        return created

    # -- resolve ----------------------------------------------------------
    def _resolve_open(self, now: int) -> tuple[int, int]:
        resolved = scored = 0
        for fc in self._registry.open_forecasts():
            res = self._resolver.resolve(fc, now=now)
            if res is None:
                continue
            self._registry.record_resolution(
                fc["forecast_id"], outcome=res.outcome,
                resolved_at=res.resolved_at, evidence_ids=res.evidence_ids)
            self._registry.set_status(fc["forecast_id"], "resolved")
            scored += scoring.score_forecast(self._registry, fc, res.outcome)
            resolved += 1
            log.debug("forecast %s resolved %s", fc["forecast_id"], res.outcome)
        return resolved, scored

    # -- revise -----------------------------------------------------------
    async def _revise_open(self, now: int) -> int:
        revised = 0
        base_rates: dict[str, tuple[float, int]] = {}
        for fc in self._registry.open_forecasts():
            last = self._registry.latest_revision_ts(fc["forecast_id"])
            if last is not None and now - last < self._revision_interval:
                continue
            if await self._revise_one(fc, now, base_rates):
                revised += 1
        return revised

    async def _revise_one(self, fc: dict[str, Any], now: int,
                          base_rates: dict[str, tuple[float, int]]) -> bool:
        base_rate, sample = self._family_base_rate(fc["family"], base_rates)
        component_forecasts: dict[str, dict[str, float]] = {}
        evidence_ids: list[str] = []
        drivers: dict[str, Any] = {}
        for comp in self._components:
            try:
                result = comp.forecast(forecast=fc, ledger=self._ledger,
                                       registry=self._registry, as_of=now,
                                       base_rate=base_rate)
                if inspect.isawaitable(result):
                    result = await result
            except Exception:  # one bad component must never sink a revision
                log.exception("forecaster %s failed",
                              getattr(comp, "name", comp))
                continue
            if not result:
                continue
            probs = result.get("probabilities") if isinstance(
                result, dict) and "probabilities" in result else result
            if isinstance(probs, dict) and "yes" in probs:
                component_forecasts[getattr(comp, "name", "component")] = {
                    "yes": float(probs["yes"]),
                    "no": float(probs.get("no", 1.0 - float(probs["yes"])))}
            if isinstance(result, dict):
                for eid in result.get("evidence_ids") or []:
                    if eid not in evidence_ids:
                        evidence_ids.append(eid)
                for key in ("drivers_for", "drivers_against",
                            "critical_unknowns"):
                    if result.get(key):
                        drivers.setdefault(key, [])
                        drivers[key].extend(result[key])

        raw, calibrated = pool(
            component_forecasts, base_rate=base_rate, sample_size=sample,
            cap=self._cap)
        return self._registry.append_revision(
            fc["forecast_id"], as_of=now, probabilities_raw=raw,
            probabilities_calibrated=calibrated,
            component_forecasts=component_forecasts or None,
            evidence_ids=evidence_ids or None, drivers=drivers or None)

    def _family_base_rate(self, family: str,
                          cache: dict[str, tuple[float, int]]
                          ) -> tuple[float, int]:
        if family in cache:
            return cache[family]
        resolved = self._registry.resolved_forecasts(family=family)
        n = len(resolved)
        yes = sum(1 for r in resolved if r["resolved_outcome"] == "yes")
        base = (yes / n) if n else 0.5
        cache[family] = (base, n)
        return cache[family]


__all__ = ["ForecastEngine"]
