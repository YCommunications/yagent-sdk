# news_mcp: recent headlines

An example handler for the Y Vault. Its one tool, `fetch`, returns recent
headlines about a set of symbols from RSS feeds. It needs no key.

## Tool

### `fetch`

```jsonc
// arguments
{
    "symbols": [
        "BTC",
        "SPY"
    ], // 1..16 tickers
    "since_hours": 24, // 1..168 (default 24)
    "max_items": 10 // 1..50 (default 10), for all symbols together
}
// result (single text content, JSON)
{
    "items": [
        {
            "ts": "2026-05-29T13:48:00Z",
            "symbol": "BTC",
            "headline": "SEC delays ruling on spot ETF amendments",
            "source": "coindesk.com",
            "url": "https://...",
            "summary": "..."
        }
    ],
    "as_of": "2026-05-29T14:03:21Z",
    "warnings": []
}
```

## Feeds

| Queried for | Feeds |
|-------------|-------|
| Every request | Seeking Alpha market currents |
| Crypto symbols | CoinDesk, Cointelegraph |
| Other symbols | Yahoo Finance headlines for the ticker |

An item is returned when its headline or summary mentions a symbol or its
common name ("bitcoin" for `BTC`, "Apple" for `AAPL`; see
`news_mcp/aliases.py`). Each item is listed once, under the first symbol that
matches, newest first. One busy symbol can fill `max_items`; call the tool
once per symbol to avoid that.

Feeds are cached for 5 minutes. A feed larger than 10 MiB is refused.

## Environment variables

| Variable | Default | Purpose |
|----------|---------|---------|
| `NEWS_MCP_EXTRA_FEEDS` | none | More feeds to query, as comma-separated `http` or `https` URLs. Private and loopback addresses are refused. |
| `NEWS_MCP_CACHE_TTL_SEC` | `300` | How long a feed is cached. |
| `NEWS_MCP_HTTP_TIMEOUT_SEC` | `10` | Time limit for each feed. |
| `NEWS_MCP_LOG_LEVEL` | `INFO` | Python logging level. |

To install or run this handler, see the [handlers guide](../README.md).
