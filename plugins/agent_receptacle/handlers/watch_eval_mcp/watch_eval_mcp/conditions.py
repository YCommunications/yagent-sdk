# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Condition implementations. Pure functions over (watch, closes/news, eval_cfg).

Each kind returns an `EvalResult`:

    EvalResult(
        fired:           bool,
        payload:         dict | None,   # the wire payload body, None when not fired
        next_last_value: dict,           # state to persist for next tick
        error:           str  | None,    # per-watch surface; doesn't block batch
    )

The receptacle's C++ side is kind-agnostic — these payload shapes are
contractually owned by this module. To add a new kind: write a function
here, route it from server.dispatch_one().
"""

from __future__ import annotations

import base64
import datetime as dt
import json
import math
from dataclasses import dataclass, field
from typing import Any, Optional


PROTOCOL = "y-agent/1"
CONTENT_TYPE_JSON = "application/json"


@dataclass
class EvalResult:
    fired: bool = False
    payload: Optional[dict[str, Any]] = None
    next_last_value: dict[str, Any] = field(default_factory=dict)
    error: Optional[str] = None


def _iso_utc(ts_unix: int) -> str:
    return (dt.datetime.fromtimestamp(ts_unix, tz=dt.timezone.utc)
            .replace(microsecond=0).isoformat().replace("+00:00", "Z"))


def _build_payload(watch: dict, *, now_unix: int, condition: dict,
                   snapshot_ref: dict,
                   correlated_news_ref: Optional[dict] = None,
                   text: Optional[str] = None) -> dict:
    """Universal payload shape the receptacle stores + ships as-is."""
    body: dict[str, Any] = {
        "watch_id":            watch.get("watch_id", ""),
        "notify_session_id":   watch.get("notify_session_id", ""),
        "symbol":              watch.get("symbol", ""),
        "triggered_at":        _iso_utc(now_unix),
        "condition":           condition,
        "snapshot_ref":        snapshot_ref,
        "correlated_news_ref": correlated_news_ref,
    }
    if text:
        body["text"] = text
    return {
        "protocol":     PROTOCOL,
        "capability":   "custom.alert",
        "content_type": CONTENT_TYPE_JSON,
        # `payload` is base64 of the body bytes, per the y-agent/1 JSON form
        # (see agent_receptacle/include/y_agent_receptacle/envelope.h). It is
        # NOT a nested JSON object: the reference decoder only reads `payload`
        # when it is a string, so an object payload decodes to an *empty*
        # envelope body with no error. Same rule the mobile clients follow for
        # attachments inside a message body (image_b64/file_b64).
        "payload":      base64.b64encode(
            json.dumps(body, separators=(",", ":")).encode("utf-8")
        ).decode("ascii"),
    }


def _anti_spam_blocked(watch: dict, now_unix: int, eval_interval_secs: int) -> bool:
    """Don't re-fire the same watch within 5×eval_interval (min 60 s)."""
    last_fire = int(watch.get("last_fire_unix") or 0)
    if last_fire <= 0:
        return False
    min_gap = max(60, eval_interval_secs * 5)
    return (now_unix - last_fire) < min_gap


# ---------------------------------------------------------------------------
# Price-bar kinds: price_breaks, price_delta, volatility_spike
# ---------------------------------------------------------------------------

def _decode_last_value(watch: dict) -> tuple[Optional[float], Optional[float]]:
    """Returns (anchor, last_fire_close) from a prior last_value blob."""
    lv = watch.get("last_value") or {}
    if not isinstance(lv, dict):
        return None, None
    anchor = lv.get("anchor")
    lfc = lv.get("last_fire_close")
    return (float(anchor) if isinstance(anchor, (int, float)) else None,
            float(lfc) if isinstance(lfc, (int, float)) else None)


