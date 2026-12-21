# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast-mode watch alerts — reuse the alert path wholesale.

``news_watch`` gained ``mode`` (``observed``|``forecast``|``both``),
``probability_min`` and ``probability_delta_min``. A forecast finding fires
through the **existing** durable outbox + ``news_wait_alert`` pump, gated in
``alert_state`` keyed ``(forecast_id, watch_key)``:

* **rising edge** — P(yes) first crosses ``probability_min``;
* **escalation** — |Δp| ≥ ``probability_delta_min`` since the last fire.

No new delivery machinery. The matcher scans open forecasts on the forecast
maintenance cadence and matches each against the forecast-mode watches by the
same keyword tokens the alerts use, so a phone that ran ``news_watch add "iran war"
mode=forecast`` is paged when the escalation forecast for that episode climbs.
"""

from __future__ import annotations

import logging
import time
from typing import Any, Callable, Optional

from .. import pipeline
from . import scoring

log = logging.getLogger("y_news.forecast.watch")

_DEFAULT_PROB_MIN = 0.6
_DEFAULT_PROB_DELTA = 0.25
_SCALE = 1000  # store the last fired probability in alert_state.last_source_count


def _severity_for(p: float) -> str:
    if p >= 0.8:
        return "critical"
    if p >= 0.6:
        return "warning"
    return "info"


class ForecastWatchMatcher:
    """Fire forecast crossings through the alert gate + durable outbox."""

    def __init__(self, registry: Any, store: Any, *, ledger: Any = None,
                 cfg: Optional[dict[str, Any]] = None,
                 clock: Callable[[], float] = time.time):
        self._registry = registry
        self._store = store
        self._ledger = ledger
        self._cfg = dict(cfg or {})
        self._clock = clock

    def attach_ledger(self, ledger: Any) -> None:
        self._ledger = ledger

    def scan(self, *, now: Optional[int] = None) -> int:
        """One pass: check every forecast-mode watch against open forecasts."""
        now = int(now if now is not None else self._clock())
        watches = [w for w in self._store.list_watches(now=now)
                   if str(w.get("mode") or "observed") in ("forecast", "both")]
        if not watches:
            return 0
        fired = 0
        open_forecasts = self._registry.open_forecasts()
        for watch in watches:
            kw = self._watch_tokens(watch)
            if not kw:
                continue
            for fc in open_forecasts:
                if not self._matches(fc, kw, now):
                    continue
                if self._maybe_fire(watch, fc, now):
                    fired += 1
        return fired

    def _watch_tokens(self, watch: dict[str, Any]) -> set[str]:
        """The subject's tokens, matched against forecast *questions*.

        Still lexical, deliberately: this matches a handful of open forecasts
        (a registry the user's own subjects seeded), not the news firehose, so
        it has none of the precision problem that moved story matching onto the
        summarizer's relevance score."""
        return pipeline.tokenize(watch.get("subject"))

    def _matches(self, fc: dict[str, Any], kw: set[str], now: int) -> bool:
        hay = pipeline.tokenize(fc.get("question"))
        if self._ledger is not None and fc.get("episode_id"):
            ep = self._ledger.get_episode(fc["episode_id"])
            if ep:
                hay |= pipeline.tokenize(ep["title"])
                for ent in ep["top_entities"]:
                    hay |= pipeline.tokenize(ent)
        return bool(kw & hay)

    def _current_prob(self, forecast_id: str) -> Optional[float]:
        rev = self._registry.latest_revision(forecast_id)
        if rev is None:
            return None
        probs = rev.get("probabilities_calibrated") or rev["probabilities_raw"]
        return scoring.prob_yes(probs)

    def _maybe_fire(self, watch: dict[str, Any], fc: dict[str, Any],
                    now: int) -> bool:
        p = self._current_prob(fc["forecast_id"])
        if p is None:
            return False
        pmin = watch.get("probability_min")
        pmin = float(pmin) if pmin is not None else _DEFAULT_PROB_MIN
        delta = watch.get("probability_delta_min")
        delta = float(delta) if delta is not None else _DEFAULT_PROB_DELTA

        watch_key = f"fc:{watch['watch_id']}"
        state = self._store.get_alert_state(fc["forecast_id"], watch_key)
        if state is None:
            if p < pmin:
                return False  # not yet worth paging
            fire_count = 1
        else:
            last_p = (state["last_source_count"] or 0) / _SCALE
            if abs(p - last_p) < delta:
                return False  # not a big enough move
            fire_count = (state["fire_count"] or 0) + 1

        self._store.upsert_alert_state(
            story_id=fc["forecast_id"], watch_key=watch_key,
            first_fired_ts=(state["first_fired_ts"] if state else now),
            last_fired_ts=now, last_severity=_severity_for(p),
            last_source_count=int(round(p * _SCALE)), fire_count=fire_count)
        self._store.enqueue_alert(self._finding(watch, fc, p, now, fire_count),
                                  now=now)
        log.info("forecast alert: %s p=%.2f watch=%s", fc["forecast_id"], p,
                 watch["watch_id"])
        return True

    def _finding(self, watch: dict[str, Any], fc: dict[str, Any], p: float,
                 now: int, fire_count: int) -> dict[str, Any]:
        pct = int(round(p * 100))
        return {
            "id": f"{fc['forecast_id']}:fc:{watch['watch_id']}:{fire_count}",
            "severity": _severity_for(p),
            "summary": f"Forecast update — {fc['question']} Now {pct}% likely.",
            "headline": fc["question"],
            "kind": "forecast",
            "forecast_id": fc["forecast_id"],
            "episode_id": fc.get("episode_id"),
            "probability": round(p, 4),
            "matched_subject": watch.get("subject"),
            "session_id": watch.get("session_id"),
            "ts": now,
        }


__all__ = ["ForecastWatchMatcher"]
