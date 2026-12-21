# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""LLM forecaster — one component, added last.

The LLM is *one component*, not the forecaster. It receives the exact question,
the closed outcome set, the base rate, the episode state, and a
**temporally-bounded** evidence list (only events ``observed_at <= as_of`` — the
leakage guard), and must return the same tiny-JSON shape as every other
prompt: ``{probabilities: {...}, drivers_for: [], drivers_against: [],
critical_unknowns: []}`` — probabilities requested **directly**, never extracted
from prose after the fact.

A 7B-class local model's calibration is expected to be poor, so this component
starts LOW weight (0.25 in the pooler) and the pooled result is shrunk toward
the base rate and capped away from 0/1 — that post-processing lives in
:mod:`~y_news.forecast.pooling`; here we only produce the raw component call. All
calls ride the shared sampler budget on the single-in-flight dispatcher, same as
Sampler absent/down → the component abstains (returns ``None``), exactly like
the statistical components with no signal.
"""

from __future__ import annotations

import json
import logging
import time
from typing import Any, Callable, Optional

from ..bridge_llm import REPLY_MAX_TOKENS

log = logging.getLogger("y_news.forecast.llm")

FORECAST_SYSTEM = (
    "You are a calibrated forecaster. You receive a yes/no question about a "
    "developing news episode, its recent events, and a base rate. Reply with "
    "ONLY a compact JSON object, no prose, no code fence: {\"probabilities\": "
    "{\"yes\": <0..1>, \"no\": <0..1>}, \"drivers_for\": [\"...\"], "
    "\"drivers_against\": [\"...\"], \"critical_unknowns\": [\"...\"]}. The two "
    "probabilities must sum to 1. Anchor on the base rate and adjust only for "
    "what the evidence supports; do not be overconfident. Give the probability "
    "directly — never hedge in prose."
)

# Newest episode events the model reads per forecast. ~100 bytes a line, so
# 30 is ~3 KB of prompt — far inside the model's window — and covers a
# developing episode's recent arc rather than its last few hours.
_MAX_EVIDENCE = 30


class LlmForecaster:
    """The evidence-bounded structured forecast component."""

    name = "llm"

    def __init__(self, ledger: Any, *, sampler: Any,
                 cfg: Optional[dict[str, Any]] = None,
                 clock: Callable[[], float] = time.time):
        self._ledger = ledger
        self._sampler = sampler
        self._cfg = dict(cfg or {})
        self._clock = clock
        self._max_tokens = int(self._cfg.get("forecast_max_tokens", REPLY_MAX_TOKENS))

    async def forecast(self, *, forecast, ledger=None, registry=None,
                       as_of, base_rate, **_: Any) -> Optional[dict[str, Any]]:
        sampler = self._sampler
        try:
            if sampler is None or not sampler.available():
                return None
        except Exception:
            return None
        led = ledger or self._ledger
        as_of = int(as_of)
        episode_id = forecast.get("episode_id")
        state = led.latest_episode_state(episode_id, as_of=as_of) or {}
        events = led.events_for_episode(str(episode_id), as_of=as_of)
        recent = events[-_MAX_EVIDENCE:]
        user = self._build_prompt(forecast, base_rate, state, recent)
        try:
            text = await sampler.sample(
                system=FORECAST_SYSTEM, user=user,
                max_tokens=self._max_tokens, temperature=0.1)
        except Exception:
            log.debug("forecast sampling failed", exc_info=True)
            return None
        parsed = parse_forecast(text)
        if parsed is None:
            return None
        parsed["evidence_ids"] = [e["event_id"] for e in recent]
        return parsed

    @staticmethod
    def _build_prompt(forecast, base_rate, state, recent) -> str:
        lines = [f"question: {forecast['question']}",
                 f"outcomes: {', '.join(forecast.get('outcomes') or ['yes','no'])}",
                 f"base_rate(yes): {round(float(base_rate), 3)}"]
        if state:
            lines.append(
                "episode_state: stage={stage} intensity={intensity} "
                "momentum={momentum} actors={actor_expansion} "
                "corroboration={independent_corroboration}".format(
                    stage=state.get("stage"),
                    intensity=state.get("intensity"),
                    momentum=state.get("momentum"),
                    actor_expansion=state.get("actor_expansion"),
                    independent_corroboration=state.get(
                        "independent_corroboration")))
        if recent:
            lines.append("recent events:")
            for e in recent:
                lines.append(
                    f"- {e['event_type']}: {e['actor']} {e['action']} "
                    f"{e['target']} ({e['location']})".rstrip())
        else:
            lines.append("recent events: none recorded")
        return "\n".join(lines)


def parse_forecast(text: Optional[str]) -> Optional[dict[str, Any]]:
    """Parse the tiny forecast JSON; normalize probabilities to sum 1. Returns
    ``None`` when nothing usable came back (the component then abstains)."""
    if not text:
        return None
    start, end = text.find("{"), text.rfind("}")
    if start == -1 or end <= start:
        return None
    try:
        data = json.loads(text[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return None
    if not isinstance(data, dict):
        return None
    probs = data.get("probabilities")
    if not isinstance(probs, dict):
        return None
    try:
        yes = float(probs.get("yes"))
    except (TypeError, ValueError):
        return None
    no = probs.get("no")
    try:
        no = float(no)
    except (TypeError, ValueError):
        no = 1.0 - yes
    total = yes + no
    if total <= 0:
        return None
    yes = min(1.0, max(0.0, yes / total))
    out: dict[str, Any] = {"probabilities": {"yes": round(yes, 4),
                                             "no": round(1.0 - yes, 4)}}
    for key in ("drivers_for", "drivers_against", "critical_unknowns"):
        val = data.get(key)
        if isinstance(val, list):
            out[key] = [str(v).strip()[:160] for v in val[:5] if str(v).strip()]
    return out


__all__ = ["FORECAST_SYSTEM", "LlmForecaster", "parse_forecast"]
