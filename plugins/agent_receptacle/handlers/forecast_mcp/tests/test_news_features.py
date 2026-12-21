# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""The news features behind FORECAST_NEWS_FEATURES.

`news_features.py` is loaded by path and the sibling handlers are replaced by
stand-ins, so these run without `mcp`, a network or a sentiment model.

    cd handlers/forecast_mcp && python -m pytest tests/test_news_features.py
"""

from __future__ import annotations

import asyncio
import datetime as dt
import importlib.util
import sys
import time
import types
from pathlib import Path

import pytest

_SOURCE = Path(__file__).resolve().parent.parent / "forecast_mcp" / "news_features.py"
_NOW = dt.datetime(2030, 1, 1, tzinfo=dt.timezone.utc)


class _Model:
    """Like FinBERT: answers from the fallback until it has loaded."""

    name = "finbert"

    def __init__(self) -> None:
        self.ready = False
        self.delay = 0.0
        self.scored: list[str] = []

    def score_text(self, text):
        time.sleep(self.delay)
        self.scored.append(text)
        backend = "finbert" if self.ready else "lexicon-fallback(loading)"
        return types.SimpleNamespace(polarity="positive", score=0.5, backend=backend)


class _Fetcher:
    items = 4

    async def fetch_bars(self, symbol, window_hours, padding_hours):
        return []

    async def fetch_news(self, symbol, since_hours):
        return [types.SimpleNamespace(headline=f"headline {i}", summary="", source="s", url=f"u{i}",
                                      ts=_NOW - dt.timedelta(hours=i)) for i in range(self.items)]


@pytest.fixture
def env(monkeypatch):
    """A fresh news_features module, and what it created."""
    made = types.SimpleNamespace(models=[], fetchers=[])

    def get_sentiment():
        made.models.append(_Model())
        return made.models[-1]

    def data_fetcher():
        made.fetchers.append(_Fetcher())
        return made.fetchers[-1]

    car = types.SimpleNamespace(car_pct=1.0, car_zscore=2.0)
    for name, attrs in {
        "correlate_mcp": {},
        "correlate_mcp.data": {"DataFetcher": data_fetcher},
        "correlate_mcp.sentiment": {"get_sentiment": get_sentiment},
        "correlate_mcp.correlate": {
            "car": lambda *a, **k: car,
            "combined_score": lambda *a, **k: 1.0,
            "sentiment_sign": lambda p: {"positive": 1, "negative": -1}.get(p, 0),
        },
    }.items():
        module = types.ModuleType(name)
        module.__dict__.update(attrs)
        monkeypatch.setitem(sys.modules, name, module)
    monkeypatch.setenv("FORECAST_NEWS_FEATURES", "1")

    spec = importlib.util.spec_from_file_location("fc_news_features_under_test", _SOURCE)
    made.nf = importlib.util.module_from_spec(spec)
    monkeypatch.setitem(sys.modules, spec.name, made.nf)
    spec.loader.exec_module(made.nf)
    return made


def test_the_model_is_loaded_once_and_used_when_ready(env):
    async def run():
        first = await env.nf.fetch_feature("BTC")
        env.models[0].ready = True
        return first, await env.nf.fetch_feature("ETH")

    first, second = asyncio.run(run())
    assert len(env.models) == 1 and len(env.fetchers) == 1
    assert first.backend == "lexicon-fallback(loading)"
    assert second.backend == "finbert"
    assert second.signed_sentiment == 0.5 and second.n_items == _Fetcher.items


def test_prewarm_creates_the_model_the_forecasts_use(env):
    env.nf.prewarm()
    assert len(env.models) == 1
    asyncio.run(env.nf.fetch_feature("BTC"))
    assert len(env.models) == 1


def test_each_headline_is_scored_once(env):
    asyncio.run(env.nf.fetch_feature("BTC"))
    assert sorted(env.models[0].scored) == [f"headline {i}" for i in range(_Fetcher.items)]


def test_a_slow_model_does_not_outlast_the_callers_timeout(env, monkeypatch):
    monkeypatch.setattr(_Fetcher, "items", 20)
    env.nf.prewarm()
    env.models[0].delay = 0.1

    async def run():
        start = time.monotonic()
        with pytest.raises(asyncio.TimeoutError):
            await asyncio.wait_for(env.nf.fetch_feature("BTC"), timeout=0.3)
        return time.monotonic() - start

    assert asyncio.run(run()) < 1.0


def test_nothing_is_loaded_when_the_features_are_off(env, monkeypatch):
    monkeypatch.setenv("FORECAST_NEWS_FEATURES", "0")
    env.nf.prewarm()
    assert asyncio.run(env.nf.fetch_feature("BTC")) is None
    assert env.models == [] and env.fetchers == []


def test_a_missing_sibling_handler_only_turns_the_feature_off(env, monkeypatch):
    monkeypatch.setitem(sys.modules, "correlate_mcp.data", None)
    env.nf.prewarm()
    assert asyncio.run(env.nf.fetch_feature("BTC")) is None
