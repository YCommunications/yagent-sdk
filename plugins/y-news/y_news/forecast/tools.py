# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast read tools.

* ``news_forecast`` — the registered, scored questions for an episode or a topic
  query, each with its current calibrated probability and drivers. This is the
  tool that makes "predict what happens next" answerable: every prediction is a
  falsifiable, auto-resolved row, not narrative.
* ``news_forecast_history`` — one forecast's IMMUTABLE revision trail plus its
  resolution (how the call moved and how it was settled).
* ``news_forecast_score`` — Brier / log-loss / calibration-by-bucket / base-rate
  skill per family; the backtest dashboard behind ``news_chart kind=forecast``.

Same two-layer shape as the rest: a sync :class:`ForecastService` (unit-testable
with a bare store) wrapped by thread-offloaded FastMCP tools.
"""

from __future__ import annotations

import asyncio
import time
from typing import Any, Callable, Optional

from .. import budget
from . import scoring
from .registry import ForecastRegistry


def _coerce_ts(value: Any) -> Optional[int]:
    if value is None or value == "":
        return None
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


class ForecastService:
    """Read views over the forecast registry."""

    def __init__(self, registry: ForecastRegistry, ledger: Any, *,
                 clock: Callable[[], float] = time.time):
        self._registry = registry
        self._ledger = ledger
        self._clock = clock

    # -- news_forecast ----------------------------------------------------
    def news_forecast(self, query: Optional[str] = None,
                      episode_id: Optional[str] = None,
                      status: str = "open", limit: int = 20,
                      as_of: Optional[int] = None) -> dict[str, Any]:
        """The scored, auto-resolvable predictions for a topic or episode.

        Give ``query`` (free text, e.g. "iran war" / "middle east") to discover
        the matching episodes and their forecasts, or ``episode_id`` for one
        process. ``status`` filters (open|resolved|expired|ambiguous). Each item
        carries the current calibrated P(yes), the horizon, and — when the LLM
        component ran — its drivers. ``as_of`` reads the standing call at a past
        instant (the leakage guard)."""
        as_of = _coerce_ts(as_of)
        status = str(status or "open").strip().lower() or "open"
        limit = max(1, min(int(limit), 100))

        episode_ids: list[str] = []
        matched_episodes: list[dict[str, Any]] = []
        if episode_id:
            episode_ids = [str(episode_id)]
        elif query:
            matched_episodes = self._ledger.search_episodes(
                query, as_of=as_of, limit=limit)
            episode_ids = [e["episode_id"] for e in matched_episodes]

        forecasts: list[dict[str, Any]] = []
        if episode_ids:
            for eid in episode_ids:
                for fc in self._registry.list_forecasts(
                        episode_id=eid,
                        status=(None if status == "all" else status),
                        limit=limit):
                    forecasts.append(self._shape(fc, as_of))
        else:
            for fc in self._registry.list_forecasts(
                    status=(None if status == "all" else status), limit=limit):
                forecasts.append(self._shape(fc, as_of))

        forecasts = forecasts[:limit]
        return {
            "query": query, "episode_id": episode_id, "status": status,
            "as_of": as_of, "count": len(forecasts),
            "episodes": matched_episodes, "forecasts": forecasts,
        }

    def _shape(self, fc: dict[str, Any],
               as_of: Optional[int]) -> dict[str, Any]:
        rev = self._registry.latest_revision(fc["forecast_id"], as_of=as_of)
        probs = None
        if rev is not None:
            probs = rev.get("probabilities_calibrated") or rev["probabilities_raw"]
        out = {
            "forecast_id": fc["forecast_id"], "episode_id": fc["episode_id"],
            "family": fc["family"], "question": fc["question"],
            "outcomes": fc["outcomes"], "horizon_end": fc["horizon_end"],
            "status": fc["status"],
            "probability": (round(scoring.prob_yes(probs), 4)
                            if probs else None),
            "probabilities": probs,
            "as_of_revision": rev["as_of"] if rev else None,
            "drivers": rev.get("drivers") if rev else None,
        }
        if fc["status"] != "open":
            res = self._registry.get_resolution(fc["forecast_id"])
            if res:
                out["resolved_outcome"] = res["outcome"]
                out["resolved_at"] = res["resolved_at"]
        return out

    # -- news_forecast_history --------------------------------------------
    def news_forecast_history(self, forecast_id: str,
                             as_of: Optional[int] = None) -> dict[str, Any]:
        """One forecast's immutable revision trail + resolution."""
        as_of = _coerce_ts(as_of)
        fc = self._registry.get_forecast(str(forecast_id))
        if fc is None:
            return {"found": False, "forecast_id": str(forecast_id)}
        revisions = self._registry.revisions(str(forecast_id), as_of=as_of)
        # Oldest first. A long-lived forecast is revised every pass; if the
        # trail does not fit the context budget, keep how the call started
        # and where it stands now, and drop the middle.
        return budget.fit({
            "found": True, "forecast": fc, "as_of": as_of,
            "revision_count": len(revisions), "revisions": revisions,
            "resolution": self._registry.get_resolution(str(forecast_id)),
        }, keep={"revisions": budget.ENDS})

    # -- news_forecast_score ----------------------------------------------
    def news_forecast_score(self, family: Optional[str] = None,
                           bins: int = 10) -> dict[str, Any]:
        """Calibration + skill dashboard: Brier, log-loss, calibration buckets,
        ECE, and base-rate skill over resolved forecasts (backtest).
        """
        overall = self._registry.stats()
        per_family = {}
        from .schema import FAMILIES
        for fam in ([family] if family else FAMILIES):
            cal = scoring.calibration(self._registry, family=fam, bins=int(bins))
            if cal["count"]:
                per_family[fam] = cal
        combined = scoring.calibration(self._registry, family=None,
                                       bins=int(bins))
        return {
            "registry": overall, "overall": combined,
            "families": per_family,
        }


