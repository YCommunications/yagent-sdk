# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""News↔price correlation via event-study CAR.

The previous implementation scored items by `|Pearson(step indicator,
returns)|`. That is dominated by *where the step sits* in the window
(a step indicator near the start correlates with any net drift, even
if the price never reacted to the headline). The README promised
"confidence comes from the magnitude of the move" but the score didn't
actually use magnitude — only the indicator's position.

This module fixes both. For each news item we measure the **cumulative
abnormal return (CAR)** in the N-minute window after the item is
published, expressed as a z-score relative to the pre-item baseline
volatility:

    CAR  = sum of log returns in the post-window
    s    = std(log returns in the pre-window) * sqrt(post_n)
    z    = CAR / s

That directly answers "did the price react to this?". An item is
*significant* when |z| is large; the *direction* of CAR + the item's
sentiment polarity tells us whether the reaction agreed with the news.

The server combines |z| with a sentiment-sign agreement bonus:

    score = |z| * (sign_bonus if sentiment_sign == sign(CAR) else penalty)

Items are then ranked by `score`. This is still co-occurrence, not
causation — but at least the score *does* measure post-headline
abnormal movement, which is what the docstring claimed all along.
"""

from __future__ import annotations

import datetime as dt
import math
import statistics
from dataclasses import dataclass


@dataclass(frozen=True)
class PriceBar:
    ts: dt.datetime    # UTC tz-aware
    close: float


@dataclass(frozen=True)
class NewsItem:
    ts: dt.datetime
    headline: str
    summary: str
    source: str
    url: str


@dataclass(frozen=True)
class CARResult:
    """Event-study output for one news item.

    `car_pct`        is the cumulative log-return in the post-window
                     converted to percent (for narration).
    `car_zscore`     is CAR / baseline_vol — the "how surprising" number.
    `pre_window_min` is the minutes of pre-item bars used for baseline σ.
    `post_window_min` is the minutes of post-item bars summed for CAR.
    `bars_used`      is the count of bars that contributed to CAR.
    """
    car_pct: float
    car_zscore: float
    pre_window_min: int
    post_window_min: int
    bars_used: int


# Sized to crypto/equity cadence: short enough to isolate the headline,
# long enough that even an hourly bar series contributes ≥1 bar.
_DEFAULT_POST_MIN = 120
_DEFAULT_PRE_MIN = 240


def _log_returns(bars: list[PriceBar]) -> list[tuple[dt.datetime, float]]:
    out: list[tuple[dt.datetime, float]] = []
    for i in range(1, len(bars)):
        prev = bars[i - 1].close
        cur = bars[i].close
        if prev <= 0 or cur <= 0:
            continue
        out.append((bars[i].ts, math.log(cur / prev)))
    return out


def car(
    item: NewsItem,
    bars: list[PriceBar],
    *,
    pre_window_min: int = _DEFAULT_PRE_MIN,
    post_window_min: int = _DEFAULT_POST_MIN,
) -> CARResult:
    """Cumulative abnormal return in the post-headline window.

    Degenerates gracefully: when there are no post-item bars we return
    car=0 / z=0 (the caller should still drop the item from results
    via the score threshold). When there are no pre-item bars we use a
    conservative baseline σ from the whole window so the z-score is
    still bounded.
    """
    if len(bars) < 3:
        return CARResult(0.0, 0.0, pre_window_min, post_window_min, 0)

    rets = _log_returns(bars)
    if not rets:
        return CARResult(0.0, 0.0, pre_window_min, post_window_min, 0)

    pre_cut = item.ts - dt.timedelta(minutes=pre_window_min)
    post_cut = item.ts + dt.timedelta(minutes=post_window_min)

    pre = [r for ts, r in rets if pre_cut <= ts < item.ts]
    post = [r for ts, r in rets if item.ts <= ts < post_cut]

    if not post:
        return CARResult(0.0, 0.0, pre_window_min, post_window_min, 0)

    car_sum = sum(post)
    car_pct = (math.exp(car_sum) - 1.0) * 100.0
    n_post = len(post)

    if len(pre) >= 4:
        sigma_per_bar = statistics.pstdev(pre)
    else:
        # Fall back to whole-series σ so we still get a bounded z when
        # the item lands near the start of the requested window.
        sigma_per_bar = statistics.pstdev([r for _, r in rets]) if len(rets) > 1 else 0.0
    sigma_window = sigma_per_bar * math.sqrt(n_post)
    z = car_sum / sigma_window if sigma_window > 1e-9 else 0.0
    return CARResult(
        car_pct=car_pct,
        car_zscore=z,
        pre_window_min=pre_window_min,
        post_window_min=post_window_min,
        bars_used=n_post,
    )


def price_change_pct(bars: list[PriceBar]) -> float:
    """Signed percent change from first to last bar's close."""
    if len(bars) < 2 or bars[0].close <= 0:
        return 0.0
    return (bars[-1].close - bars[0].close) / bars[0].close * 100.0


def sentiment_sign(polarity: str) -> int:
    if polarity == "positive":
        return 1
    if polarity == "negative":
        return -1
    return 0


def combined_score(
    car: CARResult,
    *,
    sentiment_polarity: str,
    sentiment_score: float,
    sign_bonus: float = 1.6,
    sign_penalty: float = 0.6,
    sentiment_weight: float = 0.4,
) -> float:
    """Rank score: |CAR z| weighted by sentiment-sign agreement.

    * If the news polarity points the same way as the price move,
      multiply |z| by `sign_bonus` and add a fractional sentiment_score
      bump.
    * If the news polarity contradicts the move, multiply by
      `sign_penalty` (a contradiction shouldn't outrank a confirmed
      reaction).
    * Neutral sentiment: no multiplier change, no bump.
    """
    z = abs(car.car_zscore)
    s_sign = sentiment_sign(sentiment_polarity)
    car_sign = 1 if car.car_pct > 0 else (-1 if car.car_pct < 0 else 0)
    if s_sign == 0 or car_sign == 0:
        mult = 1.0
        bump = 0.0
    elif s_sign == car_sign:
        mult = sign_bonus
        bump = sentiment_weight * abs(sentiment_score)
    else:
        mult = sign_penalty
        bump = 0.0
    return z * mult + bump
