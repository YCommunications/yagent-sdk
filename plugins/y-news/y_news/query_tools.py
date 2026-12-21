# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Query module — the richer read surface. **OPTIONAL.**

Not part of the initial build. The core tool surface
(``news_status`` / ``news_headlines`` / ``news_wait_alert`` / ``news_watch``)
already covers the hard requirements; this module layers on the deeper
query/presentation tools, registered onto the *same* FastMCP server behind the
``modules.query`` config flag. Nothing in the core imports it, and an absent file
(or an off flag) just means the tools are never advertised — ``main`` guards
the import.

Three tools, all **pure views over the existing tables** (``article`` /
``story`` / ``summary`` + its FTS5 index) — no new schema, no LLM:

* ``news_search`` — FTS5 relevance search over the stored English summaries,
  with time/region narrowing (a deeper cut of the archive than
  ``news_headlines`` filters give).
* ``news_story`` — one story in full: the article timeline, every contributing
  source, and the summary revision history. Graph neighbours arrive only with
  the events module.
* ``news_digest`` — the top stories of the last hour/day/week grouped by topic;
  one call for "what happened today".

**``as_of`` from day one**. Every tool here takes an optional
``as_of`` unix cutoff and then serves only rows written by that instant (the
summary write-clock ``ts`` for summaries, ``fetched`` for articles — both our
own monotonic clock, never a retroactive feed ``published``). Omitted = now, so
interactive use is unchanged. It is not query sugar: it is the temporal-leakage
guard the forecasting module backtests against, and building it in now costs
a parameter instead of an audit of every query path later.