# --- served persona growth ------------------------------------------------

_FORECAST_PERSONA = (
    " You can forecast, and you must do it through the tools — never invent a "
    "prediction. For questions like \"what happens next\" / \"predict/forecast developments in X\" "
    "and similar, call news_forecast(query=...): it returns falsifiable, "
    "auto-resolved questions with calibrated probabilities and drivers. Use "
    "news_scenarios for mutually-exclusive branch trees, news_forecast_explain "
    "to show how a probability was built, and news_forecast_score for the track "
    "record. State a probability as a probability and say what would resolve it. "
    "When the forecasters are still data-starved (the archive is young) the "
    "probabilities sit near the base rate — say so plainly rather than "
    "overstating confidence."
)


def _augment_persona(mcp: Any, fragment: str) -> None:
    from ..events.tools import _augment_persona as _aug
    _aug(mcp, fragment)


# --- FastMCP wiring -------------------------------------------------------

def register_forecast_tools(mcp: Any, registry: ForecastRegistry, ledger: Any, *,
                            clock: Callable[[], float] = time.time
                            ) -> ForecastService:
    """Register ``news_forecast`` / ``news_forecast_history`` /
    ``news_forecast_score`` on an already-built server."""
    service = ForecastService(registry, ledger, clock=clock)

    @mcp.tool(description="Scored, auto-resolved predictions for a topic or "
                          "episode — the tool for 'what happens next' / 'predict/forecast "
                          "developments in X', etc. Give query (free text like 'iran "
                          "war' or 'middle east') or episode_id; status filters "
                          "open|resolved|all. Each item has a calibrated "
                          "probability, horizon, and drivers. Every prediction is "
                          "falsifiable and later scored — never narrative. Pass "
                          "as_of (unix seconds) for the standing call at a past "
                          "instant.")
    async def news_forecast(query: Optional[str] = None,
                            episode_id: Optional[str] = None,
                            status: str = "open", limit: int = 20,
                            as_of: Optional[int] = None) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_forecast, query, episode_id, status, limit, as_of)

    @mcp.tool(description="One forecast's immutable revision trail (how the "
                          "probability moved over time) and its resolution. Pass "
                          "the forecast_id from news_forecast, and optionally "
                          "as_of (unix seconds).")
    async def news_forecast_history(forecast_id: str,
                                    as_of: Optional[int] = None
                                    ) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_forecast_history, forecast_id, as_of)

    @mcp.tool(description="Forecast skill dashboard: Brier, log-loss, "
                          "calibration-by-bucket, ECE, and base-rate skill over "
                          "resolved forecasts, overall and per family. Optional "
                          "family filter.")
    async def news_forecast_score(family: Optional[str] = None,
                                  bins: int = 10) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_forecast_score, family, bins)

    _augment_persona(mcp, _FORECAST_PERSONA)
    return service


__all__ = ["ForecastService", "register_forecast_tools"]
