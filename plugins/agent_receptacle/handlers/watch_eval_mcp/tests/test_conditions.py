# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Unit tests for the condition evaluators.

Runs without the `mcp` package (only imports watch_eval_mcp.conditions),
so it's safe to invoke from any Python ≥ 3.10 environment.

    cd handlers/watch_eval_mcp && python -m pytest tests
"""

from __future__ import annotations

import base64
import datetime as dt
import json
import sys
from pathlib import Path

# Inline sys.path injection so the test runs without `pip install -e .`.
_HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(_HERE.parent))

from watch_eval_mcp.conditions import (
    EvalResult,
    NewsItem,
    evaluate_news_event,
    evaluate_price_kind,
)


_NOW = 1_700_000_000


def _body(envelope: dict) -> dict:
    """The alert body out of a y-agent/1 envelope.

    `payload` is base64 of the body bytes — an object there would decode to an
    empty body through the reference codec (envelope.h), so the tests read it
    the same way a real consumer has to.
    """
    return json.loads(base64.b64decode(envelope["payload"]))


def _watch(**kw) -> dict:
    base = {
        "watch_id":        "w1",
        "session_id":      "sess",
        "notify_session_id": "sess",
        "symbol":          "BTC",
        "kind":            "price_breaks",
        "params":          {},
        "last_value":      {},
        "created_at_unix": _NOW - 3600,
        "last_check_unix": 0,
        "last_fire_unix":  0,
    }
    base.update(kw)
    return base


def test_price_breaks_above_fires() -> None:
    w = _watch(kind="price_breaks",
               params={"threshold": 70000.0, "direction": "above"})
    r = evaluate_price_kind(
        w, closes=[69000.0, 69500.0, 70100.0], now_unix=_NOW,
        eval_interval_secs=30)
    assert r.fired
    assert r.payload is not None
    body = _body(r.payload)
    assert body["symbol"] == "BTC"
    assert "broke above" in body["text"]


def test_price_breaks_below_no_fire() -> None:
    w = _watch(kind="price_breaks",
               params={"threshold": 65000.0, "direction": "below"})
    r = evaluate_price_kind(
        w, closes=[70000.0, 70500.0, 70200.0], now_unix=_NOW,
        eval_interval_secs=30)
    assert not r.fired


def test_price_delta_no_fire_on_first_sample() -> None:
    w = _watch(kind="price_delta", params={"magnitude": 1.0})
    r = evaluate_price_kind(
        w, closes=[2700.0], now_unix=_NOW, eval_interval_secs=30)
    assert not r.fired
    # Anchor seeded for next tick.
    assert r.next_last_value["anchor"] == 2700.0


def test_price_delta_fires_after_anchor() -> None:
    w = _watch(kind="price_delta", params={"magnitude": 1.0},
               last_value={"anchor": 2700.0, "close": 2700.0, "bar_count": 1})
    r = evaluate_price_kind(
        w, closes=[2701.2], now_unix=_NOW, eval_interval_secs=30)
    assert r.fired
    # Anchor advances to firing price.
    assert r.next_last_value["anchor"] == 2701.2
    assert r.next_last_value["last_fire_close"] == 2701.2


def test_price_delta_rejects_bad_magnitude() -> None:
    w = _watch(kind="price_delta", params={"magnitude": -5.0})
    r = evaluate_price_kind(
        w, closes=[100.0], now_unix=_NOW, eval_interval_secs=30)
    assert not r.fired
    assert r.error is not None
    assert "positive" in r.error


def test_volatility_spike_with_synthetic_jump() -> None:
    # 20 calm bars then a 5% jump.
    closes = [100.0 + 0.01 * i for i in range(20)]
    closes.append(closes[-1] * 1.05)
    w = _watch(kind="volatility_spike", params={"sigma": 3.0})
    r = evaluate_price_kind(
        w, closes=closes, now_unix=_NOW, eval_interval_secs=30)
    assert r.fired
    assert _body(r.payload)["snapshot_ref"]["z_score"] > 3.0


def test_identical_close_dedup() -> None:
    w = _watch(kind="price_breaks",
               params={"threshold": 50.0, "direction": "above"},
               last_value={"close": 60.0, "bar_count": 1, "last_fire_close": 60.0})
    r = evaluate_price_kind(
        w, closes=[60.0], now_unix=_NOW, eval_interval_secs=30)
    assert not r.fired


def test_news_event_fires_on_match() -> None:
    items = [
        NewsItem(ts=dt.datetime.fromtimestamp(_NOW - 60, tz=dt.timezone.utc),
                 headline="Spot Bitcoin ETF approved by SEC",
                 summary="In a surprise move...",
                 source="rss",
                 url="https://example.com/x"),
    ]
    w = _watch(kind="news_event", params={"keyword": "ETF"})
    r = evaluate_news_event(
        w, items=items, now_unix=_NOW, eval_interval_secs=30)
    assert r.fired
    assert _body(r.payload)["correlated_news_ref"]["url"] == \
        "https://example.com/x"
    assert r.next_last_value["last_news_url"] == "https://example.com/x"


def test_news_event_no_match() -> None:
    items = [
        NewsItem(ts=dt.datetime.fromtimestamp(_NOW - 60, tz=dt.timezone.utc),
                 headline="Stocks open higher", summary="",
                 source="rss", url=""),
    ]
    w = _watch(kind="news_event", params={"keyword": "ETF"})
    r = evaluate_news_event(
        w, items=items, now_unix=_NOW, eval_interval_secs=30)
    assert not r.fired


def test_anti_spam_blocks_immediate_refire() -> None:
    w = _watch(kind="price_breaks",
               params={"threshold": 70000.0, "direction": "above"},
               last_fire_unix=_NOW - 10)   # 10 s ago
    r = evaluate_price_kind(
        w, closes=[70100.0], now_unix=_NOW, eval_interval_secs=30)
    # min gap = max(60, 150) = 150 s, so 10 s is well inside the block.
    assert not r.fired


def test_unsupported_kind_returns_error() -> None:
    w = _watch(kind="percent_move", params={"threshold": 1.0})
    r = evaluate_price_kind(
        w, closes=[100.0, 101.0], now_unix=_NOW, eval_interval_secs=30)
    assert not r.fired
    assert r.error is not None
    assert "unsupported" in r.error


def test_alert_envelope_is_conformant_y_agent_1() -> None:
    """`payload` must be base64 text, not a nested object.

    The y-agent/1 JSON codec only reads `payload` when it is a string. An
    object there decodes to a *valid envelope with an empty body* — no error,
    no log — so every field the Analyst routes on (notify_session_id,
    watch_id) silently vanishes for any spec-conformant consumer.
    """
    w = _watch(kind="price_breaks",
               params={"threshold": 70000.0, "direction": "above"},
               notify_session_id="a" * 32)
    r = evaluate_price_kind(
        w, closes=[69000.0, 70100.0], now_unix=_NOW, eval_interval_secs=30)
    assert r.fired

    env = r.payload
    assert env["protocol"] == "y-agent/1"
    assert env["capability"] == "custom.alert"
    assert env["content_type"] == "application/json"
    assert isinstance(env["payload"], str)

    body = _body(env)
    assert body["notify_session_id"] == "a" * 32
    assert body["watch_id"] == w["watch_id"]
