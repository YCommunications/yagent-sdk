# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast module — OPTIONAL, behind ``modules.forecast``.

A forecast is a *row*, not a sentence: an operationalized question with a closed
outcome set, a horizon, and a stored resolution predicate the resolver settles
automatically from arriving ledger rows. The registry makes every
prediction falsifiable and scored; the statistical baselines give a
non-LLM predictive floor; the LLM forecaster + scenarios are one more
component on top, added last.

``modules.forecast`` implies ``modules.events`` — the registry reads the event
ledger. ``main`` wires this in after the events module (it reuses that module's
:class:`~y_news.events.ledger.Ledger`).
"""

from __future__ import annotations

import logging
import time
from typing import Any, Callable, Optional

from .engine import ForecastEngine
from .forecasters import default_forecasters
from .registry import ForecastRegistry
from .schema import migrate

log = logging.getLogger("y_news.forecast")


def register_forecast_module(
        mcp: Any, store: Any, ledger: Any, *, cfg: dict[str, Any],
        sampler: Optional[Any] = None,
        clock: Callable[[], float] | None = None) -> "ForecastModule":
    """Migrate the forecast tables, register the forecast tools (+ scenario
    tools when a sampler is available), and return the maintenance handle. Called
    only when ``modules.forecast`` is enabled, after the events module."""
    from .tools import register_forecast_tools

    clk = clock or time.time
    migrate(store.conn)
    registry = ForecastRegistry(store, clock=clk)

    components = default_forecasters()
    watch_matcher = None
    if sampler is not None:
        # the LLM forecaster is one more component, added last and low-
        # weight; scenarios + forecast-mode watches ride alongside.
        try:
            from .llm_forecaster import LlmForecaster
            components.append(LlmForecaster(ledger, sampler=sampler,
                                            cfg=cfg, clock=clk))
        except Exception:  # pragma: no cover - optional
            log.exception("LLM forecaster unavailable; statistical-only")

    engine = ForecastEngine(registry, ledger, components=components, cfg=cfg,
                            clock=clk)
    service = register_forecast_tools(mcp, registry, ledger, clock=clk)

    # Scenario + explain tools and forecast-mode watch matching.
    scenario_builder = None
    try:
        from .scenarios import register_scenario_tools, ScenarioBuilder
        from .watch import ForecastWatchMatcher
        scenario_builder = ScenarioBuilder(
            registry, ledger, sampler=sampler, cfg=cfg, clock=clk)
        register_scenario_tools(mcp, registry, ledger, scenario_builder,
                                clock=clk)
        watch_matcher = ForecastWatchMatcher(
            registry, store, ledger=ledger, cfg=cfg, clock=clk)
    except Exception:  # pragma: no cover - optional
        log.exception("scenario/forecast-watch wiring unavailable")

    log.info("forecast module enabled (news_forecast/_history/_score%s)",
             ", scenarios" if scenario_builder else "")
    return ForecastModule(registry=registry, engine=engine, service=service,
                          scenario_builder=scenario_builder,
                          watch_matcher=watch_matcher)


class ForecastModule:
    """The handles ``main`` keeps: the engine (run on the store cadence), the
    scenario builder (top-episode cadence), and the forecast-mode watch matcher
    (an ``on_summaries`` hook)."""

    def __init__(self, *, registry: ForecastRegistry, engine: ForecastEngine,
                 service: Any, scenario_builder: Any = None,
                 watch_matcher: Any = None):
        self.registry = registry
        self.engine = engine
        self.service = service
        self.scenario_builder = scenario_builder
        self.watch_matcher = watch_matcher

    async def maintain(self, *, now: Optional[int] = None) -> dict[str, int]:
        """One forecast maintenance pass: generate/revise/resolve/score, then
        rebuild top-episode scenarios and fire any forecast-mode watch crossings
        through the existing pump."""
        counts = await self.engine.run_once(now=now)
        if self.scenario_builder is not None:
            try:
                counts.update(await self.scenario_builder.run_once(now=now))
            except Exception:  # scenarios must never sink the forecast pass
                log.exception("scenario build failed")
        if self.watch_matcher is not None:
            try:
                counts["forecast_alerts"] = self.watch_matcher.scan(now=now)
            except Exception:
                log.exception("forecast watch scan failed")
        return counts


__all__ = [
    "ForecastEngine", "ForecastModule", "ForecastRegistry",
    "migrate", "register_forecast_module",
]
