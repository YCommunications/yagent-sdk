# correlate_mcp: news and price moves

An example handler for the Y Vault. Its one tool, `explain`, returns the
headlines that best match a symbol's recent price moves. It ranks them by how
unusual the move after each headline was, and by whether the headline's
sentiment agrees with the move. This shows that they happened together, not
that one caused the other.

Prices come from `market_mcp` and headlines from `news_mcp`, so keep the three
directories side by side.

## Tool

### `explain`

```jsonc
// arguments
{
    "symbol": "BTC",
    "window_hours": 6, // 1..168 (default 6)
    "top_k": 3 // 1..10 (default 3)
}

// result (single text content, JSON)
{
    "symbol": "BTC",
    "window_hours": 6,
    "price_change_pct": -2.41,
    "items": [
        {
            "headline": "SEC delays ruling on spot ETF amendments",
            "source": "reuters.com",
            "url": "https://...",
            "ts": "2026-06-01T13:48:00Z",
            "sentiment": {
                "polarity": "negative",
                "score": 0.86,
                "backend": "finbert"
            },
            "event_study": {
                "car_pct": -1.82,
                "car_zscore": -2.14,
                "post_window_min": 120,
                "pre_window_min": 240,
                "bars_used": 2,
                "sign_agree": true
            },
            "score": 3.42,
            "rationale": "BTC sold off -1.82% in the 120m after the negative (0.86) headline (large z=-2.14); price move consistent with sentiment."
        }
    ],
    "model": "finbert@2026-06-02",
    "as_of": "2026-06-02T07:30:00Z",
    "stale_seconds": 0,
    "input_stale_seconds": 32,
    "warnings": []
}
```

## How the ranking works

For each headline:

1. Add up the price returns in the 120 minutes after it, as a percentage
   (`car_pct`, the cumulative abnormal return).
2. Divide that by the price's usual variation over the 240 minutes before it.
   The result is `car_zscore`: the larger it is, the more unusual the move.
   With fewer than 4 bars before the headline, the variation of the whole
   series is used.
3. If the sentiment agrees with the direction of the move, multiply the size
   of the z-score by 1.6 and add up to 0.4 for strong sentiment. If it
   disagrees, multiply it by 0.6. Neutral sentiment leaves it as it is.

Headlines with a z-score between -0.25 and 0.25 are dropped. The `top_k` best
of the rest are returned.

## Sentiment

| `SENTIMENT_BACKEND` | Needs | Notes |
|---------------------|-------|-------|
| `lexicon` (default) | nothing more | Short lists of positive and negative finance words. |
| `finbert` | `pip install -r requirements-finbert.txt` (about 2 GB) | A language model for financial text. Downloads about 400 MB the first time. |

FinBERT loads in the background when the server starts. Until it is ready,
the word lists are used and `sentiment.backend` says
`lexicon-fallback(loading)`.

## Environment variables

| Variable | Default | Purpose |
|----------|---------|---------|
| `SENTIMENT_BACKEND` | `lexicon` | `lexicon` or `finbert`. |
| `CORRELATE_CACHE_TTL_SEC` | `60` | How long a result is cached. |
| `CORRELATE_PADDING_HOURS` | `2` | Extra hours of prices and news fetched before the window. |
| `CORRELATE_PRE_WINDOW_MIN` | `240` | Minutes before a headline that set the usual variation. |
| `CORRELATE_POST_WINDOW_MIN` | `120` | Minutes after a headline that count as its move. |
| `CORRELATE_INPUT_STALE_WARN_SEC` | `900` | Prices older than this add a warning. |
| `CORRELATE_MCP_LOG_LEVEL` | `INFO` | Python logging level. |

To install or run this handler, see the [handlers guide](../README.md).
