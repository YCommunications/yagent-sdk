# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Symbol → source routing for market_mcp.

Default routing: well-known crypto tickers go to CoinGecko; everything
else (equities, ETFs, indices) goes to Yahoo. An explicit prefix
overrides the default: `coingecko:BTC`, `yahoo:SPY`.
This keeps the LLM's tool surface simple ("symbols": ["BTC","SPY"])
while letting humans force a source when debugging.
"""

from __future__ import annotations

from dataclasses import dataclass

from .sources import CoinGeckoSource, Snapshot, Source, SourceError, YahooSource

# Tickers we always route to CoinGecko unless the caller overrides.
_CRYPTO_TICKERS: frozenset[str] = frozenset({
    "BTC", "ETH", "SOL", "USDT", "USDC", "BNB", "XRP", "ADA", "DOGE",
    "TRX", "AVAX", "DOT", "MATIC", "LINK", "LTC", "BCH", "ATOM",
})

# Fiat quote suffixes we strip to recover a bare crypto base ticker.
# Longest first so "USDT"/"USDC" win over "USD".
_FIAT_QUOTES: tuple[str, ...] = ("USDT", "USDC", "USD")


def _crypto_base(sym: str) -> str | None:
    """Recover the bare base ticker from a USD-quoted crypto pair.

    Models (and humans) often phrase a crypto request as a trading pair —
    `BTCUSD`, `BTC-USD`, `BTC/USD`, `BTCUSDT`. The base ticker is only
    returned when it is a *known* crypto, so equities are never
    mis-normalized (e.g. a hypothetical `FOOUSD` equity passes through).
    """
    compact = sym.upper().replace("-", "").replace("/", "")
    for quote in _FIAT_QUOTES:
        if compact.endswith(quote) and len(compact) > len(quote):
            base = compact[: -len(quote)]
            if base in _CRYPTO_TICKERS:
                return base
    return None


@dataclass
class Routed:
    source_name: str
    symbol: str   # the bare ticker after the prefix is stripped


def parse_symbol(raw: str) -> Routed:
    """Split a `[source:]TICKER` spec into (source_name, ticker)."""
    if ":" in raw:
        prefix, sym = raw.split(":", 1)
        prefix = prefix.strip().lower()
        sym = sym.strip().upper()
        if not sym:
            raise SourceError(f"empty symbol after prefix: '{raw}'")
        # Let `coingecko:BTCUSD` / `coingecko:BTC-USD` resolve to the bare
        # base. Yahoo has its own valid `BTC-USD` pair form, so leave an
        # explicit `yahoo:` spec untouched.
        if prefix == "coingecko":
            sym = _crypto_base(sym) or sym
        return Routed(source_name=prefix, symbol=sym)
    sym = raw.strip().upper()
    if not sym:
        raise SourceError("empty symbol")
    if sym in _CRYPTO_TICKERS:
        return Routed(source_name="coingecko", symbol=sym)
    # Pair forms like BTCUSD / BTC-USD / XRPUSDT route to CoinGecko as the
    # bare base; without this they fall through to Yahoo, which 404s on the
    # suffixed crypto symbol (it expects `BTC-USD`).
    base = _crypto_base(sym)
    if base is not None:
        return Routed(source_name="coingecko", symbol=base)
    return Routed(source_name="yahoo", symbol=sym)


class Dispatcher:
    """Owns one instance of each source and serves snapshot requests."""

    def __init__(self) -> None:
        self._coingecko: CoinGeckoSource | None = None
        self._yahoo: YahooSource | None = None

    def _source(self, name: str) -> Source:
        if name == "coingecko":
            if self._coingecko is None:
                self._coingecko = CoinGeckoSource()
            return self._coingecko
        if name == "yahoo":
            if self._yahoo is None:
                self._yahoo = YahooSource()
            return self._yahoo
        raise SourceError(f"unknown source '{name}'")

    async def fetch(
        self,
        raw_symbol: str,
        interval: str,
        lookback_hours: int,
        want_volume: bool = True,
    ) -> tuple[Snapshot, str]:
        """Resolve a routed symbol and fetch its snapshot.

        `want_volume=False` is forwarded to the source so close-only
        callers (forecast_mcp) avoid the extra volume round-trip.

        Returns (Snapshot, source_name)."""
        routed = parse_symbol(raw_symbol)
        src = self._source(routed.source_name)
        snap = await src.fetch(routed.symbol, interval, lookback_hours, want_volume)
        return snap, routed.source_name

    async def aclose(self) -> None:
        for s in (self._coingecko, self._yahoo):
            if s is not None:
                await s.aclose()
