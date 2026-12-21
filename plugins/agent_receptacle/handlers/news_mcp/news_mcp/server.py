# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""FastMCP server: news_mcp.

Tool `fetch(symbols, since_hours, max_items)` -> {items, as_of, warnings}.

Per-symbol relevance is keyword-based — the fetcher returns every item
from the per-symbol feed set, and server.py filters to items whose
title or summary mention any of news_mcp.aliases.keywords_for(symbol).
"""

from __future__ import annotations

import datetime as dt
import logging
import os
import sys
from typing import Any

from mcp.server.fastmcp import FastMCP

from .aliases import keywords_for
from .dispatch import feeds_for
from .feeds import FeedItem, RSSFetcher

_MAX_SYMBOLS = 16
_MIN_SINCE = 1
_MAX_SINCE = 168     # 7 days
_MIN_ITEMS = 1
_MAX_ITEMS = 50


def _now_utc() -> dt.datetime:
    return dt.datetime.now(dt.timezone.utc)


def _iso_utc(t: dt.datetime) -> str:
    return (t.astimezone(dt.timezone.utc)
            .replace(microsecond=0).isoformat().replace("+00:00", "Z"))


def _setup_logging() -> None:
    level = os.environ.get("NEWS_MCP_LOG_LEVEL", "INFO").upper()
    logging.basicConfig(
        level=level,
        format="%(asctime)s %(levelname)s news_mcp: %(message)s",
        stream=sys.stderr,
    )


def _validate(symbols: list[str], since_hours: int, max_items: int) -> None:
    if not isinstance(symbols, list) or not symbols:
        raise ValueError("symbols must be a non-empty array")
    if len(symbols) > _MAX_SYMBOLS:
        raise ValueError(f"symbols may contain at most {_MAX_SYMBOLS} items")
    for s in symbols:
        if not isinstance(s, str) or not s.strip():
            raise ValueError("every symbol must be a non-empty string")
    if not (_MIN_SINCE <= since_hours <= _MAX_SINCE):
        raise ValueError(f"since_hours must be in [{_MIN_SINCE}, {_MAX_SINCE}]")
    if not (_MIN_ITEMS <= max_items <= _MAX_ITEMS):
        raise ValueError(f"max_items must be in [{_MIN_ITEMS}, {_MAX_ITEMS}]")


def _matches(item: FeedItem, keywords: list[str]) -> bool:
    hay = f"{item.title}\n{item.summary}".lower()
    return any(k in hay for k in keywords)


def build_server() -> FastMCP:
    _setup_logging()
    log = logging.getLogger("news_mcp")

    server = FastMCP(
        name="news_mcp",
        instructions=(
            "Returns recent news headlines relevant to one or more market "
            "symbols, drawn from a curated RSS feed list (Seeking Alpha, CoinDesk, "
            "Cointelegraph, plus Yahoo Finance per-ticker headlines). Use to ground "
            "any claim about WHY a price moved; always cite the source URL."
        ),
    )
    fetcher = RSSFetcher()

    @server.tool(
        name="fetch",
        description=(
            "Pull recent headlines relevant to a symbol set. Returns items "
            "with title, source, URL, summary, and ts. Always cite the "
            "source URL in your reply."
        ),
    )
    async def fetch(
        symbols: list[str],
        since_hours: int = 24,
        max_items: int = 10,
    ) -> dict[str, Any]:
        _validate(symbols, since_hours, max_items)

        feed_urls = feeds_for(symbols)
        results = await fetcher.fetch_many(feed_urls)

        warnings: list[str] = []
        all_items: list[FeedItem] = []
        for url, val in results.items():
            if isinstance(val, Exception):
                warnings.append(f"{url}: {val}")
            else:
                all_items.extend(val)

        cutoff = _now_utc() - dt.timedelta(hours=since_hours)
        # `max_items` is a TOTAL cap (1..50), not per-symbol.
        # Tag each matching item with the first requested symbol it mentions,
        # then a single dedupe+sort+cap pass over the flat list. With mixed
        # inputs (e.g. ["BTC","SPY"]) a single chatty symbol can dominate;
        # callers wanting fairness should make per-symbol calls.
        tagged: list[tuple[FeedItem, str]] = []
        for it in all_items:
            if it.ts < cutoff:
                continue
            for sym in symbols:
                if _matches(it, keywords_for(sym)):
                    tagged.append((it, sym.upper()))
                    break   # one symbol tag per item; matches plan's flat shape

        seen_keys: set[str] = set()
        unique: list[tuple[FeedItem, str]] = []
        for it, sym_u in tagged:
            key = it.link or it.title
            if key in seen_keys:
                continue
            seen_keys.add(key)
            unique.append((it, sym_u))
        unique.sort(key=lambda pair: pair[0].ts, reverse=True)

        out: list[dict[str, Any]] = []
        for it, sym_u in unique[:max_items]:
            out.append({
                "ts":       _iso_utc(it.ts),
                "symbol":   sym_u,
                "headline": it.title,
                "source":   it.source,
                "url":      it.link,
                "summary":  it.summary,
            })

        return {
            "items": out,
            "as_of": _iso_utc(_now_utc()),
            "warnings": warnings,
        }

    return server


def main() -> None:
    build_server().run()


if __name__ == "__main__":
    main()
