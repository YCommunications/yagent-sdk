# forecast_mcp: price forecasts

An example handler for the Y Vault, with two tools: `predict` forecasts one
symbol's price, and `score` compares past forecasts with what happened.

| `FORECAST_BACKEND` | Needs | Notes |
|--------------------|-------|-------|
| `naive` (default) | nothing more | A simple baseline. Reasonable for heavily traded symbols, poor when news moves the price. |
| `prophet` | `pip install -r requirements-prophet.txt` (about 5 minutes) | A statistical model. |

Prices come from `market_mcp`. With `FORECAST_NEWS_FEATURES=1`, `predict` also
uses `correlate_mcp` and `news_mcp` to attach the most relevant headline and
adjust the forecast for news sentiment. Keep the directories side by side.
`SENTIMENT_BACKEND=finbert` uses [FinBERT](../correlate_mcp/README.md#sentiment)
for this; install `../correlate_mcp/requirements-finbert.txt` in this handler's
environment too.

## Tools

### `predict`

```jsonc
// arguments
{
    "symbol": "BTC",
    "horizon": "24h", // "24h" | "7d"
    "explain": true // include `drivers` and `attached_headline`
}
// result (single text content, JSON)
{
    "symbol": "BTC",
    "horizon": "24h",
    "point": 68120.5,
    "p10": 66200.0,
    "p90": 69850.0,
    "direction": "up", // up | down | flat
    "confidence": 0.47,
    "drivers": [
        {
            "feature": "narrow_band",
            "weight": 0.20
        },
        {
            "feature": "drift_clarity",
            "weight": 0.14
        },
        {
            "feature": "history_breadth",
            "weight": 0.10
        },
        {
            "feature": "news_sentiment",
            "weight": 0.11
        },
        {
            "feature": "_diag_momentum_vs_24bar",
            "weight": 0.013
        },
        {
            "feature": "_diag_per_bar_volatility",
            "weight": 0.0042
        }
    ],
    "attached_headline": {
        "headline": "Spot ETF inflows surge",
        "source": "reuters.com",
        "url": "https://...",
        "ts": "2026-06-01T22:30:00Z",
        "sentiment": {
            "polarity": "positive",
            "score": 0.82
        },
        "event_study": {
            "car_pct": 1.81,
            "car_zscore": 1.94,
            "sign_agree": true
        },
        "n_items": 7,
        "sentiment_backend": "lexicon"
    },
    "model": "naive@2026-06-02",
    "as_of": "2026-06-02T07:30:00Z",
    "stale_seconds": 0,
    "input_stale_seconds": 47,
    "calibration": {
        "method": "isotonic",
        "raw_confidence": 0.55,
        "n_samples": 132,
        "actual_hit_rate": 0.47,
        "interval_coverage": 0.81,
        "bucket": [
            0.4,
            0.6
        ]
    },
    "warnings": []
}
```

The driver weights add up to `calibration.raw_confidence`, the model's own
estimate. Those that start with `_diag_` don't count: they describe the price
itself.

### `score`

Fetches the actual prices for forecasts whose horizon has passed, and reports
how often they were right. It covers forecasts logged in the last `hours` plus
their horizon (7 days if `horizon` is `null`):

```jsonc
// arguments
{
    "symbol": "BTC",
    "hours": 24,
    "horizon": null
}

// horizon: null → mix 24h and 7d; "24h" or "7d" to filter.
// result (single text content, JSON)
{
    "symbol": "BTC",
    "hours": 24,
    "evaluated": 8, // forecasts whose horizon elapsed
    "logged": 14, // total forecasts logged in window
    "hit_rate": 0.625,
    "interval_coverage": 0.875,
    "newly_scored": 3, // this call attached actuals to 3 rows
    "latest": {
        "as_of": "2026-06-01T22:00:00Z",
        "horizon": "24h",
        "direction": "up",
        "confidence": 0.42,
        "point": 67950.0,
        "p10": 66100.0,
        "p90": 69400.0,
        "actual_close": 69540.5,
        "actual_pct": 2.34,
        "inside_band": true,
        "correct_direction": true
    },
    "log_path": ".../com.ycomm.y-agent-receptacle/forecast_log.db",
    "warnings": []
}
```

## Confidence

`confidence` is how often similar forecasts were right in a backtest. The
server tests the model on past prices in the background when you ask for a
forecast, and again when the results are more than 24 hours old. It groups
them by confidence and reports the group's actual hit rate, between 0.05 and
0.85. `calibration.method` is then `isotonic`. Until a symbol has results, it
is `clamp` and `confidence` is the model's own estimate.

## Forecast log

Every `predict` adds a row to a SQLite database. `score` fills in the actual
prices the first time it runs after a forecast's horizon has passed.

| | Default location |
|---|---|
| macOS | `~/Library/Application Support/com.ycomm.y-agent-receptacle/forecast_log.db` |
| Linux | `${XDG_DATA_HOME:-~/.local/share}/y-agent-receptacle/forecast_log.db` |
| Windows | `%ProgramData%\Y-agent\y-agent-receptacle\forecast_log.db`; `%LOCALAPPDATA%` instead of `%ProgramData%` if the Vault isn't installed |

## Environment variables

| Variable | Default | Purpose |
|----------|---------|---------|
| `FORECAST_BACKEND` | `naive` | `naive` or `prophet`. |
| `FORECAST_LOOKBACK_HOURS` | `168` | Hours of prices given to the model. |
| `FORECAST_NEWS_FEATURES` | `0` | `1` adds the headline and news sentiment. |
| `SENTIMENT_BACKEND` | `lexicon` | `lexicon` or `finbert`, for the news features. |
| `FORECAST_CACHE_TTL_SEC` | `120` | How long a forecast is cached. |
| `FORECAST_INPUT_STALE_WARN_SEC` | `900` | Prices older than this add a warning. |
| `FORECAST_BACKTEST_REFRESH_HOURS` | `24` | Age at which the backtest runs again. |
| `FORECAST_MCP_DB_PATH` | see above | The forecast log. |
| `FORECAST_MCP_RESIDUALS` | beside the log | The backtest results. |
| `FORECAST_MCP_LOG_LEVEL` | `INFO` | Python logging level. |

To install or run this handler, see the [handlers guide](../README.md).
