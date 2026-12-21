# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Regression tests for the scorecard lookback window.

`forecast_mcp/__init__.py` eagerly imports `build_server`, which drags in
`mcp` and the sibling `market_mcp` package. To stay dependency-free (like
watch_eval_mcp's tests) we load `storage.py` directly by path and register
it in `sys.modules` so its `@dataclass` resolves.

    cd handlers/forecast_mcp && python -m pytest tests/test_score_window.py

The bug these guard: a 24h-horizon forecast becomes scorable exactly when
it ages out of a 24h reporting window, so the old `since = now - hours`
floor made the scorecard read empty forever even though every `predict`
logged a row.
"""

from __future__ import annotations

import asyncio
import importlib.util
import sys
import time
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_STORAGE = _HERE.parent / "forecast_mcp" / "storage.py"

_spec = importlib.util.spec_from_file_location("fc_storage_under_test", _STORAGE)
assert _spec is not None and _spec.loader is not None
storage = importlib.util.module_from_spec(_spec)
sys.modules["fc_storage_under_test"] = storage
_spec.loader.exec_module(storage)

_HZ = {"24h": 24 * 3600, "7d": 7 * 24 * 3600}


# --- pure helper -----------------------------------------------------------

def test_lookback_pads_by_single_horizon():
    now = 1_000_000_000
    floor = storage.score_lookback_unix(now, 24, "24h", _HZ)
    # 24h report window + 24h horizon allowance.
    assert now - floor == (24 + 24) * 3600


def test_lookback_pads_by_widest_horizon_when_mixing():
    now = 1_000_000_000
    floor = storage.score_lookback_unix(now, 24, None, _HZ)
    # horizon=None must pad by the widest horizon (7d), not the narrowest.
    assert now - floor == 24 * 3600 + 7 * 24 * 3600


# --- integration against a temp DB -----------------------------------------

def _append_resolved(log, *, symbol, as_of_unix, horizon, resolved):
    async def _run():
        rid = await log.append(
            symbol=symbol, horizon=horizon, horizon_seconds=_HZ[horizon],
            as_of_unix=as_of_unix, last_close=100.0, point=101.0,
            p10=99.0, p90=103.0, direction="up", confidence=0.6,
            model="naive@test",
        )
        if resolved:
            await log.update_actual(
                rid, actual_close=102.0, actual_pct=2.0,
                inside_band=True, correct_direction=True,
                scored_at_unix=as_of_unix + _HZ[horizon],
            )
        return rid
    return asyncio.run(_run())


def test_just_resolved_forecast_is_visible_with_padded_floor(tmp_path):
    """A 24h forecast made 25h ago (resolved 1h ago) is older than a plain
    24h window but must still appear once the floor is padded by the
    horizon — this is the exact case that read empty before the fix."""
    db = tmp_path / "forecast_log.db"
    log = storage.ForecastLog(path=db)
    now = int(time.time())
    made = now - (25 * 3600)  # older than a 24h window, resolved 1h ago
    _append_resolved(log, symbol="BTC", as_of_unix=made, horizon="24h", resolved=True)

    async def _check():
        plain_floor = now - 24 * 3600
        padded_floor = storage.score_lookback_unix(now, 24, "24h", _HZ)

        plain = await log.recent(symbol="BTC", since_unix=plain_floor, horizon="24h")
        padded = await log.recent(symbol="BTC", since_unix=padded_floor, horizon="24h")
        await log.close()
        return plain, padded

    plain, padded = asyncio.run(_check())
    # Old behaviour missed it entirely.
    assert plain == []
    # Fixed behaviour surfaces it, and it is scorable (actual recorded).
    assert len(padded) == 1
    assert padded[0].actual_close is not None
    assert padded[0].correct_direction == 1


def test_unresolved_forecast_is_not_counted_as_evaluated(tmp_path):
    """A forecast whose horizon hasn't elapsed is in-window but must not be
    treated as scorable — it should land in `pending`, not `evaluated`."""
    db = tmp_path / "forecast_log.db"
    log = storage.ForecastLog(path=db)
    now = int(time.time())
    made = now - 3600  # 1h ago, 24h horizon → not resolved
    _append_resolved(log, symbol="ETH", as_of_unix=made, horizon="24h", resolved=False)

    async def _check():
        floor = storage.score_lookback_unix(now, 24, None, _HZ)
        rows = await log.recent(symbol="ETH", since_unix=floor, horizon=None)
        await log.close()
        return rows

    rows = asyncio.run(_check())
    assert len(rows) == 1
    evaluated = [r for r in rows if r.actual_close is not None]
    pending = [r for r in rows if r.actual_close is None]
    assert evaluated == []
    assert len(pending) == 1
