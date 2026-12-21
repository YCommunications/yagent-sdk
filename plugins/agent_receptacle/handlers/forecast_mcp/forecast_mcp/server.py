# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""FastMCP server: forecast_mcp.

Tools:

* `predict(symbol, horizon, explain)` — directional forecast with a
  calibrated confidence number, driver decomposition, and an optional
  attached "why" headline pulled from the sibling correlate handler.
* `score(symbol, hours=24, horizon)` — scorecard: load past forecasts
  whose horizon has elapsed, compare to actuals, report hit-rate /
  interval-coverage / last-call accuracy.

Persistence: every successful `predict` is logged to a SQLite database
so `score` can audit the system against reality without depending on
who held what context. Path conventions match alerts_native.

Calibration: at boot we kick off a one-off backtest pass per the
configured backend to populate `backtest_residuals.json`. The map from
raw confidence → reported confidence comes from those residuals.

Freshness guardrail: each response surfaces `input_stale_seconds` on
the newest history bar and a `warnings` entry when the inputs are
older than threshold — that's what makes the "verify against a fresh
snapshot" instruction credible under scrutiny.
"""

from __future__ import annotations

import asyncio
import datetime as dt
import logging
import os
import re
import sys
import time
from typing import Any

from mcp.server.fastmcp import FastMCP

from . import news_features
from .backends import Backend, NaiveBackend, RawForecast, get_backend
from .backtest import (
    is_stale,
    load_residuals,
    make_key,
    refresh_one,
    refresh_hours_env,
    residuals_path,
)
from .calibration import calibrate_confidence_full
from .data import HistoryFetcher
from .storage import ForecastLog, evaluate, iso_to_unix, score_lookback_unix

_HORIZON_TO_SECONDS = {"24h": 24 * 3600, "7d": 7 * 24 * 3600}
_DEFAULT_INPUT_STALE_WARN_SEC = 900  # 15m
_DEFAULT_SCORE_HOURS = 24
_MAX_SCORE_HOURS = 30 * 24


def _setup_logging() -> None:
    level = os.environ.get("FORECAST_MCP_LOG_LEVEL", "INFO").upper()
    logging.basicConfig(
        level=level,
        format="%(asctime)s %(levelname)s forecast_mcp: %(message)s",
        stream=sys.stderr,
    )


def _now_iso() -> str:
    return (dt.datetime.now(dt.timezone.utc)
            .replace(microsecond=0).isoformat().replace("+00:00", "Z"))


# `[source:]TICKER`: news_mcp's ticker rule (Audit C9) with an optional source
# prefix. Anything else (`?`, `/`, `#`, spaces) would reshape the upstream
# request URL, and the symbol is also a cache and database key.
_SYMBOL_RE = re.compile(r"(?:[A-Za-z]{1,16}:\s*)?[A-Za-z0-9.\-^=]{1,16}")


def _validate(symbol: str, horizon: str) -> None:
    if not isinstance(symbol, str) or not symbol.strip():
        raise ValueError("symbol must be a non-empty string")
    if not _SYMBOL_RE.fullmatch(symbol.strip()):
        raise ValueError(f"invalid symbol {symbol[:32]!r}: [source:]TICKER, letters, digits and .-^=")
    if horizon not in _HORIZON_TO_SECONDS:
        raise ValueError(f"horizon must be one of {list(_HORIZON_TO_SECONDS)}, got {horizon!r}")


def _interval_for_horizon(horizon: str) -> str:
    return "1h" if horizon == "24h" else "1d"


def _fmt_eta(seconds: int) -> str:
    seconds = max(0, int(seconds))
    if seconds < 3600:
        return f"{seconds // 60}m"
    if seconds < 86400:
        return f"{seconds // 3600}h {(seconds % 3600) // 60}m"
    return f"{seconds // 86400}d {(seconds % 86400) // 3600}h"


def build_server() -> FastMCP:
    _setup_logging()
    log = logging.getLogger("forecast_mcp")

    server = FastMCP(
        name="forecast_mcp",
        instructions=(
            "Produces a short- or long-horizon forecast for one symbol "
            "with backtest-calibrated confidence and driver decomposition. "
            "Calls also surface `input_stale_seconds` and `warnings` when "
            "inputs are old. ALWAYS verify against a fresh market_snapshot; "
            "NEVER claim certainty beyond what `confidence` says. Use "
            "`score(symbol)` to audit the system's recent track-record."
        ),
    )
    fetcher = HistoryFetcher()
    forecast_log = ForecastLog()

    backend: Backend
    try:
        backend = get_backend()
        if backend.name != os.environ.get("FORECAST_BACKEND", "naive").lower():
            log.warning(
                "configured backend unavailable; falling back to %s", backend.name
            )
    except Exception as e:
        log.error("failed to load backend: %s; defaulting to naive", e)
        backend = NaiveBackend()
    log.info("backend ready: %s", backend.name)

    # Pre-warm the backend in the background so the first user-facing forecast
    # doesn't pay a one-time startup cost (e.g. Prophet's Stan compile, tens
    # of seconds) that would blow the interactive Vault TTL. No network; the
    # MCP handshake is not blocked. Best-effort — a warmup failure must not
    # stop the server, the real predict path will surface any genuine error.
    def _warm() -> None:
        news_features.prewarm()
        try:
            t0 = time.monotonic()
            backend.warmup()
            log.info("backend warmup done: %s (%.1fs)",
                     backend.name, time.monotonic() - t0)
        except Exception as e:  # noqa: BLE001 — best-effort, never fatal
            log.warning("backend warmup skipped for %s: %s", backend.name, e)

    import threading
    threading.Thread(target=_warm, name="forecast-warmup", daemon=True).start()

    log.info("residuals path: %s", residuals_path())
    log.info("forecast log:    %s", forecast_log.path)

    cache_ttl = float(os.environ.get("FORECAST_CACHE_TTL_SEC", "120"))
    stale_warn_sec = int(os.environ.get(
        "FORECAST_INPUT_STALE_WARN_SEC", str(_DEFAULT_INPUT_STALE_WARN_SEC),
    ))
    forecast_cache: dict[tuple[str, str], tuple[float, dict[str, Any]]] = {}
    cache_mu = asyncio.Lock()

    # In-memory residuals snapshot — refreshed lazily from disk.
    residuals_state: dict[str, Any] = load_residuals()
    residuals_mu = asyncio.Lock()

    # The loop keeps only a weak reference to a task: a fire-and-forget one
    # can be collected mid-run (leaving _refresh_in_flight set for good).
    background: set[asyncio.Task] = set()

    def _spawn(coro) -> None:
        task = asyncio.create_task(coro)
        background.add(task)
        task.add_done_callback(background.discard)

    async def _maybe_refresh_residuals(symbol: str, horizon: str,
                                       horizon_seconds: int) -> None:
        """Run a backtest pass on a thread when the file is stale.

        We never block predict on the refresh — predict returns the
        forecast immediately; subsequent calls pick up the refreshed
        residuals.
        """
        key = make_key(symbol, horizon, backend.name)
        async with residuals_mu:
            if not is_stale(key=key, residuals=residuals_state,
                            refresh_hours=refresh_hours_env()):
                return
            # Mark in-progress so concurrent calls don't spawn duplicates.
            placeholder = residuals_state.get(key, {})
            placeholder["_refresh_in_flight"] = int(time.time())
            residuals_state[key] = placeholder

        async def _do() -> None:
            try:
                lookback = int(os.environ.get("FORECAST_LOOKBACK_HOURS", "168"))
                interval = _interval_for_horizon(horizon)
                history = await fetcher.fetch(symbol, interval, lookback)
                entry = await asyncio.to_thread(
                    refresh_one,
                    backend=backend, symbol=symbol, horizon=horizon,
                    horizon_seconds=horizon_seconds, history=history,
                    residuals=None,  # let refresh_one re-read disk for merge
                )
                if entry is not None:
                    async with residuals_mu:
                        residuals_state[key] = entry
                    log.info("backtest refreshed: %s n=%d hit=%.3f cov=%.3f",
                             key, entry["n_samples"],
                             entry["actual_hit_rate"], entry["interval_coverage"])
            except Exception as e:
                log.warning("backtest refresh for %s failed: %s", key, e)

        _spawn(_do())

    async def _score_pending(now_unix: int, symbol: str | None) -> int:
        """Walk un-scored forecasts whose horizon has elapsed, attach
        actuals from market_mcp, return how many we updated."""
        pending = await forecast_log.pending_scoring(now_unix=now_unix, symbol=symbol)
        if not pending:
            return 0
        n = 0
        for row in pending:
            # Need a small window covering the horizon-end timestamp.
            target = row.as_of_unix + row.horizon_seconds
            try:
                # Fetch one bar's worth of context around the target so we
                # have a non-trivial chance of finding a close.
                lookback_hours = max(
                    1, int((now_unix - row.as_of_unix) / 3600) + 2
                )
                interval = _interval_for_horizon(row.horizon)
                hist = await fetcher.fetch(row.symbol, interval, lookback_hours)
            except Exception as e:
                log.info("score: fetch failed for %s id=%d: %s",
                         row.symbol, row.id, e)
                continue
            # Pick the bar closest to (but not before) the horizon-end.
            actual: float | None = None
            for h in hist:
                if h.ts_seconds >= target:
                    actual = h.close
                    break
            if actual is None and hist:
                actual = hist[-1].close
            if actual is None:
                continue
            pct, inside, correct = evaluate(
                point=row.point, p10=row.p10, p90=row.p90,
                direction=row.direction,
                last_close=row.last_close, actual_close=actual,
            )
            await forecast_log.update_actual(
                row.id,
                actual_close=actual, actual_pct=pct,
                inside_band=inside, correct_direction=correct,
                scored_at_unix=now_unix,
            )
            n += 1
        return n

    @server.tool(
        name="predict",
        description=(
            "Produce a short- or long-horizon forecast for one symbol with "
            "backtest-calibrated confidence and driver decomposition. "
            "Optionally attaches the top correlated headline from the "
            "correlate handler. Always returns `input_stale_seconds` and "
            "`calibration` metadata. Use after fetching a snapshot."
        ),
    )
    async def predict(symbol: str, horizon: str = "24h", explain: bool = True) -> dict[str, Any]:
        _validate(symbol, horizon)
        sym_u = symbol.upper()
        key = (sym_u, horizon)

        async with cache_mu:
            hit = forecast_cache.get(key)
            if hit and time.monotonic() - hit[0] < cache_ttl:
                cached = dict(hit[1])
                cached["stale_seconds"] = int(time.monotonic() - hit[0])
                if not explain:
                    cached.pop("drivers", None)
                    cached.pop("attached_headline", None)
                return cached

        lookback = int(os.environ.get("FORECAST_LOOKBACK_HOURS", "168"))
        interval = _interval_for_horizon(horizon)
        try:
            history = await fetcher.fetch(symbol, interval, lookback)
        except Exception as e:
            log.warning("history fetch failed for %s: %s", symbol, e)
            return {
                "symbol": sym_u, "horizon": horizon, "error": str(e),
                "model": "unavailable", "as_of": _now_iso(),
            }

        if len(history) < 4:
            return {
                "symbol": sym_u, "horizon": horizon,
                "error": f"not enough history bars ({len(history)})",
                "model": "unavailable", "as_of": _now_iso(),
            }

        warnings: list[str] = []
        now_unix = int(time.time())
        last_bar_age = max(0, now_unix - history[-1].ts_seconds)
        if last_bar_age > stale_warn_sec:
            warnings.append(
                f"history bars look stale (newest is {last_bar_age}s old; "
                f"threshold {stale_warn_sec}s) — verify with a fresh snapshot"
            )

        # Optional news feature; never blocks the core forecast on failure.
        news_feat = None
        if news_features.enabled():
            try:
                news_feat = await asyncio.wait_for(
                    news_features.fetch_feature(sym_u, window_hours=24),
                    timeout=8.0,
                )
            except (asyncio.TimeoutError, Exception) as e:
                log.info("news features skipped for %s: %s", sym_u, e)
                news_feat = None

        horizon_seconds = _HORIZON_TO_SECONDS[horizon]
        try:
            raw: RawForecast = await asyncio.to_thread(
                backend.predict, history, horizon_seconds
            )
        except Exception as e:
            log.exception("backend %s crashed on %s/%s", backend.name, sym_u, horizon)
            return {
                "symbol": sym_u, "horizon": horizon, "error": f"backend failed: {e}",
                "model": backend.name, "as_of": _now_iso(),
            }

        # If we have news sentiment, fold it into the point forecast as a
        # tiny drift. The drivers list grows with a `news_sentiment`
        # contribution scaled by |signed_sentiment|.
        point = raw.point
        p10 = raw.p10
        p90 = raw.p90
        direction = raw.direction
        drivers = list(raw.drivers)
        if news_feat is not None and abs(news_feat.signed_sentiment) > 0.05:
            import math as _math
            bar_seconds = max(1, history[-1].ts_seconds - history[-2].ts_seconds) \
                if len(history) >= 2 else 3600
            steps = max(1, int(round(horizon_seconds / bar_seconds)))
            adj = news_features.sentiment_drift_adjustment(
                news_feat.signed_sentiment, steps
            )
            shift = _math.exp(adj)
            point *= shift
            p10 *= shift
            p90 *= shift
            last = history[-1].close
            if point > last * 1.005:
                direction = "up"
            elif point < last * 0.995:
                direction = "down"
            else:
                direction = "flat"
            # Allocate the contribution by recomputing raw_conf shares plus a
            # news term. The news term shares proportionally to its absolute
            # signed value, capped at the existing raw confidence.
            news_share = min(0.85, abs(news_feat.signed_sentiment))
            if news_share > 0:
                # Squeeze the existing additive drivers (the leading entries
                # without `_diag_` prefix) so the total still sums to
                # `raw.confidence_raw` after adding the news term.
                add_idx = [i for i, (n, _) in enumerate(drivers)
                           if not n.startswith("_diag_")]
                total_add = sum(drivers[i][1] for i in add_idx)
                if total_add > 0:
                    scale = max(0.0, 1.0 - (news_share * raw.confidence_raw) / max(total_add, 1e-9))
                    for i in add_idx:
                        n, w = drivers[i]
                        drivers[i] = (n, round(w * scale, 4))
                drivers.append((
                    "news_sentiment",
                    round(news_share * raw.confidence_raw, 4),
                ))

        # Schedule (best-effort) a backtest refresh — calibrates future calls.
        _spawn(_maybe_refresh_residuals(sym_u, horizon, horizon_seconds))

        # Calibration: map raw_conf → reported confidence via residuals.
        async with residuals_mu:
            residuals_snap = dict(residuals_state)
        cal = calibrate_confidence_full(
            raw.confidence_raw,
            symbol=sym_u, horizon=horizon, model=backend.name,
            residuals=residuals_snap,
        )

        as_of = _now_iso()
        result: dict[str, Any] = {
            "symbol":     sym_u,
            "horizon":    horizon,
            "point":      round(point, 4),
            "p10":        round(p10, 4),
            "p90":        round(p90, 4),
            "direction":  direction,
            "confidence": cal.value,
            "model":      raw.model_label,
            "as_of":      as_of,
            "stale_seconds": 0,
            "input_stale_seconds": last_bar_age,
            "calibration": {
                "method":            cal.method,
                "raw_confidence":    cal.raw,
                "n_samples":         cal.n_samples,
                "actual_hit_rate":   cal.actual_hit_rate,
                "interval_coverage": cal.interval_coverage,
                "bucket":            list(cal.bucket) if cal.bucket else None,
            },
            "warnings":   warnings,
        }
        if explain:
            result["drivers"] = [
                {"feature": name, "weight": weight}
                for name, weight in drivers
            ]
            if news_feat is not None and news_feat.top is not None:
                result["attached_headline"] = {
                    "headline":   news_feat.top.headline,
                    "source":     news_feat.top.source,
                    "url":        news_feat.top.url,
                    "ts":         news_feat.top.ts_iso,
                    "sentiment":  {
                        "polarity": news_feat.top.sentiment_polarity,
                        "score":    news_feat.top.sentiment_score,
                    },
                    "event_study": {
                        "car_pct":    news_feat.top.car_pct,
                        "car_zscore": news_feat.top.car_zscore,
                        "sign_agree": news_feat.top.sign_agree,
                    },
                    "n_items": news_feat.n_items,
                    "sentiment_backend": news_feat.backend,
                }

        # Persist for `score()` to audit later.
        try:
            await forecast_log.append(
                symbol=sym_u, horizon=horizon,
                horizon_seconds=horizon_seconds,
                as_of_unix=iso_to_unix(as_of),
                last_close=float(history[-1].close),
                point=float(point), p10=float(p10), p90=float(p90),
                direction=direction, confidence=float(cal.value),
                model=raw.model_label,
            )
        except Exception as e:
            log.warning("forecast log append failed: %s", e)

        async with cache_mu:
            forecast_cache[key] = (time.monotonic(), dict(result))
        return result

    @server.tool(
        name="score",
        description=(
            "Audit the forecast system against reality. Returns recent "
            "predictions whose horizon has elapsed, the actual outcome, "
            "and a rolling hit-rate + interval-coverage scorecard. The "
            "demo answer to 'is this thing actually right?'"
        ),
    )
    async def score(
        symbol: str, hours: int = _DEFAULT_SCORE_HOURS, horizon: str | None = None,
    ) -> dict[str, Any]:
        if not isinstance(symbol, str) or not symbol.strip():
            raise ValueError("symbol must be a non-empty string")
        if not (1 <= int(hours) <= _MAX_SCORE_HOURS):
            raise ValueError(f"hours must be in [1, {_MAX_SCORE_HOURS}]")
        if horizon is not None and horizon not in _HORIZON_TO_SECONDS:
            raise ValueError(f"horizon must be one of {list(_HORIZON_TO_SECONDS)} or null")
        sym_u = symbol.upper()
        now_unix = int(time.time())
        scored_now = await _score_pending(now_unix, sym_u)

        # Pad the lookback by the horizon so just-resolved forecasts stay in
        # range (see score_lookback_unix); otherwise the scorecard reads
        # empty forever even though every `predict` logged a row.
        since_unix = score_lookback_unix(
            now_unix, int(hours), horizon, _HORIZON_TO_SECONDS,
        )
        rows = await forecast_log.recent(
            symbol=sym_u, since_unix=since_unix, horizon=horizon,
        )

        evaluated = [r for r in rows if r.actual_close is not None]
        pending = [r for r in rows if r.actual_close is None]
        n = len(evaluated)
        hit = (sum(1 for r in evaluated if r.correct_direction) / n) if n else None
        cov = (sum(1 for r in evaluated if r.inside_band) / n) if n else None
        # Most recent forecast for narration ("last forecast said up 0.42").
        latest = rows[0] if rows else None
        latest_dict: dict[str, Any] | None = None
        if latest is not None:
            latest_dict = {
                "as_of":       dt.datetime.fromtimestamp(latest.as_of_unix, dt.timezone.utc)
                                  .replace(microsecond=0).isoformat().replace("+00:00", "Z"),
                "horizon":     latest.horizon,
                "direction":   latest.direction,
                "confidence":  latest.confidence,
                "point":       latest.point,
                "p10":         latest.p10,
                "p90":         latest.p90,
                "model":       latest.model,
                "actual_close": latest.actual_close,
                "actual_pct":   latest.actual_pct,
                "inside_band":  bool(latest.inside_band) if latest.inside_band is not None else None,
                "correct_direction": bool(latest.correct_direction)
                                     if latest.correct_direction is not None else None,
            }
        # Honest, actionable warnings: distinguish "nothing was ever logged"
        # from "logged but not yet resolved" — the old single message
        # conflated the two and read as if predictions were never recorded.
        warnings: list[str] = []
        if not rows:
            warnings.append(
                f"no forecasts have been logged for {sym_u} yet — run a "
                "forecast first, then the track record will accrue"
            )
        elif n == 0:
            soonest = min(r.as_of_unix + r.horizon_seconds for r in pending)
            warnings.append(
                f"{len(rows)} forecast(s) logged for {sym_u} but none have "
                f"reached their horizon yet; earliest resolves in "
                f"{_fmt_eta(soonest - now_unix)}"
            )

        return {
            "symbol":               sym_u,
            "hours":                int(hours),
            "horizon":              horizon,
            "evaluated":            n,
            "pending":              len(pending),
            "logged":               len(rows),
            "hit_rate":             None if hit is None else round(hit, 4),
            "interval_coverage":    None if cov is None else round(cov, 4),
            "newly_scored":         scored_now,
            "latest":               latest_dict,
            "as_of":                _now_iso(),
            "log_path":             str(forecast_log.path),
            "warnings":             warnings,
        }

    return server


def main() -> None:
    build_server().run()


if __name__ == "__main__":
    main()