Same two-layer shape as :mod:`y_news.mcp_server`: a plain :class:`QueryService`
holding sync, dict-returning methods (unit-testable with no MCP/HTTP), and
:func:`register_query_tools` wrapping them as thread-offloaded FastMCP tools.
"""

from __future__ import annotations

import asyncio
import heapq
import json
import logging
import time
from typing import Any, Callable, Optional

from . import budget
from .sources import format_news_time

log = logging.getLogger("y_news.query")

# Digest windows. Anything else clamps to "day" (a typo can't ask for an
# unbounded scan). Ordered so the tool description can list them.
_PERIOD_SECS: dict[str, int] = {"hour": 3600, "day": 86400, "week": 604800}
_DEFAULT_PERIOD = "day"

_SEVERITY_RANK = {"info": 0, "warning": 1, "critical": 2}

# How many stories to keep per topic bucket / in the cross-topic "top" list, so
# a busy day still returns one narratable page rather than the whole archive.
# Both are ceilings: the context budget (y_news.budget) decides how many topic
# references actually fit (news_digest hands them out by coverage).
_DIGEST_PER_TOPIC = 8
_DIGEST_TOP = 12
_DIGEST_SCAN = 400  # window rows ranked in Python before capping
# Articles news_story reads for one story (7-day raw retention keeps even a
# war story's cluster well under this).
_STORY_SCAN = 5000
# Fields of a top story the digest leaves out: the roundup narrates headline +
# summary, and news_story(story_id) has the rest. `entities` alone was ~20% of
# every story's bytes.
_DIGEST_DROP_FIELDS = ("entities", "first_seen")
# A topic bucket lists short references, not whole stories: the same story sits
# under every one of its topics, and full copies made the day digest ~210 KB.
_DIGEST_REF_FIELDS = ("story_id", "headline_en", "severity", "source_count",
                      "url", "published_at")
# Slack kept below the budget so the safety-net fit() never has to trim.
_DIGEST_SLACK = 800


def _as_list(value: Any) -> list[str]:
    """Decode a JSON-list column (entities/topics/sources) to list[str],
    tolerant of NULL, a bare scalar, or an already-decoded list."""
    if value is None:
        return []
    if isinstance(value, list):
        return [str(v) for v in value]
    try:
        data = json.loads(value)
    except (json.JSONDecodeError, ValueError, TypeError):
        return []
    return [str(v) for v in data] if isinstance(data, list) else []


# Provenance markers the pipeline stuffs into the summary ``topics`` column
# when it cannot classify — notably ``machine_translation:none`` on the
# raw-title fallback path, which is the *only* path while bridge sampling
# is pending. They are provenance, not topics: surfaced as a topic they collapse
# every story in ``news_digest`` under one meaningless bucket and leak an
# internal marker into narration. Strip them from the topic surface and expose
# the flag separately.
_TOPIC_MARKER_KEYS = frozenset({"machine_translation"})


def _split_topics(raw: Any) -> tuple[list[str], dict[str, str]]:
    """Partition a raw ``topics`` list into real topics and ``key:value``
    provenance markers (see :data:`_TOPIC_MARKER_KEYS`)."""
    topics: list[str] = []
    markers: dict[str, str] = {}
    for item in _as_list(raw):
        key, sep, val = item.partition(":")
        if sep and key in _TOPIC_MARKER_KEYS:
            markers[key] = val
        else:
            topics.append(item)
    return topics, markers


def _coerce_ts(value: Any) -> Optional[int]:
    """Accept a unix cutoff as int/float/numeric-string; None/blank/garbage →
    None (i.e. no bound), so a stray arg never narrows to nothing silently."""
    if value is None or value == "":
        return None
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


class QueryService:
    """Read tools over the archive. Holds the store; returns plain dicts."""

    def __init__(self, store: Any, *, clock: Callable[[], float] = time.time,
                 result_max_bytes: Optional[int] = None):
        self._store = store
        self._clock = clock
        # Byte budget of one result (None = the process-wide y_news.budget).
        self._max_bytes = result_max_bytes

    def _limit(self) -> int:
        return (self._max_bytes if self._max_bytes is not None
                else budget.max_bytes())

    # -- news_search ------------------------------------------------------
    def news_search(self, query: str, since: Optional[int] = None,
                    until: Optional[int] = None, region: Optional[str] = None,
                    limit: int = 20,
                    as_of: Optional[int] = None) -> dict[str, Any]:
        """Relevance search over the stored English summaries.

        ``query`` is free text (FTS5 phrase match; a LIKE scan when the SQLite
        build lacks FTS5). ``since``/``until`` bound the summary write-time,
        ``region`` limits to stories touching an ISO region, ``as_of`` caps to
        what was on record at a past instant. Each hit carries a citable
        ``url`` (the story's most-recent article link) and that article's
        date and time, ``published_at``.
        """
        q = str(query or "").strip()
        since = _coerce_ts(since)
        until = _coerce_ts(until)
        as_of = _coerce_ts(as_of)
        limit = max(1, min(int(limit), 100))
        region = str(region).strip() if region else None
        if not q:
            return {"query": q, "since": since, "until": until,
                    "region": region, "as_of": as_of, "limit": limit,
                    "count": 0, "results": [], "note": "empty query"}
        rows = self._store.search_summaries(
            q, since=since, until=until, region=region, limit=limit,
            as_of=as_of)
        cites = self._store.story_citations(
            [r["story_id"] for r in rows], as_of=as_of)
        results = [self._shape_summary(r, cites.get(r["story_id"]))
                   for r in rows]
        # Ranked best-first, so a trim drops the least relevant hits; `count`
        # stays what matched so the model knows more exist.
        return budget.fit(
            {"query": q, "since": since, "until": until, "region": region,
             "as_of": as_of, "limit": limit, "count": len(results),
             "results": results}, self._limit())

    # -- news_story -------------------------------------------------------
    def news_story(self, story_id: str,
                   as_of: Optional[int] = None) -> dict[str, Any]:
        """One story in full: the source-ordered article timeline, the distinct
        contributing sources, and the summary revision history.

        ``as_of`` reconstructs the story as it stood at a past instant (articles
        ``fetched <=`` and summaries written ``<=`` the cutoff). A story with no
        material by then reports ``found: false`` — it did not yet exist.
        """
        sid = str(story_id or "").strip()
        as_of = _coerce_ts(as_of)
        if not sid:
            raise ValueError("news_story requires a story_id")
        story = self._store.get_story(sid)
        # Every article, not the store's 200-oldest default: the counts and
        # `sources` need them all, and the timeline must reach the latest
        # report. The context budget then picks what is shown (below).
        articles = self._store.articles_for_story(sid, as_of=as_of,
                                                  limit=_STORY_SCAN)
        summaries = self._store.summaries_for_story(sid, as_of=as_of)
        if story is None and not articles and not summaries:
            return {"found": False, "story_id": sid, "as_of": as_of}

        timeline = [self._shape_article(a) for a in articles]
        sources = sorted({a["source"] for a in timeline if a["source"]})
        url = None
        cite = None
        for art in reversed(timeline):  # newest with a link, for citation
            if art["url"]:
                url = art["url"]
                cite = {"url": url, "published_at": art["published_at"]}
                break
        latest = (self._shape_summary(summaries[-1], cite) if summaries
                  else None)
        # A long-running story has hundreds of articles and revisions. Counts
        # and `sources` above are computed from everything; if the lists do not
        # fit, the timeline keeps its first reports and its latest (the middle
        # goes) and the revision history keeps the newest.
        return budget.fit({
            "found": True, "story_id": sid, "as_of": as_of,
            "story": self._shape_story(story) if story is not None else None,
            "latest_summary": latest,
            "summaries": [self._shape_summary(s) for s in summaries],
            "timeline": timeline,
            "sources": sources,
            "article_count": len(timeline),
            "source_count": len(sources),
            "url": url,
            # The typed event/episode graph (news_events) and its neighbours
            # arrive only with the events module; absent here by design.
            "graph_neighbors": None,
        }, self._limit(), keep={"timeline": budget.ENDS,
                                "summaries": budget.TAIL})

    # -- news_digest ------------------------------------------------------
    def news_digest(self, period: str = _DEFAULT_PERIOD,
                    as_of: Optional[int] = None) -> dict[str, Any]:
        """Top stories of the last hour/day/week grouped by topic.

        The window ends at ``as_of`` (or now) and spans back one ``period``.
        Each story appears once, at its latest known summary; a story with no
        topics falls under ``"general"``. Topics are ordered by story count,
        stories within each by severity then corroboration.

        Sized to the context budget rather than cut after the fact: ``top``
        carries the leading stories in full (compact), and each topic bucket
        lists short references (``_DIGEST_REF_FIELDS``), handed out in
        proportion to each topic's coverage until the budget is spent.
        ``count`` is the bucket's shown references, ``total`` the stories it
        has in the window; ``topics_omitted`` and the ``note`` say what did
        not fit.
        """
        key = str(period or "").strip().lower()
        if key not in _PERIOD_SECS:
            key = _DEFAULT_PERIOD
        as_of = _coerce_ts(as_of)
        ref = as_of if as_of is not None else int(self._clock())
        since = ref - _PERIOD_SECS[key]
        rows = self._store.recent_summaries(
            since=since, until=ref, as_of=as_of, limit=_DIGEST_SCAN)
        cites = self._store.story_citations(
            [r["story_id"] for r in rows], as_of=as_of)
        stories = [self._shape_summary(r, cites.get(r["story_id"]))
                   for r in rows]
        stories.sort(key=self._rank_key, reverse=True)

        buckets: dict[str, list[dict[str, Any]]] = {}
        for story in stories:
            for topic in (story["topics"] or ["general"]):
                buckets.setdefault(topic, []).append(story)
        # Most-covered topics first; stable by name on a tie.
        order = sorted(buckets, key=lambda t: (-len(buckets[t]), t))

        top = [{k: v for k, v in story.items()
                if k not in _DIGEST_DROP_FIELDS}
               for story in stories[:_DIGEST_TOP]]
        out: dict[str, Any] = {
            "period": key, "since": since, "until": ref, "as_of": as_of,
            "story_count": len(stories), "top": top, "topics": [],
        }
        limit = self._limit()
        room = limit - budget.size(out) - _DIGEST_SLACK
        while top and room < 0:
            # Only a tiny budget gets here: the fixed part alone is over it.
            top.pop()
            room = limit - budget.size(out) - _DIGEST_SLACK

        # Slots go out proportionally to coverage (D'Hondt): a topic's next
        # reference is worth total/(shown+1), so a 64-story topic gets depth
        # before a 2-story topic gets its first line, and a long tail of tiny
        # topics only appears while room remains.
        shown: dict[str, list[dict[str, Any]]] = {t: [] for t in order}
        seats = [(-len(buckets[t]), i, t) for i, t in enumerate(order)]
        heapq.heapify(seats)
        full = False
        while seats:
            _, i, topic = heapq.heappop(seats)
            rank = len(shown[topic])
            ref = {k: buckets[topic][rank].get(k) for k in _DIGEST_REF_FIELDS}
            cost = budget.size(ref) + 1
            if not rank:
                # The bucket's own envelope: topic/count/total/stories.
                cost += budget.size({"topic": topic, "count": 0, "total": 0,
                                     "stories": []}) + 1
            if cost > room:
                full = True
                break
            shown[topic].append(ref)
            room -= cost
            if rank + 1 < min(_DIGEST_PER_TOPIC, len(buckets[topic])):
                heapq.heappush(
                    seats, (-len(buckets[topic]) / (rank + 2), i, topic))
        out["topics"] = [{"topic": t, "count": len(shown[t]),
                          "total": len(buckets[t]), "stories": shown[t]}
                         for t in order if shown[t]]
        left_topics = len(order) - len(out["topics"])
        if full:  # at least one reference did not fit
            out["topics_omitted"] = left_topics
            out["note"] = (
                f"Sized to the model's context: {len(out['topics'])} of "
                f"{len(order)} topics shown (the most-covered; bigger topics "
                "list more stories, `total` is each topic's full count)"
                + (f"; {left_topics} smaller topics left out" if left_topics
                   else "")
                + ". Say so if the user wants everything; news_search with "
                "the topic as query, or a shorter period, covers the rest.")
        return budget.fit(out, limit)

    # -- shaping helpers --------------------------------------------------
    @staticmethod
    def _rank_key(story: dict[str, Any]) -> tuple[int, int, int]:
        return (_SEVERITY_RANK.get(story.get("severity") or "info", 0),
                int(story.get("source_count") or 0),
                int(story.get("ts") or 0))

    @staticmethod
    def _shape_summary(row: Any, cite: Optional[dict[str, Any]] = None
                       ) -> dict[str, Any]:
        """``cite`` is the story's cited article (``Store.story_citations``):
        its link and that article's date and time, which the agent reports
        with the story."""
        cite = cite or {}
        topics, markers = _split_topics(row["topics"])
        shaped = {
            "story_id": row["story_id"],
            "ts": row["ts"],
            "headline_en": row["headline_en"],
            "summary_en": row["summary_en"],
            "severity": row["severity"],
            "entities": _as_list(row["entities"]),
            "topics": topics,
            "sources": _as_list(row["sources"]),
            "source_count": row["source_count"],
            "first_seen": row["first_seen"],
            "url": cite.get("url"),
            "published_at": cite.get("published_at"),
        }
        # e.g. {"machine_translation": "none"} on an untranslated raw-title
        # fallback — provenance the agent can cite, kept off the topic surface.
        if markers:
            shaped["markers"] = markers
        return shaped

    @staticmethod
    def _shape_article(row: Any) -> dict[str, Any]:
        return {
            "id": row["id"],
            "title": row["title"],
            "headline_en": row["headline_en"],
            "url": row["url"],
            "source": row["source"],
            "region": row["region"],
            "language": row["language"],
            "severity": row["severity"],
            "published": row["published"],
            "published_at": format_news_time(row["published"],
                                             row["published_date_only"]),
            "fetched": row["fetched"],
        }

    @staticmethod
    def _shape_story(row: Any) -> dict[str, Any]:
        return {
            "story_id": row["story_id"],
            "first_ts": row["first_ts"],
            "last_ts": row["last_ts"],
            "article_count": row["article_count"],
            "source_count": row["source_count"],
            "top_entities": _as_list(row["top_entities"]),
            "status": row["status"],
        }


# --- persona growth -------------------------------------------------------

# Appended to the served persona only when the module is enabled:
# "prefer news_search for 'what happened'-style questions; cite urls; offer
# news_watch on standing interest". Kept a single paragraph so it splices onto
# the compiled _PERSONA cleanly.
_QUERY_PERSONA = (
    " You also have the query module. Prefer news_search (FTS over the stored "
    "English summary archive) for \"what happened\" / \"any news about X\" "
    "questions — it matches individual words, so it is the right tool for "
    "multi-word subjects like 'iran war'; strip filler words from the query "
    "and cite the returned url with its published_at date and time. Use "
    "news_story(story_id) for the full "
    "timeline, sources, and summary history of one story, and news_digest("
    "period=hour|day|week) for a topic-grouped roundup — one call for \"what "
    "happened today\". Pass as_of to ask what was known at a past instant. When "
    "the user shows standing interest in a subject, offer news_watch."
)


def _augment_persona(mcp: Any) -> None:
    """Splice :data:`_QUERY_PERSONA` onto the served instructions, unless an
    ``instructions_file`` already overrode the compiled persona (: the
    persona grows with the module but stays overridable). Best-effort — a
    failure here must not stop the tools registering."""
    try:
        from .mcp_server import _PERSONA
        current = mcp.instructions
        if current == _PERSONA:  # not overridden by a file — grow it
            mcp._mcp_server.instructions = _PERSONA + _QUERY_PERSONA
    except Exception:  # pragma: no cover - persona is cosmetic
        log.debug("could not augment persona for query module", exc_info=True)


# --- FastMCP wiring -------------------------------------------------------

def register_query_tools(mcp: Any, service: Any, store: Any, *,
                         clock: Callable[[], float] = time.time) -> QueryService:
    """Register ``news_search`` / ``news_story`` / ``news_digest`` onto an
    already-built FastMCP server (called from ``main`` behind
    ``modules.query``).

    Each wrapper offloads its synchronous :class:`QueryService` method to a
    worker thread — the store hands each thread its own reader connection under
    WAL, so a slow archive scan never stalls the loop and concurrent reads run
    in parallel, exactly like the core ``news_headlines`` wrapper. Returns the
    :class:`QueryService` for tests. ``service`` is accepted for symmetry with
    the core wiring; the query tools read only the store.
    """
    qs = QueryService(store, clock=clock)

    @mcp.tool(description="Relevance search over the stored English news "
                          "summaries (deeper than news_headlines filters). "
                          "query is free text; optionally narrow by since/until "
                          "(unix seconds, summary write-time), region (ISO "
                          "code), and limit. Pass as_of (unix seconds) to search "
                          "only what was on record at a past instant. Each hit "
                          "includes a citable url and its published_at date "
                          "and time.")
    async def news_search(query: str, since: Optional[int] = None,
                          until: Optional[int] = None,
                          region: Optional[str] = None, limit: int = 20,
                          as_of: Optional[int] = None) -> dict[str, Any]:
        return await asyncio.to_thread(
            qs.news_search, query, since, until, region, limit, as_of)

    @mcp.tool(description="One story in full: the source-ordered article "
                          "timeline, every contributing source, and the summary "
                          "revision history for a story_id (from a headline/"
                          "search/alert result). Pass as_of (unix seconds) to "
                          "reconstruct the story as it stood at a past instant.")
    async def news_story(story_id: str,
                         as_of: Optional[int] = None) -> dict[str, Any]:
        return await asyncio.to_thread(qs.news_story, story_id, as_of)

    @mcp.tool(description="Top stories of the last period grouped by topic — one "
                          "call for 'what happened today'. period is hour|day|"
                          "week (default day). Pass as_of (unix seconds) for the "
                          "digest as of a past instant.")
    async def news_digest(period: str = _DEFAULT_PERIOD,
                          as_of: Optional[int] = None) -> dict[str, Any]:
        return await asyncio.to_thread(qs.news_digest, period, as_of)

    _augment_persona(mcp)
    return qs


__all__ = ["QueryService", "register_query_tools"]
