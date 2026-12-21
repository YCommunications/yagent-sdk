# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""``news_events`` + ``news_chart``.

Two read tools over the ledger, same two-layer shape as the core service:
:class:`EventsService` holds sync, dict-returning methods (unit-testable with a
bare store, no MCP), and :func:`register_event_tools` wraps them as
thread-offloaded FastMCP tools.

* ``news_events`` — the typed event/episode graph as JSON (requirement 6's
  connected-event graph, machine-readable).
* ``news_chart`` — a deterministic PNG (``image_b64``, encrypted-inline like
  ``net_chart``) for ``graph`` / ``volume`` / ``map`` / ``timeline`` / ``state``.
  matplotlib (Agg backend) + networkx are optional deps: absent, the tool
  returns a structured ``unavailable`` note instead of raising.
"""

from __future__ import annotations

import asyncio
import base64
import io
import logging
import time
from typing import Any, Callable, Optional

from .. import budget
from .ledger import Ledger

log = logging.getLogger("y_news.events.tools")

_PERIOD_SECS: dict[str, int] = {
    "day": 86400, "week": 604800, "month": 2592000}
_DEFAULT_WINDOW = "week"
_CHART_KINDS = ("graph", "volume", "map", "timeline", "state")
_GRAPH_MAX_NODES = 60
# Events a news_events call reads by default. Each event costs ~0.9 KB of the
# model's context once its relations and episode come along (164 events were
# ~140 KB); the 64 KB budget of a 32k-token model holds ~70, so the newest 60
# fit without trimming. `limit` asks for more, and fit_count keeps what fits.
_EVENTS_DEFAULT_LIMIT = 60


def _coerce_ts(value: Any) -> Optional[int]:
    if value is None or value == "":
        return None
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


class EventsService:
    """Read views over the event/episode ledger."""

    def __init__(self, ledger: Ledger, *, clock: Callable[[], float] = time.time,
                 result_max_bytes: Optional[int] = None):
        self._ledger = ledger
        self._clock = clock
        # Byte budget of one result (None = the process-wide y_news.budget).
        self._max_bytes = result_max_bytes

    # -- news_events ------------------------------------------------------
    def news_events(self, since: Optional[int] = None,
                    min_weight: int = 1, episode_id: Optional[str] = None,
                    as_of: Optional[int] = None,
                    limit: int = _EVENTS_DEFAULT_LIMIT) -> dict[str, Any]:
        """The typed directed event graph as JSON.

        ``since`` (unix seconds) bounds the events by observation time (default
        last week); ``min_weight`` drops events backed by fewer than N
        independent source groups; ``episode_id`` narrows to one process;
        ``as_of`` reconstructs the graph as it stood at a past instant (the
        leakage guard — only ``observed_at <=`` rows).

        The newest ``limit`` events are read. If they still exceed the context
        budget, the result keeps the newest events that fit together with
        exactly their relations and episodes (never a relation to an event
        that is not shown) and says how many were left out."""
        as_of = _coerce_ts(as_of)
        ref = as_of if as_of is not None else int(self._clock())
        since = _coerce_ts(since)
        if since is None:
            since = ref - _PERIOD_SECS[_DEFAULT_WINDOW]
        min_weight = max(0, int(min_weight))
        limit = max(1, min(int(limit), 1000))

        if episode_id:
            # Chronological (oldest first); the newest `limit` are the ones a
            # "what is happening in X" answer needs.
            raw = self._ledger.events_for_episode(str(episode_id), as_of=ref)
            raw = [e for e in raw if e["observed_at"] >= since][-limit:]
        else:
            raw = self._ledger.events_since(
                since=since, as_of=ref, limit=limit)

        events: list[dict[str, Any]] = []
        for e in raw:
            groups = self._ledger.event_source_groups(e["event_id"])
            if groups < min_weight and min_weight > 0:
                # Keep single-source events only when min_weight<=1 (or 0):
                # an event with no counted groups still has weight 1 by report.
                if not (min_weight <= 1 and groups == 0):
                    continue
            shaped = dict(e)
            shaped["source_groups"] = groups
            events.append(shaped)

        event_ids = [e["event_id"] for e in events]
        id_set = set(event_ids)
        all_relations = [r for r in self._ledger.relations_for(event_ids)
                         if r["src_event_id"] in id_set
                         and r["dst_event_id"] in id_set]

        episode_ids = sorted({e["episode_id"] for e in events if e["episode_id"]})
        all_episodes: dict[str, dict[str, Any]] = {}
        for eid in episode_ids:
            ep = self._ledger.get_episode(eid)
            if ep is None:
                continue
            ep["latest_state"] = self._ledger.latest_episode_state(
                eid, as_of=ref)
            all_episodes[eid] = ep

        def build(k: int) -> dict[str, Any]:
            # The k NEWEST events (episode mode reads oldest first), with
            # only the relations and episodes those k events reference.
            shown = events[-k:] if episode_id else events[:k]
            ids = {e["event_id"] for e in shown}
            rels = [r for r in all_relations
                    if r["src_event_id"] in ids and r["dst_event_id"] in ids]
            eps = [all_episodes[eid] for eid in episode_ids
                   if eid in all_episodes
                   and any(e["episode_id"] == eid for e in shown)]
            return {
                "since": since, "as_of": as_of, "episode_id": episode_id,
                "min_weight": min_weight,
                "event_count": len(shown), "relation_count": len(rels),
                "episode_count": len(eps),
                "episodes": eps, "events": shown, "relations": rels,
            }

        limit_bytes = (self._max_bytes if self._max_bytes is not None
                       else budget.max_bytes())
        if not events:
            return build(0)
        kept, out = budget.fit_count(build, len(events), limit_bytes)
        if kept < len(events):
            out = budget.mark_trimmed(
                out, limit_bytes, {"events (oldest)": len(events) - kept})
        return budget.fit(out, limit_bytes)

    # -- news_chart -------------------------------------------------------
    def news_chart(self, kind: str = "graph", window: str = _DEFAULT_WINDOW,
                   args: Optional[dict[str, Any]] = None,
                   as_of: Optional[int] = None) -> dict[str, Any]:
        """A deterministic PNG for one ledger view.

        ``kind`` ∈ graph|volume|map|timeline|state; ``window`` ∈ day|week|month;
        ``args`` carries per-kind extras (e.g. ``episode_id`` for ``state``).
        Returns ``{kind, image_b64, ...}`` or a structured ``unavailable`` note
        when matplotlib/networkx are not installed."""
        kind = str(kind or "graph").strip().lower()
        if kind not in _CHART_KINDS:
            kind = "graph"
        window = str(window or _DEFAULT_WINDOW).strip().lower()
        if window not in _PERIOD_SECS:
            window = _DEFAULT_WINDOW
        args = dict(args or {})
        as_of = _coerce_ts(as_of)
        ref = as_of if as_of is not None else int(self._clock())
        since = ref - _PERIOD_SECS[window]

        try:
            import matplotlib
            matplotlib.use("Agg")
            import matplotlib.pyplot as plt  # noqa: F401
        except Exception:
            return {"kind": kind, "available": False,
                    "note": "charting requires matplotlib (optional dependency)"}
        try:
            png = self._render(kind, since, ref, args)
        except Exception as exc:  # a bad render must not sink the tool
            log.exception("news_chart render failed")
            return {"kind": kind, "available": False, "note": f"render failed: {exc}"}
        return {
            "kind": kind, "window": window, "since": since, "as_of": as_of,
            "available": True, "mime": "image/png",
            "image_b64": base64.b64encode(png).decode("ascii"),
        }

    def _render(self, kind: str, since: int, ref: int,
                args: dict[str, Any]) -> bytes:
        import matplotlib.pyplot as plt
        fig, ax = plt.subplots(figsize=(8, 5), dpi=110)
        try:
            if kind == "graph":
                self._render_graph(ax, since, ref, args)
            elif kind == "volume":
                self._render_volume(ax, since, ref, args)
            elif kind == "timeline":
                self._render_timeline(ax, since, ref, args)
            elif kind == "map":
                self._render_map(ax, since, ref, args)
            elif kind == "state":
                self._render_state(ax, since, ref, args)
            buf = io.BytesIO()
            fig.tight_layout()
            fig.savefig(buf, format="png")
            return buf.getvalue()
        finally:
            plt.close(fig)

    def _events(self, since: int, ref: int, args: dict[str, Any]
                ) -> list[dict[str, Any]]:
        episode_id = args.get("episode_id")
        if episode_id:
            evs = self._ledger.events_for_episode(str(episode_id), as_of=ref)
            return [e for e in evs if e["observed_at"] >= since]
        return sorted(self._ledger.events_since(since=since, as_of=ref, limit=500),
                      key=lambda e: e["observed_at"])

    def _render_graph(self, ax, since, ref, args) -> None:
        import networkx as nx
        events = self._events(since, ref, args)[:_GRAPH_MAX_NODES]
        ids = [e["event_id"] for e in events]
        id_set = set(ids)
        rels = [r for r in self._ledger.relations_for(ids)
                if r["src_event_id"] in id_set and r["dst_event_id"] in id_set]
        g = nx.DiGraph()
        labels = {}
        episodes = sorted({e["episode_id"] for e in events})
        palette = _episode_colors(episodes)
        node_colors = []
        for e in events:
            g.add_node(e["event_id"])
            labels[e["event_id"]] = e["event_type"].split(".")[-1][:8]
            node_colors.append(palette.get(e["episode_id"], "#888888"))
        for r in rels:
            g.add_edge(r["src_event_id"], r["dst_event_id"],
                       rel=r["relation_type"])
        if g.number_of_nodes() == 0:
            ax.text(0.5, 0.5, "no events in window", ha="center", va="center")
            ax.axis("off")
            return
        pos = nx.spring_layout(g, seed=17, k=0.6)
        nx.draw_networkx_nodes(g, pos, ax=ax, node_color=node_colors,
                               node_size=420, alpha=0.9)
        nx.draw_networkx_edges(g, pos, ax=ax, edge_color="#555555",
                               arrows=True, alpha=0.6)
        nx.draw_networkx_labels(g, pos, labels=labels, ax=ax, font_size=7)
        ax.set_title(f"event graph — {len(events)} events, {len(rels)} relations")
        ax.axis("off")

    def _render_volume(self, ax, since, ref, args) -> None:
        events = self._events(since, ref, args)
        buckets: dict[int, int] = {}
        for e in events:
            day = e["observed_at"] // 86400
            buckets[day] = buckets.get(day, 0) + 1
        if not buckets:
            ax.text(0.5, 0.5, "no events in window", ha="center", va="center")
            ax.axis("off")
            return
        days = sorted(buckets)
        ax.bar([d - days[0] for d in days], [buckets[d] for d in days],
               color="#3b6ea5")
        ax.set_xlabel("day (relative)")
        ax.set_ylabel("events")
        ax.set_title("event volume")

    def _render_timeline(self, ax, since, ref, args) -> None:
        events = self._events(since, ref, args)
        episodes = sorted({e["episode_id"] for e in events})
        idx = {eid: i for i, eid in enumerate(episodes)}
        palette = _episode_colors(episodes)
        for e in events:
            ax.scatter((e["observed_at"] - since) / 86400.0,
                       idx.get(e["episode_id"], 0),
                       color=palette.get(e["episode_id"], "#888888"), s=40)
        ax.set_yticks(range(len(episodes)))
        ax.set_yticklabels([eid[:14] for eid in episodes], fontsize=7)
        ax.set_xlabel("day (relative)")
        ax.set_title("event timeline by episode")

    def _render_map(self, ax, since, ref, args) -> None:
        # No basemap dependency: a location-frequency bar is the honest,
        # deterministic stand-in (a real projection is out of scope here).
        events = self._events(since, ref, args)
        counts: dict[str, int] = {}
        for e in events:
            loc = (e["location"] or "").strip() or "—"
            counts[loc] = counts.get(loc, 0) + 1
        if not counts:
            ax.text(0.5, 0.5, "no located events", ha="center", va="center")
            ax.axis("off")
            return
        top = sorted(counts.items(), key=lambda kv: (-kv[1], kv[0]))[:12]
        ax.barh([k for k, _ in reversed(top)], [v for _, v in reversed(top)],
                color="#7a5195")
        ax.set_xlabel("events")
        ax.set_title("events by location")

    def _render_state(self, ax, since, ref, args) -> None:
        episode_id = args.get("episode_id")
        if not episode_id:
            ax.text(0.5, 0.5, "state chart needs args.episode_id",
                    ha="center", va="center")
            ax.axis("off")
            return
        states = self._ledger.episode_states(str(episode_id), since=since)
        if not states:
            ax.text(0.5, 0.5, "no state snapshots", ha="center", va="center")
            ax.axis("off")
            return
        xs = [(s["ts"] - since) / 86400.0 for s in states]
        ax.plot(xs, [s["intensity"] or 0 for s in states], label="intensity",
                marker="o", color="#ef5675")
        ax.plot(xs, [s["momentum"] or 0 for s in states], label="momentum",
                marker="s", color="#3b6ea5")
        ax.plot(xs, [s["actor_expansion"] or 0 for s in states],
                label="actors", marker="^", color="#ffa600")
        ax.set_xlabel("day (relative)")
        ax.set_title(f"episode state — {str(episode_id)[:20]}")
        ax.legend(fontsize=7)


def _episode_colors(episodes: list[str]) -> dict[str, str]:
    palette = ["#003f5c", "#58508d", "#bc5090", "#ff6361", "#ffa600",
               "#2f4b7c", "#665191", "#a05195", "#d45087", "#f95d6a"]
    return {eid: palette[i % len(palette)] for i, eid in enumerate(episodes)}


# --- served persona growth ------------------------------------------------

_EVENTS_PERSONA = (
    " You also have the event ledger. news_events returns the typed "
    "event/episode graph (atomic actor-action-target facts, the episodes "
    "grouping them, and typed relations like escalates/responds_to) as JSON; "
    "news_chart renders it as a PNG (kinds graph|volume|map|timeline|state). "
    "Use them to place a story inside the larger developing process it belongs "
    "to, and cite the episode when you do."
)


def _augment_persona(mcp: Any, fragment: str) -> None:
    """Append a module persona fragment to the served instructions, unless an
    instructions_file already replaced the compiled persona. Best-effort."""
    try:
        from ..mcp_server import _PERSONA
        current = mcp.instructions
        if current and _PERSONA in current and fragment not in current:
            mcp._mcp_server.instructions = current + fragment
    except Exception:  # pragma: no cover - persona is cosmetic
        log.debug("could not augment persona for events module", exc_info=True)


# --- FastMCP wiring -------------------------------------------------------

def register_event_tools(mcp: Any, ledger: Ledger, *,
                         clock: Callable[[], float] = time.time
                         ) -> EventsService:
    """Register ``news_events`` / ``news_chart`` on an already-built server."""
    service = EventsService(ledger, clock=clock)

    @mcp.tool(description="The typed event/episode graph as JSON: atomic events "
                          "(actor-action-target), the episodes grouping them, "
                          "and the typed directed relations (precedes, "
                          "responds_to, escalates, influence_hypothesis). "
                          "Optional since (unix seconds, default last week), "
                          "min_weight (drop events below N independent source "
                          "groups), episode_id, as_of (unix seconds) for the "
                          "graph as it stood at a past instant, and limit "
                          "(newest events, default 60).")
    async def news_events(since: Optional[int] = None, min_weight: int = 1,
                          episode_id: Optional[str] = None,
                          as_of: Optional[int] = None,
                          limit: int = _EVENTS_DEFAULT_LIMIT) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_events, since, min_weight, episode_id, as_of, limit)

    @mcp.tool(description="A deterministic PNG chart of the event ledger, "
                          "returned as base64 image_b64. kind is graph|volume|"
                          "map|timeline|state; window is day|week|month; args is "
                          "an object with per-kind extras (e.g. {\"episode_id\": "
                          "\"...\"} for state). Pass as_of (unix seconds) for the "
                          "view as of a past instant.")
    async def news_chart(kind: str = "graph", window: str = _DEFAULT_WINDOW,
                         args: Optional[dict[str, Any]] = None,
                         as_of: Optional[int] = None) -> dict[str, Any]:
        return await asyncio.to_thread(
            service.news_chart, kind, window, args, as_of)

    _augment_persona(mcp, _EVENTS_PERSONA)
    return service


__all__ = ["EventsService", "register_event_tools"]
