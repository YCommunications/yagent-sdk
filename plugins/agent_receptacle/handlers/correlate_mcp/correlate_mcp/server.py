# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""FastMCP server: correlate_mcp."""

from __future__ import annotations

import asyncio
import datetime as dt
import logging
import math
import os
import sys
import time
from typing import Any

from mcp.server.fastmcp import FastMCP

from .correlate import (
    CARResult,
    car as compute_car,
    combined_score,
    price_change_pct,
    sentiment_sign,
)
from .data import DataFetcher
from .sentiment import get_sentiment

_MIN_WINDOW = 1
_MAX_WINDOW = 168
_MIN_TOPK = 1
_MAX_TOPK = 10

# A bar this old means the upstream source is stale enough to call out.
_DEFAULT_INPUT_STALE_WARN_SEC = 900   # 15 min
# Below this |z| the headline doesn't show a meaningful post-event move;
# we drop it so the ranking isn't padded with non-reactions.
_MIN_RANKING_Z = 0.25


def _setup_logging() -> None:
    level = os.environ.get("CORRELATE_MCP_LOG_LEVEL", "INFO").upper()
    logging.basicConfig(
        level=level,
        format="%(asctime)s %(levelname)s correlate_mcp: %(message)s",
        stream=sys.stderr,
    )


def _now_iso() -> str:
    return (dt.datetime.now(dt.timezone.utc)
            .replace(microsecond=0).isoformat().replace("+00:00", "Z"))


def _iso(t: dt.datetime) -> str:
    return (t.astimezone(dt.timezone.utc)
            .replace(microsecond=0).isoformat().replace("+00:00", "Z"))


def _format_rationale(
    *,
    symbol: str,
    headline: str,
    car_pct: float,
    car_z: float,
    post_window_min: int,
    sentiment_polarity: str,
    sentiment_score: float,
    sign_agree: bool,
) -> str:
    """Deliberately formulaic so the LLM can quote it verbatim or
    paraphrase without inventing numbers. CAR-based — we no longer
    talk about Pearson r because the rank score isn't Pearson anymore."""
    if car_pct > 0.5:
        move = f"+{car_pct:.2f}%"
        direction = "rallied"
    elif car_pct < -0.5:
        move = f"{car_pct:.2f}%"
        direction = "sold off"
    else:
        move = f"{car_pct:+.2f}%"
        direction = "drifted"
    surprise = (
        "negligible" if abs(car_z) < 0.5 else
        "modest"     if abs(car_z) < 1.5 else
        "large"
    )
    if sentiment_polarity == "neutral":
        sent_phrase = "neutral-sentiment"
    else:
        sent_phrase = f"{sentiment_polarity} ({sentiment_score:.2f})"
    agree = "consistent with" if sign_agree else "against"
    return (
        f"{symbol} {direction} {move} in the {post_window_min}m after the "
        f"{sent_phrase} headline ({surprise} z={car_z:+.2f}); price move "
        f"{agree} sentiment."
    )


def _newest_bar_age_seconds(bars: list, now: dt.datetime) -> int | None:
    if not bars:
        return None
    last = bars[-1].ts
    return max(0, int((now - last).total_seconds()))


