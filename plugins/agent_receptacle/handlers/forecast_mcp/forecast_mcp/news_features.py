# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Optional news-derived features for forecast_mcp.

Handlers README §"No global state across servers" — each MCP server is
its own process. But forecast_mcp and correlate_mcp share the *same*
library code (news_mcp.feeds, correlate_mcp.sentiment, correlate_mcp.correlate)
via the launcher's sys.path injection. Importing those libraries here
gives us correlate's logic without an in-process state hand-off and
without rolling our own duplicate.

The story we want for the Analyst:

    "BTC up next 24h, confidence 0.42 — driven by momentum + a positive
     ETF-inflow headline that already moved price +1.8%."

To narrate that honestly we need (1) the top "why" headline and its
post-event move, and (2) a small drift adjustment so the forecast
*actually* reflects the news, not just that the LLM mentioned it.

This module is loaded lazily and gated by FORECAST_NEWS_FEATURES. When
the gate is off, or any import fails, callers get None back and the
existing naive/Prophet behaviour is preserved.
"""

from __future__ import annotations

import asyncio
import datetime as dt
import logging
import os
import threading
from dataclasses import dataclass

log = logging.getLogger("forecast_mcp.news_features")


@dataclass(frozen=True)
class TopHeadline:
    headline: str
    source: str
    url: str
    ts_iso: str
    sentiment_polarity: str   # positive | negative | neutral
    sentiment_score: float    # in [0, 1], sign already in polarity
    car_pct: float
    car_zscore: float
    sign_agree: bool


@dataclass(frozen=True)
class NewsFeature:
    """Aggregated news context for a forecast call.

    `signed_sentiment` is the mean of (polarity_sign * score) across the
    last N items, in [-1, 1]. The naive backend can map this into a
    small drift-adjustment so the forecast reflects sentiment, not just
    the LLM's narration.
    """
    top: TopHeadline | None
    signed_sentiment: float
    n_items: int
    backend: str    # what scored `top`, e.g. "finbert" or "lexicon-fallback(loading)"


def enabled() -> bool:
    return os.environ.get("FORECAST_NEWS_FEATURES", "0").strip().lower() in (
        "1", "true", "yes", "on"
    )


_shared: tuple | None = None
_shared_mu = threading.Lock()


def _shared_sources() -> tuple:
    """The data fetcher and the sentiment model, created once per process.

    FinBERT loads on a background thread, so a new instance for every forecast
    would start loading again each time and never be ready. The fetcher keeps
    its HTTP connections and recent prices and feeds.
    """
    global _shared
    with _shared_mu:
        if _shared is None:
            # These resolve only when the launcher has put the sibling handler
            # directories on sys.path (forecast_mcp's launcher does).
            from correlate_mcp.data import DataFetcher  # type: ignore
            from correlate_mcp.sentiment import get_sentiment  # type: ignore
            _shared = (DataFetcher(), get_sentiment())
        return _shared


def prewarm() -> None:
    """Start loading the sentiment model before the first forecast needs it."""
    if not enabled():
        return
    try:
        _shared_sources()
    except Exception as e:  # noqa: BLE001 - optional, never fatal
        log.warning("news features unavailable: %s", e)


async def fetch_feature(
    symbol: str,
    *,
    window_hours: int = 24,
    padding_hours: int = 2,
    pre_min: int = 240,
    post_min: int = 120,
) -> NewsFeature | None:
    """Returns None when the gate is off or any optional dependency is
    missing. Never raises — the forecast path must remain robust.
    """
    if not enabled():
        return None
    try:
        from correlate_mcp.correlate import car as compute_car, combined_score, sentiment_sign
        fetcher, sentiment = await asyncio.to_thread(_shared_sources)
    except Exception as e:
        log.warning("news features unavailable: %s", e)
        return None

    try:
        bars = await fetcher.fetch_bars(symbol, window_hours, padding_hours)
    except Exception as e:
        log.info("news features: bars fetch failed for %s: %s", symbol, e)
        return None
    try:
        items = await fetcher.fetch_news(symbol, since_hours=window_hours + padding_hours)
    except Exception as e:
        log.info("news features: news fetch failed for %s: %s", symbol, e)
        items = []
    if not items:
        return NewsFeature(top=None, signed_sentiment=0.0, n_items=0,
                           backend=sentiment.name)

    scored: list[tuple[float, TopHeadline, str]] = []
    signed: list[tuple[dt.datetime, float]] = []    # (time, signed score) per item
    for it in items:
        text = it.headline if not it.summary else f"{it.headline}. {it.summary}"
        try:
            # On a thread: FinBERT takes long enough to hold up other calls,
            # and the caller's timeout applies only between awaits.
            s = await asyncio.to_thread(sentiment.score_text, text)
        except Exception:
            continue
        car_result = compute_car(it, bars, pre_window_min=pre_min, post_window_min=post_min)
        score = combined_score(
            car_result,
            sentiment_polarity=s.polarity,
            sentiment_score=s.score,
        )
        s_sign = sentiment_sign(s.polarity)
        car_sign = 1 if car_result.car_pct > 0 else -1 if car_result.car_pct < 0 else 0
        sign_agree = s_sign != 0 and s_sign == car_sign
        signed.append((it.ts, s_sign * float(s.score)))
        scored.append((score, TopHeadline(
            headline=it.headline,
            source=it.source,
            url=it.url,
            ts_iso=it.ts.astimezone(dt.timezone.utc).replace(microsecond=0)
                       .isoformat().replace("+00:00", "Z"),
            sentiment_polarity=s.polarity,
            sentiment_score=round(float(s.score), 4),
            car_pct=round(car_result.car_pct, 4),
            car_zscore=round(car_result.car_zscore, 4),
            sign_agree=sign_agree,
        ), s.backend))

    if not scored:
        return NewsFeature(top=None, signed_sentiment=0.0, n_items=0,
                           backend=sentiment.name)

    scored.sort(key=lambda t: t[0], reverse=True)
    _, top, top_backend = scored[0]
    # Mean signed sentiment over the most-recent half — recency bias is
    # mild but defensible for "what is the market hearing right now".
    signed.sort(key=lambda t: t[0], reverse=True)
    recent = [value for _, value in signed[:max(3, len(signed) // 2)]]
    signed_avg = sum(recent) / len(recent)
    return NewsFeature(
        top=top,
        signed_sentiment=round(signed_avg, 4),
        n_items=len(items),
        backend=top_backend,
    )


def sentiment_drift_adjustment(signed_sentiment: float, steps: int) -> float:
    """Convert a [-1,1] signed sentiment into a tiny per-bar log-drift.

    We pick a deliberately small coefficient (1 bp per unit per bar):
    a +1.0 signed sentiment over 24 hourly bars nudges the point
    forecast by ~0.24%. That is in the same order of magnitude as the
    naive backend's existing drift on calm regimes — visible but not
    dominant.
    """
    bp = 0.0001
    return signed_sentiment * bp * max(1, steps)
