# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Episode-state snapshots + typed relation builder.

Runs on the store maintenance cadence (``main`` calls :meth:`run_once`). Two
deterministic products plus one budgeted LLM touch:

* **episode_state snapshots** — ``intensity``/``momentum``/``geographic_spread``/
  ``actor_expansion``/``independent_corroboration``/``contradiction``/``stage``
  computed *from the ledger* on the snapshot cadence. These rows are BOTH the
  "what changed and why it matters" analyst view AND the forecasters'
  feature vector — so they are computed here, once, deterministically.
* **typed relations** — candidate edges generated **deterministically** (shared
  episode, actor↔target symmetry, temporal adjacency, the ``event_type``
  severity ladder), not an O(K²) pairwise LLM sweep. Only the few highest-value
  *cross-actor* candidates per cycle optionally go to the model for a
  validate/reject + one-line-why, stored as ``influence_hypothesis`` with
  ``hypothesis=1`` — never presented as established causation.
"""

from __future__ import annotations

import logging
import time
from typing import Any, Callable, Optional

from .. import pipeline
from ..bridge_llm import REPLY_MAX_TOKENS
from .ledger import Ledger
from .schema import EVENT_SEVERITY

log = logging.getLogger("y_news.events.maintenance")

_RECENT_WINDOW_SECS = 7 * 86400          # intensity/momentum window
_PRECEDES_WINDOW_SECS = 5 * 86400        # max gap for a temporal edge
_MAX_EVENTS_PER_EPISODE = 40             # bound relation work per episode

_INFLUENCE_SYSTEM = (
    "You judge whether one news event plausibly INFLUENCED another (not mere "
    "coincidence). Reply with ONLY a compact JSON object, no prose, no code "
    "fence: {\"influence\": true|false, \"why\": \"...\"} — 'why' one short "
    "clause. Answer false unless the earlier event is a credible driver of the "
    "later one. This is a hypothesis, never established causation."
)


def _severity(event_type: str) -> int:
    return EVENT_SEVERITY.get(event_type, 1)


class EpisodeMaintainer:
    """Deterministic episode-state + relation maintenance on the store cadence."""

    def __init__(self, ledger: Ledger, *, cfg: dict[str, Any],
                 sampler: Optional[Any] = None,
                 clock: Callable[[], float] = time.time):
        self._ledger = ledger
        self._cfg = dict(cfg or {})
        self._sampler = sampler
        self._clock = clock
        self._snapshot_interval = int(self._cfg.get("snapshot_interval_secs", 900))
        self._window_days = int(self._cfg.get("episode_window_days", 30))
        self._llm_candidates = int(
            self._cfg.get("relation_llm_candidates_per_cycle", 5))

    async def run_once(self) -> dict[str, int]:
        """One maintenance pass over recently-active episodes."""
        now = int(self._clock())
        since = now - self._window_days * 86400
        episodes = self._ledger.recent_episodes(since=since, limit=200)
        counts = {"snapshots": 0, "relations": 0, "hypotheses": 0}
        llm_budget = self._llm_candidates
        for ep in episodes:
            episode_id = ep["episode_id"]
            if self._snapshot_due(episode_id, now):
                snap = self._compute_state(episode_id, now)
                self._ledger.insert_episode_state(episode_id, snap, ts=now)
                counts["snapshots"] += 1
            counts["relations"] += self._build_relations(episode_id, now)
            if llm_budget > 0 and self._sampler is not None:
                made = await self._validate_influence(episode_id, now, llm_budget)
                counts["hypotheses"] += made
                llm_budget -= made
        return counts

    def _snapshot_due(self, episode_id: str, now: int) -> bool:
        last = self._ledger.latest_episode_ts(episode_id)
        return last is None or (now - last) >= self._snapshot_interval

    # -- episode_state ----------------------------------------------------
    def _compute_state(self, episode_id: str, now: int) -> dict[str, Any]:
        """Deterministic feature snapshot from the ledger."""
        events = self._ledger.events_for_episode(episode_id, as_of=now)
        recent = [e for e in events if e["observed_at"] >= now - _RECENT_WINDOW_SECS]
        prior = [e for e in events
                 if now - 2 * _RECENT_WINDOW_SECS <= e["observed_at"]
                 < now - _RECENT_WINDOW_SECS]

        # Fall back to member-story activity when the episode carries no events
        # yet (sampling-down mode still opens episodes from stories).
        if not events:
            recent_n, prior_n = self._story_activity(episode_id, now)
        else:
            recent_n, prior_n = float(len(recent)), float(len(prior))

        momentum = ((recent_n - prior_n) / prior_n) if prior_n > 0 else (
            1.0 if recent_n > 0 else 0.0)
        actors = {tok for e in recent for tok in pipeline.tokenize(e["actor"])}
        locations = {e["location"].strip().casefold() for e in recent
                     if e["location"]}
        corroboration = max(
            (self._ledger.event_source_groups(e["event_id"]) for e in recent),
            default=0)
        contradiction = sum(
            1 for e in recent if e["status"] in ("disputed", "retracted"))
        per_type: dict[str, int] = {}
        for e in recent:
            per_type[e["event_type"]] = per_type.get(e["event_type"], 0) + 1
        max_sev = max((_severity(e["event_type"]) for e in recent), default=0)

        stage = self._stage(recent_n, momentum, max_sev)
        return {
            "intensity": round(recent_n, 3),
            "momentum": round(momentum, 3),
            "geographic_spread": len(locations),
            "actor_expansion": len(actors),
            "independent_corroboration": corroboration,
            "contradiction": contradiction,
            "stage": stage,
            "features": {"per_type": per_type, "max_severity": max_sev,
                         "prior_intensity": round(prior_n, 3),
                         "event_total": len(events)},
        }

    def _story_activity(self, episode_id: str, now: int) -> tuple[float, float]:
        """Recent vs prior member-story summary counts, for episodes with no
        atomic events yet (keeps stage meaningful in sampling-down mode)."""
        story_ids = self._ledger.episode_story_ids(episode_id)
        recent = prior = 0
        for sid in story_ids:
            story = self._ledger._store.get_story(sid)
            ts = story["last_ts"] if story else None
            if not ts:
                continue
            if ts >= now - _RECENT_WINDOW_SECS:
                recent += 1
            elif ts >= now - 2 * _RECENT_WINDOW_SECS:
                prior += 1
        return float(recent), float(prior)

    @staticmethod
    def _stage(intensity: float, momentum: float, max_sev: int) -> str:
        if intensity <= 0:
            return "quiet"
        if momentum <= -0.34:
            return "declining"
        if momentum >= 0.5 and max_sev >= 3:
            return "escalating"
        if momentum >= 0.34:
            return "building"
        if intensity >= 3:
            return "peaking"
        return "building"

    # -- deterministic relations ------------------------------------------
    def _build_relations(self, episode_id: str, now: int) -> int:
        """Generate typed directed edges among the episode's recent events."""
        events = self._ledger.events_for_episode(episode_id, as_of=now)
        events = events[-_MAX_EVENTS_PER_EPISODE:]
        made = 0
        prev: Optional[dict[str, Any]] = None
        for i, b in enumerate(events):
            # precedes: the immediately-earlier event in the episode timeline.
            if prev is not None and not self._ledger.relation_exists(
                    prev["event_id"], b["event_id"], "precedes"):
                self._ledger.upsert_relation(
                    prev["event_id"], b["event_id"],
                    relation_type="precedes", confidence=0.6, now=now)
                made += 1
            prev = b
            b_actor = pipeline.tokenize(b["actor"])
            for a in events[:i]:
                if b["observed_at"] - a["observed_at"] > _PRECEDES_WINDOW_SECS:
                    continue
                a_target = pipeline.tokenize(a["target"])
                shares = bool(b_actor & (pipeline.tokenize(a["actor"]) | a_target))
                # responds_to: b's actor is a's target (a acted on b's actor).
                if b_actor & a_target and not self._ledger.relation_exists(
                        b["event_id"], a["event_id"], "responds_to"):
                    self._ledger.upsert_relation(
                        b["event_id"], a["event_id"],
                        relation_type="responds_to", confidence=0.55, now=now)
                    made += 1
                # escalation ladder on the severity of related events.
                if shares:
                    ds = _severity(b["event_type"]) - _severity(a["event_type"])
                    rel = ("escalates" if ds > 0 else
                           "de_escalates" if ds < 0 else None)
                    if rel and not self._ledger.relation_exists(
                            b["event_id"], a["event_id"], rel):
                        self._ledger.upsert_relation(
                            b["event_id"], a["event_id"], relation_type=rel,
                            confidence=0.5, now=now)
                        made += 1
        return made

    # -- budgeted LLM influence hypotheses --------------------------------
    async def _validate_influence(self, episode_id: str, now: int,
                                  budget: int) -> int:
        """Ask the model to validate the highest-value CROSS-ACTOR temporal
        candidates as ``influence_hypothesis`` (hypothesis=1). Best-effort and
        bounded; any failure yields no edges. Deferred entirely when no sampler
        is live — deterministic edges alone drive the first render."""
        sampler = self._sampler
        try:
            if sampler is None or not sampler.available():
                return 0
        except Exception:
            return 0
        events = self._ledger.events_for_episode(episode_id, as_of=now)
        events = events[-_MAX_EVENTS_PER_EPISODE:]
        made = 0
        for i in range(len(events) - 1, 0, -1):
            if made >= budget:
                break
            b = events[i]
            b_actor = pipeline.tokenize(b["actor"])
            for a in reversed(events[:i]):
                if made >= budget:
                    break
                gap = b["observed_at"] - a["observed_at"]
                if gap <= 0 or gap > _PRECEDES_WINDOW_SECS:
                    continue
                a_actor = pipeline.tokenize(a["actor"])
                # Cross-actor only (same-actor chains are already typed above),
                # and only pairs without an existing hypothesis.
                if not a_actor or (a_actor & b_actor):
                    continue
                if self._ledger.relation_exists(
                        a["event_id"], b["event_id"], "influence_hypothesis"):
                    continue
                verdict = await self._ask_influence(a, b)
                if verdict is None:
                    continue
                ok, why = verdict
                if ok:
                    self._ledger.upsert_relation(
                        a["event_id"], b["event_id"],
                        relation_type="influence_hypothesis", hypothesis=True,
                        confidence=0.4, evidence=why, now=now)
                    made += 1
        return made

    async def _ask_influence(self, a: dict[str, Any], b: dict[str, Any]
                             ) -> Optional[tuple[bool, str]]:
        import json
        try:
            user = (f"earlier: {a['actor']} {a['action']} {a['target']} "
                    f"({a['event_type']})\n"
                    f"later: {b['actor']} {b['action']} {b['target']} "
                    f"({b['event_type']})")
            text = await self._sampler.sample(
                system=_INFLUENCE_SYSTEM, user=user, max_tokens=REPLY_MAX_TOKENS,
                temperature=0.0)
            if not text:
                return None
            start, end = text.find("{"), text.rfind("}")
            if start == -1 or end <= start:
                return None
            data = json.loads(text[start:end + 1])
            if not isinstance(data, dict):
                return None
            return (bool(data.get("influence")),
                    str(data.get("why") or "").strip()[:160])
        except Exception:
            log.debug("influence judge failed", exc_info=True)
            return None


__all__ = ["EpisodeMaintainer"]
