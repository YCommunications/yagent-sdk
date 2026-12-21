# market_mcp: price bars

An example handler for the Y Vault. Its one tool, `snapshot`, returns recent
price bars (open, high, low, close, volume) for up to 16 symbols. Crypto comes
from CoinGecko, everything else from Yahoo Finance. Neither needs a key.

## Tool

### `snapshot`

```jsonc
// arguments
{
    "symbols": [
        "BTC",
        "ETH",
        "SPY"
    ], // 1..16 tickers
    "interval": "1h", // 1m | 5m | 15m | 1h | 1d
    "lookback_hours": 168 // 1..720 (default 168 = 7d)
}

// result (single text content, JSON)
{
    "series": {
        "BTC": [
            {
                "ts": "2026-05-29T14:00:00Z",
                "o": 67234.1,
                "h": 67410.0,
                "l": 66980.5,
                "c": 67390.2,
                "v": 12345.6
            }, ...
        ]
    },
    "as_of": "2026-05-29T14:03:21Z",
    "stale_seconds": 21,
    "sources": {
        "BTC": "coingecko",
        "ETH": "coingecko",
        "SPY": "yahoo"
    },
    "warnings": [] // per-symbol non-fatal issues
}
```

A symbol that fails is left out of `series` and explained in `warnings`.

## Data sources

| Source | Covers | Notes |
|--------|--------|-------|
| CoinGecko | Crypto | The free tier allows about 30 requests a minute. Bar size depends on `lookback_hours`, not on `interval`. |
| Yahoo Finance | Stocks, ETFs, indices | Read with `yfinance`. Yahoo sometimes limits requests. |

Well-known crypto tickers, and pairs such as `BTC-USD` or `BTCUSDT`, go to
CoinGecko. To choose the source yourself, prefix the symbol: `coingecko:BTC`
or `yahoo:SPY`.

## Caching and rate limits

Results are cached for 60 seconds, and concurrent calls for the same data
share one request. `stale_seconds` is the age of the oldest cached result in
the reply. Below that cache, data fetched within the last 5 minutes is used
again without a new request.

When a source limits requests, the handler retries up to 5 times, 30 seconds
apart. Meanwhile it returns the last good data if it is less than an hour old.

## Environment variables

| Variable | Default | Purpose |
|----------|---------|---------|
| `MARKET_MCP_CACHE_TTL_SEC` | `60` | How long a result is cached. |
| `MARKET_MCP_SERVE_FRESH_SEC` | `300` | How long fetched data is used again without a new request. |
| `MARKET_MCP_HTTP_TIMEOUT_SEC` | `15` | Time limit for each request. |
| `MARKET_MCP_LOG_LEVEL` | `INFO` | Python logging level. |

To install or run this handler, see the [handlers guide](../README.md).