def evaluate_price_kind(
    watch: dict, *, closes: list[float], now_unix: int,
    eval_interval_secs: int,
) -> EvalResult:
    """Drives price_breaks, price_delta, volatility_spike.

    Mirrors the C++ implementation that this MCP server replaced. The
    last_fire_close dedup rule keeps stateless kinds from re-firing on
    a cached identical close.
    """
    kind = watch.get("kind", "")
    params = watch.get("params") or {}

    if not closes:
        return EvalResult(error="no closes available")

    last = closes[-1]
    anchor_prior, last_fire_close_prior = _decode_last_value(watch)
    anchor = anchor_prior if anchor_prior is not None else last

    # Snapshot we'll persist regardless of fire/no-fire.
    next_lv: dict[str, Any] = {"close": last, "bar_count": len(closes)}
    if kind == "price_delta":
        next_lv["anchor"] = anchor
    if last_fire_close_prior is not None:
        next_lv["last_fire_close"] = last_fire_close_prior

    fired = False
    snapshot_detail: dict[str, Any] = {}

    if kind == "price_breaks":
        try:
            thr = float(params.get("threshold"))
            direction = str(params.get("direction", "")).lower()
        except (TypeError, ValueError):
            return EvalResult(
                error="price_breaks needs {threshold:number, direction:'above'|'below'}",
                next_last_value=next_lv)
        if direction not in ("above", "below"):
            return EvalResult(
                error="price_breaks.direction must be 'above' or 'below'",
                next_last_value=next_lv)
        if direction == "above" and last > thr:
            fired = True
        elif direction == "below" and last < thr:
            fired = True
        snapshot_detail = {"price": last, "threshold": thr, "direction": direction}

    elif kind == "price_delta":
        try:
            magnitude_raw = float(params.get("magnitude"))
        except (TypeError, ValueError):
            return EvalResult(error="price_delta needs {magnitude:number > 0}",
                              next_last_value=next_lv)
        if not (magnitude_raw > 0.0):
            return EvalResult(error="price_delta.magnitude must be positive",
                              next_last_value=next_lv)
        magnitude = magnitude_raw
        delta = last - anchor
        if anchor_prior is not None and abs(delta) >= magnitude:
            fired = True
        snapshot_detail = {"price": last, "anchor": anchor,
                           "delta": delta, "magnitude": magnitude}

    elif kind == "volatility_spike":
        try:
            sigma_thr = float(params.get("sigma"))
        except (TypeError, ValueError):
            return EvalResult(error="volatility_spike needs {sigma:number 1..10}",
                              next_last_value=next_lv)
        if not (1.0 <= sigma_thr <= 10.0):
            return EvalResult(error="volatility_spike.sigma must be in [1, 10]",
                              next_last_value=next_lv)
        if len(closes) < 6:
            return EvalResult(error="not enough bars for volatility (need ≥6)",
                              next_last_value=next_lv)
        rets: list[float] = []
        for i in range(1, len(closes) - 1):
            if closes[i - 1] > 0:
                rets.append((closes[i] - closes[i - 1]) / closes[i - 1])
        if len(rets) < 3:
            return EvalResult(error="not enough valid returns",
                              next_last_value=next_lv)
        mean = sum(rets) / len(rets)
        var = sum((r - mean) ** 2 for r in rets) / len(rets)
        sd = math.sqrt(var)
        li = len(closes) - 1
        last_ret = ((closes[li] - closes[li - 1]) / closes[li - 1]
                    if closes[li - 1] > 0 else 0.0)
        z = abs(last_ret - mean) / sd if sd > 0 else 0.0
        if z >= sigma_thr:
            fired = True
        snapshot_detail = {"last_return": last_ret, "z_score": z,
                           "sigma_threshold": sigma_thr,
                           "last_price": last}
    else:
        return EvalResult(error=f"unsupported price kind '{kind}'",
                          next_last_value=next_lv)

    if not fired:
        return EvalResult(fired=False, next_last_value=next_lv)

    # Identical-close dedup: market_mcp caches for 60 s + the default
    # 1 h bar cadence means `last` repeats verbatim across many ticks
    # for stateless kinds. Don't re-fire at the same price.
    if last_fire_close_prior is not None and last == last_fire_close_prior:
        return EvalResult(fired=False, next_last_value=next_lv)

    # Persist post-fire state: pin last_fire_close, advance anchor for delta.
    next_lv["last_fire_close"] = last
    if kind == "price_delta":
        next_lv["anchor"] = last

    if _anti_spam_blocked(watch, now_unix, eval_interval_secs):
        # State advance still happened (caller will persist it), but no
        # alert is emitted to avoid the 5×interval spam.
        return EvalResult(fired=False, next_last_value=next_lv)

    condition_blob = {"kind": kind, **{k: v for k, v in params.items()
                                       if k != "kind"}}
    payload = _build_payload(
        watch, now_unix=now_unix, condition=condition_blob,
        snapshot_ref=snapshot_detail,
        text=_format_price_text(kind, watch.get("symbol", ""), snapshot_detail))
    return EvalResult(fired=True, payload=payload, next_last_value=next_lv)


