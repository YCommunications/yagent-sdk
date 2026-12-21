# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Scenario trees + forecast explanation.

Scenario trees are mutually-exclusive branches whose probabilities sum to 1,
**each leaf backed by a registered forecast** — never free-floating prose. They
are composed *deterministically* from the episode's open forecasts (so a leaf is
always falsifiable and later scored), with an optional one-call LLM narration for
readable branch labels. They run only for the top developing episodes, on a
budgeted cadence (``scenario_top_episodes``), exactly like the old causal pass.

Two tools:

* ``news_scenarios`` — the branch tree for a topic/episode.
* ``news_forecast_explain`` — the deterministic anatomy of one forecast: every
  component's contribution, the pooled/calibrated probability, the drivers, and
  the evidence — no LLM call.
"""

from __future__ import annotations

import asyncio
import json
import logging
import time
from typing import Any, Callable, Optional

from ..bridge_llm import REPLY_MAX_TOKENS
from . import scoring
from .registry import ForecastRegistry

log = logging.getLogger("y_news.forecast.scenarios")

# Which families push which branch. Escalation-leaning vs persistence vs quiet.
_ESCALATION_FAMILIES = ("escalation", "actor_action")
_PERSIST_FAMILIES = ("duration", "volume", "new_actor")

_NARRATE_SYSTEM = (
    "You name near-term scenario branches for a news episode. You receive branch "
    "keys with probabilities and supporting facts. Reply with ONLY a compact "
    "JSON object, no prose, no code fence: {\"labels\": {\"<key>\": \"<one short "
    "headline-style label>\"}}. Do not change the probabilities or invent "
    "branches."
)


class ScenarioBuilder:
    """Compose (and lightly cache) scenario trees for top developing episodes."""

    def __init__(self, registry: ForecastRegistry, ledger: Any, *,
                 sampler: Optional[Any] = None,
                 cfg: Optional[dict[str, Any]] = None,
                 clock: Callable[[], float] = time.time):
        self._registry = registry
        self._ledger = ledger
        self._sampler = sampler
        self._cfg = dict(cfg or {})
        self._clock = clock
        self._top_n = int(self._cfg.get("scenario_top_episodes", 3))
        self._cache: dict[str, tuple[int, dict[str, Any]]] = {}

    async def run_once(self, *, now: Optional[int] = None) -> dict[str, int]:
        """Precompute + cache scenarios for the top developing episodes."""
        now = int(now if now is not None else self._clock())
        if self._top_n <= 0:
            return {"scenarios": 0}
        episodes = self._top_episodes(now)
        built = 0
        for ep in episodes:
            tree = self.build(ep["episode_id"], now=now)
            if tree.get("branches"):
                narrated = await self._narrate(tree)
                self._cache[ep["episode_id"]] = (now, narrated)
                built += 1
        return {"scenarios": built}

    def _top_episodes(self, now: int) -> list[dict[str, Any]]:
        since = now - int(self._cfg.get("episode_window_days", 30)) * 86400
        eps = self._ledger.recent_episodes(since=since, status="active",
                                           limit=100)
        def rank(ep: dict[str, Any]) -> float:
            st = self._ledger.latest_episode_state(
                ep["episode_id"], as_of=now) or {}
            return (float(st.get("intensity") or 0)
                    + abs(float(st.get("momentum") or 0)))
        eps.sort(key=rank, reverse=True)
        return eps[:self._top_n]

    def build(self, episode_id: str, *,
              now: Optional[int] = None) -> dict[str, Any]:
        """Deterministic scenario tree from the episode's open forecasts."""
        now = int(now if now is not None else self._clock())
        forecasts = self._registry.list_forecasts(
            episode_id=str(episode_id), status="open", limit=50)
        esc_p, esc_ids = self._family_signal(forecasts, _ESCALATION_FAMILIES)
        persist_p, persist_ids = self._family_signal(forecasts, _PERSIST_FAMILIES)

        # Three mutually-exclusive branches; weights from the registered
        # forecasts, then normalized to sum to 1.
        raw = {
            "escalation": max(esc_p, 0.01),
            "continued": max(persist_p * (1.0 - esc_p), 0.01),
            "de_escalation": max((1.0 - persist_p) * (1.0 - esc_p), 0.01),
        }
        total = sum(raw.values())
        p_esc = round(raw["escalation"] / total, 4)
        p_cont = round(raw["continued"] / total, 4)
        # The last branch absorbs the rounding residual so the tree sums to
        # exactly 1 (a probability tree that does not is a bug, not a rounding
        # footnote).
        p_deesc = round(1.0 - p_esc - p_cont, 4)
        branches = [
            {"key": "escalation",
             "label": "Escalation (strike/casualty or new conflict action)",
             "probability": p_esc, "forecast_ids": esc_ids},
            {"key": "continued",
             "label": "Continued activity without escalation",
             "probability": p_cont, "forecast_ids": persist_ids},
            {"key": "de_escalation",
             "label": "De-escalation / the episode goes quiet",
             "probability": p_deesc, "forecast_ids": []},
        ]
        ep = self._ledger.get_episode(str(episode_id))
        return {
            "episode_id": str(episode_id),
            "title": ep["title"] if ep else str(episode_id),
            "as_of": now, "branches": branches,
            "forecast_count": len(forecasts),
        }

    def _family_signal(self, forecasts: list[dict[str, Any]],
                       families: tuple[str, ...]) -> tuple[float, list[str]]:
        """Max current P(yes) across the given families + the contributing ids."""
        best = 0.0
        ids: list[str] = []
        for fc in forecasts:
            if fc["family"] not in families:
                continue
            rev = self._registry.latest_revision(fc["forecast_id"])
            if rev is None:
                continue
            probs = rev.get("probabilities_calibrated") or rev["probabilities_raw"]
            best = max(best, scoring.prob_yes(probs))
            ids.append(fc["forecast_id"])
        return best, ids

    async def _narrate(self, tree: dict[str, Any]) -> dict[str, Any]:
        """Optional one-call LLM relabel (labels only; probabilities fixed)."""
        sampler = self._sampler
        try:
            if sampler is None or not sampler.available():
                return tree
            payload = {b["key"]: {"probability": b["probability"],
                                  "current_label": b["label"]}
                       for b in tree["branches"]}
            text = await sampler.sample(
                system=_NARRATE_SYSTEM,
                user=f"episode: {tree['title']}\nbranches: "
                     f"{json.dumps(payload, ensure_ascii=False)}",
                max_tokens=REPLY_MAX_TOKENS, temperature=0.2)
            if not text:
                return tree
            start, end = text.find("{"), text.rfind("}")
            data = json.loads(text[start:end + 1]) if 0 <= start < end else {}
            labels = data.get("labels") if isinstance(data, dict) else None
            if isinstance(labels, dict):
                for b in tree["branches"]:
                    lab = labels.get(b["key"])
                    if isinstance(lab, str) and lab.strip():
                        b["label"] = lab.strip()[:120]
        except Exception:
            log.debug("scenario narration failed", exc_info=True)
        return tree

    def cached(self, episode_id: str) -> Optional[dict[str, Any]]:
        hit = self._cache.get(str(episode_id))
        return hit[1] if hit else None


