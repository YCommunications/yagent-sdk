# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Two forecast backends behind a single interface.

* NaiveBackend — log-return random-walk with drift. Trained on the
  lookback's hourly closes. Fast, no install cost, defensible as a
  baseline. The point forecast is `last_close * exp(mean_log_return *
  horizon_steps)`; the p10/p90 envelope grows with sqrt(horizon).
* ProphetBackend — facebook/prophet, opt-in. Imported lazily so the
  whole server doesn't crash when prophet isn't installed.

Both return a `RawForecast` that calibration.py post-processes into the
shape the tool advertises.
"""

from __future__ import annotations

import math
import os
import statistics
from dataclasses import dataclass
from typing import Protocol


@dataclass(frozen=True)
class RawForecast:
    point: float
    p10: float
    p90: float
    direction: str          # up | down | flat
    confidence_raw: float   # 0..1, will be clamped by calibration
    drivers: list[tuple[str, float]]
    model_label: str        # e.g. "naive@2026-05-30" or "prophet@2024.10"


@dataclass(frozen=True)
class HistoryBar:
    ts_seconds: int   # unix epoch
    close: float


class Backend(Protocol):
    name: str

    def predict(self, history: list[HistoryBar], horizon_seconds: int) -> RawForecast:
        ...

    def warmup(self) -> None:
        """Pay any one-time, history-independent startup cost (e.g. compiling
        a model) so the first real predict doesn't. No-op for cheap backends.
        Best-effort: callers must tolerate failure."""
        ...


# ---------------------------------------------------------------------------
# Naive baseline
# ---------------------------------------------------------------------------

class NaiveBackend:
    name = "naive"

    def warmup(self) -> None:
        # Pure arithmetic on each call — nothing to pre-compile.
        return None

    def predict(self, history: list[HistoryBar], horizon_seconds: int) -> RawForecast:
        if len(history) < 4:
            raise ValueError("naive forecast needs at least 4 bars of history")
        closes = [b.close for b in history if b.close > 0]
        if len(closes) < 4:
            raise ValueError("naive forecast: too many non-positive closes")

        # Log-returns between consecutive bars.
        log_rets = [math.log(closes[i] / closes[i - 1]) for i in range(1, len(closes))]
        mean_lr = statistics.fmean(log_rets)
        sd_lr = statistics.pstdev(log_rets) if len(log_rets) > 1 else 0.0

        # Bar spacing → forecast steps. Assumes uniform spacing (true for
        # our hourly/daily inputs after market_mcp's bucketing).
        if len(history) >= 2:
            bar_seconds = max(1, history[-1].ts_seconds - history[-2].ts_seconds)
        else:
            bar_seconds = 3600
        steps = max(1, int(round(horizon_seconds / bar_seconds)))

        last = closes[-1]
        point = last * math.exp(mean_lr * steps)
        envelope = sd_lr * math.sqrt(steps)
        # 1.28σ ≈ 10/90 percentiles for a normal distribution.
        p10 = last * math.exp(mean_lr * steps - 1.28 * envelope)
        p90 = last * math.exp(mean_lr * steps + 1.28 * envelope)

        if point > last * 1.005:
            direction = "up"
        elif point < last * 0.995:
            direction = "down"
        else:
            direction = "flat"

        # ------------------------------------------------------------
        # Honest driver decomposition.
        # ------------------------------------------------------------
        # We want the Analyst to be able to say "60% of confidence from
        # momentum" without fabricating. The fix is to model confidence
        # itself as a product of three component "trust" terms in [0, 1]:
        #
        #   - narrow_band: 1 when the 10/90 envelope is small vs price,
        #                  → 0 as it grows. Direct width signal.
        #   - drift_clarity: how big the mean log-return is relative to
        #                    per-bar volatility (signal-to-noise).
        #   - history_breadth: a soft ramp from 0 (4 bars) → 1 (≥48 bars).
        #
        # The product is the raw confidence. We then assign weights by
        # the *log-share* each component contributes to that product,
        # so the weights literally sum to the raw confidence. That is
        # what `60% from momentum` actually means under the hood.
        recent_window = closes[-min(24, len(closes)):]
        recent_mean = statistics.fmean(recent_window) if recent_window else last
        momentum = (last - recent_mean) / max(recent_mean, 1e-9)

        rel_width = (p90 - p10) / max(last, 1e-9)
        narrow_band = max(0.0, min(1.0, 1.0 - rel_width * 5.0))
        snr = abs(mean_lr) / max(sd_lr, 1e-9)
        drift_clarity = max(0.0, min(1.0, snr * 1.5))
        history_breadth = max(0.0, min(1.0, (len(closes) - 4) / 44.0))

        # Raw confidence is the product, capped at 0.85.
        raw_conf = max(0.0, min(0.85,
                                narrow_band * drift_clarity * history_breadth
                                if min(narrow_band, drift_clarity, history_breadth) > 0
                                else narrow_band * 0.5))  # degenerate fallback

        # Decompose into additive weights summing to raw_conf.
        comps = {
            "narrow_band": narrow_band,
            "drift_clarity": drift_clarity,
            "history_breadth": history_breadth,
        }
        share_total = sum(_share(v) for v in comps.values())
        drivers: list[tuple[str, float]] = []
        if share_total > 0 and raw_conf > 0:
            for name, v in comps.items():
                w = (_share(v) / share_total) * raw_conf
                drivers.append((name, round(w, 4)))
        else:
            for name, v in comps.items():
                drivers.append((name, round(v * raw_conf, 4)))

        # And a couple of always-on diagnostic features the Analyst can
        # quote without claiming they're confidence components. These
        # appear AFTER the additive drivers so the additive-sum
        # invariant only applies to the first N entries (see server.py).
        drivers.append(("_diag_momentum_vs_24bar", round(momentum, 4)))
        drivers.append(("_diag_per_bar_volatility", round(sd_lr, 6)))

        return RawForecast(
            point=point, p10=p10, p90=p90,
            direction=direction,
            confidence_raw=raw_conf,
            drivers=drivers,
            model_label=f"naive@{_today_label()}",
        )


# ---------------------------------------------------------------------------
# Prophet (opt-in)
# ---------------------------------------------------------------------------

class ProphetUnavailable(RuntimeError):
    pass


class ProphetBackend:
    name = "prophet"

    def __init__(self) -> None:
        try:
            import prophet  # type: ignore  # noqa: F401
        except Exception as e:
            raise ProphetUnavailable(
                "prophet not installed; "
                "pip install -r requirements-prophet.txt to enable"
            ) from e

    def warmup(self) -> None:
        # Prophet's first .fit() compiles (or links) its Stan model, which
        # can cost tens of seconds. Pay that here, at server startup, on a
        # tiny synthetic series so it never lands on a user's first forecast
        # (which would otherwise blow the interactive Vault TTL). No network.
        import datetime as dt

        import pandas as pd  # transitive via prophet
        from prophet import Prophet  # type: ignore

        n = 48
        base = dt.datetime(2020, 1, 1, tzinfo=dt.timezone.utc)
        df = pd.DataFrame({
            "ds": [base + dt.timedelta(hours=i) for i in range(n)],
            "y":  [100.0 + i * 0.1 for i in range(n)],
        })
        # tz-naive ds, mirroring predict().
        df["ds"] = pd.to_datetime(df["ds"]).dt.tz_localize(None)
        m = Prophet(
            yearly_seasonality=False,
            weekly_seasonality=False,
            daily_seasonality=True,
            interval_width=0.8,
        )
        m.fit(df)
        m.predict(m.make_future_dataframe(periods=1, freq="3600S"))

    def predict(self, history: list[HistoryBar], horizon_seconds: int) -> RawForecast:
        import pandas as pd  # transitive via prophet
        from prophet import Prophet  # type: ignore

        if len(history) < 30:
            raise ValueError("prophet needs at least 30 bars of history")

        df = pd.DataFrame({
            "ds": pd.to_datetime([h.ts_seconds for h in history], unit="s", utc=True).tz_convert(None),
            "y":  [h.close for h in history],
        })

        # `daily_seasonality=True` only kicks in if we have at least
        # ~2 days of sub-daily data — Prophet warns otherwise. We keep
        # `weekly_seasonality=False` because crypto trades 24/7 and the
        # plan's horizon is at most 7d.
        m = Prophet(
            yearly_seasonality=False,
            weekly_seasonality=False,
            daily_seasonality=True,
            interval_width=0.8,  # 10/90 envelope
        )
        m.fit(df)

        bar_seconds = max(1, history[-1].ts_seconds - history[-2].ts_seconds)
        steps = max(1, int(round(horizon_seconds / bar_seconds)))
        future = m.make_future_dataframe(periods=steps, freq=f"{bar_seconds}S")
        fcst = m.predict(future)
        last_row = fcst.iloc[-1]
        point = float(last_row["yhat"])
        p10 = float(last_row["yhat_lower"])
        p90 = float(last_row["yhat_upper"])
        last_close = float(df["y"].iloc[-1])

        if point > last_close * 1.005:
            direction = "up"
        elif point < last_close * 0.995:
            direction = "down"
        else:
            direction = "flat"

        rel_width = (p90 - p10) / max(last_close, 1e-9)
        narrow_band = max(0.0, min(1.0, 1.0 - rel_width * 5.0))
        history_breadth = max(0.0, min(1.0, (len(df) - 30) / 170.0))
        raw_conf = max(0.0, min(0.85, narrow_band * history_breadth))

        # Prophet's trend/daily decomposition is informative but lives in
        # *price-delta* units, not confidence units. We surface the
        # confidence breakdown (additive, sums to raw_conf) up front,
        # then append Prophet's native price-delta components as
        # diagnostics so the Analyst doesn't lose them.
        comps = {
            "narrow_band": narrow_band,
            "history_breadth": history_breadth,
        }
        share_total = sum(max(0.01, v) for v in comps.values())
        drivers: list[tuple[str, float]] = []
        for name, v in comps.items():
            w = (max(0.01, v) / share_total) * raw_conf if raw_conf > 0 else 0.0
            drivers.append((name, round(w, 4)))
        for col in ("trend", "daily"):
            if col in fcst.columns:
                val = float(last_row[col]) - float(fcst.iloc[-(steps + 1)][col])
                drivers.append((f"_diag_prophet_{col}_change", round(val, 4)))

        return RawForecast(
            point=point, p10=p10, p90=p90,
            direction=direction,
            confidence_raw=raw_conf,
            drivers=drivers,
            model_label=f"prophet@{_today_label()}",
        )


def _today_label() -> str:
    import datetime as dt
    return dt.datetime.now(dt.timezone.utc).strftime("%Y-%m-%d")


def _share(v: float) -> float:
    """Linear share for an in-[0,1] component. Read as 'how much this
    component contributes to keeping confidence up' — a value-1 driver
    contributes a full share, a value-0 driver contributes nothing. The
    server normalises shares to sum to `raw_conf`, so each driver's
    weight is literally the slice of the final confidence it accounts
    for. Anchor near zero so a component that bottoms out still appears
    in the breakdown rather than silently disappearing.
    """
    return max(0.01, float(v))


def get_backend(name: str | None = None) -> Backend:
    """Resolve the configured backend; fall back to naive on ProphetUnavailable."""
    name = (name or os.environ.get("FORECAST_BACKEND", "naive")).strip().lower()
    if name == "naive":
        return NaiveBackend()
    if name == "prophet":
        try:
            return ProphetBackend()
        except ProphetUnavailable:
            # Fall through with a clear marker — server logs the swap and
            # the response's `model` label reflects what actually ran.
            return NaiveBackend()
    if name == "transformer":
        raise ValueError("transformer backend reserved for v1.5; not implemented")
    raise ValueError(f"unknown FORECAST_BACKEND '{name}'")
