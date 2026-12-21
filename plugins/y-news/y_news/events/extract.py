# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Event extraction — validation of the model's candidate events.

Extraction **rides the existing summary call** — no new call class. The core
:mod:`y_news.bridge_llm` summary prompt gains an optional ``events`` array (gated
by the dispatcher's ``extract_events`` flag so it costs nothing when the module
is off), and the parsed-but-unvalidated list arrives on the ``on_summary``
payload. Everything in this module is a pure function: it takes that raw list
plus the story's context and returns only the candidates that survive
**deterministic validation**.

The hard project lesson (the ``news_watch`` bypass): the local model cannot
emit even a one-line tool call reliably, so event extraction *expects partial
garbage*. Every candidate must clear:

* a **known** ``event_type`` (in :data:`~y_news.events.schema.EVENT_TYPES`);
* an ``actor`` that is drawn from the **story's own entity set** (token overlap)
  — the model may not invent actors the story never named;
* a dedupe key ``(episode, type, actor, target, ~day)`` so re-summarization of a
  developing story does not multiply the same event.

A missing/invalid array never blocks the summary write; a rejected candidate is
dropped silently.
"""

from __future__ import annotations

import time
from dataclasses import dataclass, field
from typing import Any, Optional

from .. import pipeline
from .schema import EVENT_TYPES

# Appended to the core summary system prompt when ``extract_events`` is on. Kept
# terse and strict: ≤2 events, tiny taxonomy, actors from the entity set only.
EVENTS_PROMPT_FRAGMENT = (
    " Also include an \"events\" array (may be empty) of at MOST {max_events} "
    "atomic facts this story reports, each an object with keys: type (ONE of "
    "CONFLICT.STRIKE, CONFLICT.CLASH, CONFLICT.ADVANCE, CONFLICT.CASUALTIES, "
    "DIPLOMACY.TALKS, DIPLOMACY.AGREEMENT, DIPLOMACY.STATEMENT, POLICY.SANCTION, "
    "POLICY.ELECTION, POLICY.LEGAL, DISASTER.NATURAL, DISASTER.ACCIDENT, "
    "ECONOMIC.MARKET, ECONOMIC.ENERGY, OTHER), actor (the main entity acting — "
    "use a name from the story), action (a short verb phrase), target (the "
    "entity acted upon, or \"\"), location (place, or \"\"). Only real, "
    "corroborated facts; never invent an actor the story does not name."
)


def events_prompt(max_events: int) -> str:
    return EVENTS_PROMPT_FRAGMENT.format(max_events=max(1, int(max_events)))


@dataclass
class EventCandidate:
    """One validated atomic event ready to persist."""

    event_type: str
    actor: str
    action: str = ""
    target: str = ""
    location: str = ""
    occurred_start: Optional[int] = None
    occurred_end: Optional[int] = None
    attributes: dict[str, Any] = field(default_factory=dict)

    def dedupe_key(self, episode_id: str, observed_at: int) -> tuple:
        """``(episode, type, actor-tokens, target-tokens, ~day)`` — the same
        event re-reported within a day collapses onto one row."""
        day = observed_at // 86400
        return (episode_id, self.event_type,
                frozenset(pipeline.tokenize(self.actor)),
                frozenset(pipeline.tokenize(self.target)), day)


def _entity_tokens(entities: Any) -> set[str]:
    tokens: set[str] = set()
    if isinstance(entities, str):
        import json
        try:
            entities = json.loads(entities)
        except (ValueError, TypeError):
            entities = [entities]
    for ent in entities or ():
        tokens |= pipeline.tokenize(str(ent))
    return tokens


def _drawn_from_entities(value: str, entity_tokens: set[str]) -> bool:
    """True if ``value`` shares at least one token with the story's entities —
    the "actor from the entity set" gate. Empty ``value`` is not drawn."""
    toks = pipeline.tokenize(value)
    return bool(toks & entity_tokens)


def validate_events(raw: Any, *, entities: Any, first_seen: Optional[int],
                    observed_at: Optional[int] = None,
                    max_events: int = 2) -> list[EventCandidate]:
    """Filter the model's raw ``events`` list to deterministically-valid
    candidates. Silent on every rejection; returns ``[]`` for a
    missing/garbage array so the summary write is never blocked.

    ``entities`` is the story's English entity set (the actor allow-list);
    ``first_seen`` / ``observed_at`` bound the occurrence window.
    """
    if not isinstance(raw, list):
        return []
    now = int(observed_at if observed_at is not None else time.time())
    lo = int(first_seen) if first_seen else now - 30 * 86400
    hi = now + 86400  # a day of slack for feed clock skew
    entity_tokens = _entity_tokens(entities)
    out: list[EventCandidate] = []
    seen: set[tuple] = set()
    for item in raw:
        if not isinstance(item, dict):
            continue
        etype = str(item.get("type") or item.get("event_type") or "").strip().upper()
        if etype not in EVENT_TYPES:
            continue
        actor = str(item.get("actor") or "").strip()
        # The actor must be a named entity of the story (never invented). When
        # the story carries no entities at all (raw-title fallback) there is no
        # allow-list to check against, so an event cannot be grounded — skip.
        if not entity_tokens or not _drawn_from_entities(actor, entity_tokens):
            continue
        target = str(item.get("target") or "").strip()
        occurred = _coerce_ts(item.get("occurred_start"))
        if occurred is not None and not (lo <= occurred <= hi):
            occurred = None  # out-of-window timestamp dropped, event kept
        cand = EventCandidate(
            event_type=etype, actor=actor,
            action=str(item.get("action") or "").strip()[:120],
            target=target[:120],
            location=str(item.get("location") or "").strip()[:120],
            occurred_start=occurred)
        key = (etype, frozenset(pipeline.tokenize(actor)),
               frozenset(pipeline.tokenize(target)))
        if key in seen:
            continue
        seen.add(key)
        out.append(cand)
        if len(out) >= max(1, int(max_events)):
            break
    return out


def _coerce_ts(value: Any) -> Optional[int]:
    if value is None or value == "":
        return None
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


__all__ = [
    "EVENTS_PROMPT_FRAGMENT", "EventCandidate", "events_prompt",
    "validate_events",
]
