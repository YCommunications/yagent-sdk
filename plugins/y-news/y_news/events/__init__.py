# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Event-ledger module — OPTIONAL, behind ``modules.events``.

The object hierarchy below/above the core ``story``:

    article → story → **event** → **episode**

* **event** — an atomic actor–action–target fact extracted from a story.
* **episode** — a long-running process (a war, an election, an investigation)
  grouping stories/events, built by re-running the entity-overlap clustering
  over *stories* on a 30-day window.

Nothing in the core imports this package; the daemon wires it in only when
``modules.events`` is on (``main`` calls :func:`register_event_module`). The
package owns its own table migrations — the core ``store.py``
schema never creates them.

Two-layer shape mirroring :mod:`y_news.mcp_server` / :mod:`y_news.query_tools`:
a plain :class:`~y_news.events.ledger.Ledger` (sync, dict-returning, over the
store's connection, unit-testable with no MCP/HTTP) plus FastMCP wrappers in
:mod:`y_news.events.tools`.
"""

from __future__ import annotations

import logging
from typing import Any, Callable, Optional

from .ingest import LedgerIngest
from .ledger import Ledger
from .schema import EVENT_TYPES, migrate
from .maintenance import EpisodeMaintainer

log = logging.getLogger("y_news.events")


def register_event_module(
        mcp: Any, store: Any, *, cfg: dict[str, Any],
        sampler: Optional[Any] = None,
        source_catalog: Optional[dict[str, Any]] = None,
        clock: Callable[[], float] | None = None) -> "EventModule":
    """Migrate the ledger tables, register ``news_events`` / ``news_chart`` onto
    an already-built FastMCP server, and return the wiring handles ``main`` needs
    (the ``on_summary`` ingest hook and the maintenance step). Called only when
    ``modules.events`` is enabled."""
    import time
    from .tools import register_event_tools

    clk = clock or time.time
    migrate(store.conn)
    ledger = Ledger(store)
    maintainer = EpisodeMaintainer(
        ledger, cfg=cfg, sampler=sampler, clock=clk)
    ingest = LedgerIngest(
        ledger, cfg=cfg, source_catalog=source_catalog or {}, clock=clk)
    service = register_event_tools(mcp, ledger, clock=clk)
    log.info("event ledger enabled (news_events/news_chart)")
    return EventModule(ledger=ledger, ingest=ingest,
                       maintainer=maintainer, service=service)


class EventModule:
    """The handles ``main`` keeps: the ingest hook (registered on the dispatcher
    ``on_summaries`` fan-out) and the maintenance step (run on the store cadence).
    """

    def __init__(self, *, ledger: Ledger, ingest: LedgerIngest,
                 maintainer: EpisodeMaintainer, service: Any):
        self.ledger = ledger
        self.ingest = ingest
        self.maintainer = maintainer
        self.service = service

    @property
    def on_summary(self) -> Callable[[dict[str, Any]], Any]:
        """The dispatcher ``on_summaries`` hook: ingest each recorded summary
        into the ledger (episodes always; atomic events when the summary carried
        a validated ``events`` array)."""
        return self.ingest.on_summary

    async def maintain(self) -> dict[str, int]:
        """One maintenance pass: episode-state snapshots + deterministic relation
        candidates (+ budgeted LLM validation when a sampler is live)."""
        return await self.maintainer.run_once()


__all__ = [
    "EVENT_TYPES", "EpisodeMaintainer", "EventModule", "Ledger",
    "LedgerIngest", "migrate", "register_event_module",
]