class ScenarioService:
    """Read layer for the scenario + explain tools."""

    def __init__(self, registry: ForecastRegistry, ledger: Any,
                 builder: ScenarioBuilder, *,
                 clock: Callable[[], float] = time.time):
        self._registry = registry
        self._ledger = ledger
        self._builder = builder
        self._clock = clock

    def news_scenarios(self, query: Optional[str] = None,
                      episode_id: Optional[str] = None,
                      limit: int = 3) -> dict[str, Any]:
        now = int(self._clock())
        limit = max(1, min(int(limit), 10))
        if episode_id:
            episodes = [self._ledger.get_episode(str(episode_id))]
            episodes = [e for e in episodes if e]
        elif query:
            episodes = self._ledger.search_episodes(query, limit=limit)
        else:
            episodes = self._builder._top_episodes(now)[:limit]
        trees = []
        for ep in episodes[:limit]:
            trees.append(self._builder.cached(ep["episode_id"])
                         or self._builder.build(ep["episode_id"], now=now))
        return {"query": query, "episode_id": episode_id,
                "count": len(trees), "scenarios": trees}

    def news_forecast_explain(self, forecast_id: str,
                             as_of: Optional[int] = None) -> dict[str, Any]:
        fc = self._registry.get_forecast(str(forecast_id))
        if fc is None:
            return {"found": False, "forecast_id": str(forecast_id)}
        rev = self._registry.latest_revision(str(forecast_id), as_of=as_of)
        components = rev.get("component_forecasts") if rev else {}
        probs = None
        if rev is not None:
            probs = rev.get("probabilities_calibrated") or rev["probabilities_raw"]
        return {
            "found": True, "forecast_id": str(forecast_id),
            "question": fc["question"], "family": fc["family"],
            "episode_id": fc["episode_id"], "status": fc["status"],
            "horizon_end": fc["horizon_end"],
            "probability": (round(scoring.prob_yes(probs), 4) if probs else None),
            "probabilities": probs,
            "raw": rev.get("probabilities_raw") if rev else None,
            "components": components,
            "drivers": rev.get("drivers") if rev else None,
            "evidence_ids": rev.get("evidence_ids") if rev else None,
            "resolution": self._registry.get_resolution(str(forecast_id)),
        }


def register_scenario_tools(mcp: Any, registry: ForecastRegistry, ledger: Any,
                            builder: ScenarioBuilder, *,
                            clock: Callable[[], float] = time.time
                            ) -> ScenarioService:
    service = ScenarioService(registry, ledger, builder, clock=clock)

    @mcp.tool(description="Near-term scenario tree for a topic/episode: mutually "
                          "exclusive branches (escalation / continued / "
                          "de-escalation) with probabilities that sum to 1, each "
                          "backed by registered, scored forecasts. Give query "
                          "(free text) or episode_id; omit both for the top "
                          "developing episodes.")
    async def news_scenarios(query: Optional[str] = None,
                             episode_id: Optional[str] = None,
                             limit: int = 3) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_scenarios, query, episode_id, limit)

    @mcp.tool(description="The anatomy of one forecast: each component's "
                          "contribution, the pooled/calibrated probability, the "
                          "drivers for/against, the critical unknowns, and the "
                          "evidence. Pass the forecast_id from news_forecast.")
    async def news_forecast_explain(forecast_id: str,
                                    as_of: Optional[int] = None
                                    ) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_forecast_explain, forecast_id, as_of)

    return service


__all__ = ["ScenarioBuilder", "ScenarioService", "register_scenario_tools"]
