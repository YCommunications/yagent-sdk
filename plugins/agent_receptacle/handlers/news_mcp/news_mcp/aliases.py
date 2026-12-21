# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Ticker → human-name aliases for relevance matching.

When deciding whether a news item is "about" a symbol we look for the
ticker, the canonical name, and any well-known short aliases. This is a
small curated list — the Analyst can compensate for misses, and a
false-positive on one item is much cheaper than a false-negative on a
moving symbol.
"""

from __future__ import annotations

# Symbol -> {ticker, name, [aliases]} (all lowercase for case-insensitive match)
ALIASES: dict[str, list[str]] = {
    # Crypto — handled by news_mcp.dispatch.CRYPTO_TICKERS
    "BTC":  ["btc", "bitcoin"],
    "ETH":  ["eth", "ethereum"],
    "SOL":  ["sol", "solana"],
    "BNB":  ["bnb", "binance coin"],
    "XRP":  ["xrp", "ripple"],
    "ADA":  ["ada", "cardano"],
    "DOGE": ["doge", "dogecoin"],
    "AVAX": ["avax", "avalanche"],
    "DOT":  ["dot", "polkadot"],
    "LINK": ["link", "chainlink"],
    "MATIC": ["matic", "polygon"],
    "LTC":  ["ltc", "litecoin"],
    # Major equities/ETFs
    "AAPL": ["aapl", "apple"],
    "MSFT": ["msft", "microsoft"],
    "GOOGL": ["googl", "google", "alphabet"],
    "GOOG":  ["goog", "google", "alphabet"],
    "AMZN": ["amzn", "amazon"],
    "META": ["meta", "facebook"],
    "TSLA": ["tsla", "tesla"],
    "NVDA": ["nvda", "nvidia"],
    "SPY":  ["spy", "s&p 500", "s&p500"],
    "QQQ":  ["qqq", "nasdaq 100", "nasdaq-100"],
    "DIA":  ["dia", "dow jones"],
    "IWM":  ["iwm", "russell 2000"],
}


def keywords_for(symbol: str) -> list[str]:
    """Lowercased keywords to scan a headline/summary for."""
    sym = symbol.upper()
    hits = ALIASES.get(sym)
    if hits:
        return hits
    # Unknown symbol: at least match the ticker itself.
    return [sym.lower()]