def _format_price_text(kind: str, symbol: str, snap: dict) -> str:
    if kind == "price_breaks":
        return (f"{symbol} broke {snap['direction']} {snap['threshold']:g} "
                f"(now {snap['price']:g}).")
    if kind == "price_delta":
        delta = snap["delta"]
        sign = "+" if delta > 0 else ""
        return (f"{symbol} moved {sign}{delta:g} from anchor "
                f"{snap['anchor']:g} (≥ {snap['magnitude']:g}); now {snap['price']:g}.")
    if kind == "volatility_spike":
        return (f"{symbol} volatility spike: z={snap['z_score']:.2f} "
                f"(threshold {snap['sigma_threshold']:.1f}); last price "
                f"{snap['last_price']:g}.")
    return f"{symbol} fired ({kind})."


# ---------------------------------------------------------------------------
# news_event
# ---------------------------------------------------------------------------

@dataclass
class NewsItem:
    ts: dt.datetime
    headline: str
    summary: str
    source: str
    url: str


def evaluate_news_event(
    watch: dict, *, items: list[NewsItem], now_unix: int,
    eval_interval_secs: int,
) -> EvalResult:
    """Match the freshest news item whose headline+summary contains the keyword.

    Threads a (last_news_ts, last_news_url) pin through last_value so a
    re-emitted item doesn't refire across ticks.
    """
    params = watch.get("params") or {}
    keyword = str(params.get("keyword") or "").strip()
    if not keyword:
        return EvalResult(error="news_event needs {keyword:non-empty string}")

    lv = watch.get("last_value") or {}
    last_news_ts  = int(lv.get("last_news_ts") or 0)
    last_news_url = str(lv.get("last_news_url") or "")
    created_at    = int(watch.get("created_at_unix") or 0)
    floor_ts      = max(last_news_ts, created_at)

    kw_lower = keyword.lower()

    matched: Optional[NewsItem] = None
    matched_ts = 0
    # items already arrive newest-first (sorted by caller).
    for it in items:
        ts_u = int(it.ts.timestamp())
        if ts_u <= floor_ts:
            continue
        hay = (it.headline + "\n" + it.summary).lower()
        if kw_lower not in hay:
            continue
        if it.url and it.url == last_news_url:
            continue
        matched = it
        matched_ts = ts_u
        break

    next_lv: dict[str, Any] = {"keyword": keyword, "items_seen": len(items)}
    if matched is not None:
        next_lv["last_news_ts"] = matched_ts
        if matched.url:
            next_lv["last_news_url"] = matched.url
    else:
        if last_news_ts > 0:
            next_lv["last_news_ts"] = last_news_ts
        if last_news_url:
            next_lv["last_news_url"] = last_news_url

    if matched is None:
        return EvalResult(fired=False, next_last_value=next_lv)
    if _anti_spam_blocked(watch, now_unix, eval_interval_secs):
        return EvalResult(fired=False, next_last_value=next_lv)

    snapshot_detail = {
        "keyword":  keyword,
        "headline": matched.headline,
        "source":   matched.source,
        "ts":       matched.ts.replace(microsecond=0)
                            .astimezone(dt.timezone.utc)
                            .isoformat().replace("+00:00", "Z"),
        "url":      matched.url,
    }
    correlated = {
        "ts":       snapshot_detail["ts"],
        "headline": matched.headline,
        "summary":  matched.summary,
        "source":   matched.source,
        "url":      matched.url,
    }
    text = (f"{watch.get('symbol', '')} news: \"{matched.headline}\" "
            f"({matched.source}) — matched '{keyword}'.")
    condition_blob = {"kind": "news_event", **{k: v for k, v in params.items()
                                               if k != "kind"}}
    payload = _build_payload(
        watch, now_unix=now_unix, condition=condition_blob,
        snapshot_ref=snapshot_detail, correlated_news_ref=correlated,
        text=text)
    return EvalResult(fired=True, payload=payload, next_last_value=next_lv)
