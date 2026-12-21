# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Pluggable OHLCV sources for market_mcp.

Each source implements `Source` (see base.py) and is registered with the
dispatcher: CoinGecko (crypto) and Yahoo (equities).
"""

from .base import Bar, Source, SourceError, Snapshot
from .coingecko import CoinGeckoSource
from .yahoo import YahooSource

__all__ = [
    "Bar",
    "Source",
    "SourceError",
    "Snapshot",
    "CoinGeckoSource",
    "YahooSource",
]