def build_server() -> FastMCP:
    _setup_logging()
    log = logging.getLogger("correlate_mcp")

    server = FastMCP(
        name="correlate_mcp",
        instructions=(
            "Given a symbol and a recent time window, returns the news items "
            "with the largest post-headline abnormal price moves, ranked by "
            "event-study z-score and weighted by sentiment-sign agreement. "
            "Use to answer 'why did X move?'. Surface co-occurrence, not "
            "causation. Each response carries `input_stale_seconds` for the "
            "newest price bar and a `warnings` list when the inputs are old."
        ),
    )

    fetcher = DataFetcher()
    sentiment = get_sentiment()
    log.info("sentiment backend: %s", sentiment.name)

    padding = int(os.environ.get("CORRELATE_PADDING_HOURS", "2"))
    cache_ttl = float(os.environ.get("CORRELATE_CACHE_TTL_SEC", "60"))
    stale_warn_sec = int(os.environ.get(
        "CORRELATE_INPUT_STALE_WARN_SEC", str(_DEFAULT_INPUT_STALE_WARN_SEC)
    ))
    post_min = int(os.environ.get("CORRELATE_POST_WINDOW_MIN", "120"))
    pre_min = int(os.environ.get("CORRELATE_PRE_WINDOW_MIN", "240"))

    result_cache: dict[tuple[str, int, int], tuple[float, dict[str, Any]]] = {}
    cache_mu = asyncio.Lock()

    @server.tool(
        name="explain",
        description=(
            "Given a symbol and a recent time window, return news items "
            "with the largest post-headline abnormal price moves "
            "(CAR z-score), weighted by sentiment-sign agreement, plus a "
            "rationale per item."
        ),
    )
    async def explain(
        symbol: str, window_hours: int = 6, top_k: int = 3
    ) -> dict[str, Any]:
        if not isinstance(symbol, str) or not symbol.strip():
            raise ValueError("symbol must be a non-empty string")
        if not (_MIN_WINDOW <= window_hours <= _MAX_WINDOW):
            raise ValueError(f"window_hours must be in [{_MIN_WINDOW},{_MAX_WINDOW}]")
        if not (_MIN_TOPK <= top_k <= _MAX_TOPK):
            raise ValueError(f"top_k must be in [{_MIN_TOPK},{_MAX_TOPK}]")
        sym = symbol.upper()
        key = (sym, window_hours, top_k)

        async with cache_mu:
            hit = result_cache.get(key)
            if hit and time.monotonic() - hit[0] < cache_ttl:
                cached = dict(hit[1])
                cached["stale_seconds"] = int(time.monotonic() - hit[0])
                return cached

        warnings: list[str] = []
        try:
            bars = await fetcher.fetch_bars(symbol, window_hours, padding)
        except Exception as e:
            return {
                "symbol": sym, "window_hours": window_hours,
                "error": f"price fetch failed: {e}",
                "model": sentiment.name, "as_of": _now_iso(),
            }

        now = dt.datetime.now(dt.timezone.utc)
        input_stale_seconds = _newest_bar_age_seconds(bars, now)
        if input_stale_seconds is not None and input_stale_seconds > stale_warn_sec:
            warnings.append(
                f"price bars look stale (newest is {input_stale_seconds}s old; "
                f"threshold {stale_warn_sec}s) — verify with a fresh snapshot"
            )

        window_start = now - dt.timedelta(hours=window_hours)
        window_bars = [b for b in bars if b.ts >= window_start] or bars
        pct = price_change_pct(window_bars)

        try:
            items = await fetcher.fetch_news(symbol, since_hours=window_hours + padding)
        except Exception as e:
            warnings.append(f"news fetch: {e}")
            items = []
        if not items and not warnings:
            warnings.append("no news items found in window")

        scored: list[tuple[float, dict[str, Any]]] = []
        for it in items:
            car_result: CARResult = compute_car(
                it, bars,
                pre_window_min=pre_min,
                post_window_min=post_min,
            )
            text = it.headline if not it.summary else f"{it.headline}. {it.summary}"
            s = await asyncio.to_thread(sentiment.score_text, text)
            score = combined_score(
                car_result,
                sentiment_polarity=s.polarity,
                sentiment_score=s.score,
            )
            sign_agree = (
                sentiment_sign(s.polarity) != 0
                and (sentiment_sign(s.polarity) == (1 if car_result.car_pct > 0 else -1 if car_result.car_pct < 0 else 0))
            )
            scored.append((score, {
                "headline": it.headline,
                "source":   it.source,
                "url":      it.url,
                "ts":       _iso(it.ts),
                "sentiment": {"polarity": s.polarity,
                              "score": round(s.score, 4),
                              "backend": s.backend},
                "event_study": {
                    "car_pct":         round(car_result.car_pct, 4),
                    "car_zscore":      round(car_result.car_zscore, 4),
                    "post_window_min": car_result.post_window_min,
                    "pre_window_min":  car_result.pre_window_min,
                    "bars_used":       car_result.bars_used,
                    "sign_agree":      bool(sign_agree),
                },
                "score":     round(score, 4),
                "rationale": _format_rationale(
                    symbol=sym,
                    headline=it.headline,
                    car_pct=car_result.car_pct,
                    car_z=car_result.car_zscore,
                    post_window_min=car_result.post_window_min,
                    sentiment_polarity=s.polarity,
                    sentiment_score=s.score,
                    sign_agree=sign_agree,
                ),
            }))
        # Drop items that didn't actually move price meaningfully — they
        # would otherwise pad the ranking with zero-signal headlines.
        meaningful = [t for t in scored
                      if abs(t[1]["event_study"]["car_zscore"]) >= _MIN_RANKING_Z]
        meaningful.sort(key=lambda t: t[0], reverse=True)
        top = [d for _, d in meaningful[:top_k]]
        if not top and scored:
            warnings.append(
                f"no headline produced |z| ≥ {_MIN_RANKING_Z}; "
                f"window price move ({pct:+.2f}%) may be drift, not news-driven"
            )

        result = {
            "symbol":               sym,
            "window_hours":         window_hours,
            "price_change_pct":     round(pct, 4),
            "items":                top,
            "model":                f"{sentiment.name}@{dt.datetime.now(dt.timezone.utc).strftime('%Y-%m-%d')}",
            "as_of":                _now_iso(),
            "stale_seconds":        0,
            "input_stale_seconds":  input_stale_seconds,
            "warnings":             warnings,
        }
        async with cache_mu:
            result_cache[key] = (time.monotonic(), dict(result))
        return result

    return server


def main() -> None:
    build_server().run()


if __name__ == "__main__":
    main()
