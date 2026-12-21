# watch_eval_mcp: alert conditions

An example handler for the Y Vault that decides when an alert fires. The
receptacle stores the watches, calls this server's one tool,
`evaluate_watches`, with all active watches on every tick, and delivers the
alerts it returns. The conditions, the data they need and the alert text all
live here, so you can change them without rebuilding the receptacle.

It supports four kinds of watch: `price_breaks`, `price_delta`,
`volatility_spike` and `news_event`. Prices come from `market_mcp` and
headlines from `news_mcp`, so keep the three directories side by side.

## The `evaluate_watches` tool

```jsonc
// args
{
    "watches": [
        {
            "watch_id": "01H...",
            "session_id": "sess-A",
            "notify_session_id": "sess-A",
            "peer_device_hash": "...",
            "symbol": "BTC",
            "kind": "price_breaks", // the receptacle does not interpret it
            "params": {
                "threshold": 70000,
                "direction": "above"
            },
            "last_value": {}, // state from the previous tick
            "created_at_unix": 1700000000,
            "last_check_unix": 0,
            "last_fire_unix": 0
        },
    ...
    ],
    "now_unix": 1700000300,
    "eval_interval_secs": 30,
    "eval_interval_bars": "1h",
    "eval_lookback_hours": 24
}

// returns
{
    "results": [
        {
            "watch_id": "01H...",
            "fired": true,
            "next_last_value": { /* persisted as opaque JSON */},
            "payload": { // present when the watch fired; sent to the peer unchanged
                "protocol": "y-agent/1",
                "capability": "custom.alert",
                "content_type": "application/json",
                "payload": {
                    "watch_id": "01H...",
                    "notify_session_id": "sess-A",
                    "symbol": "BTC",
                    "triggered_at": "2026-...",
                    "condition": {
                        "kind": "price_breaks", ...
                    },
                    "snapshot_ref": {
                        "price": 70100, ...
                    },
                    "correlated_news_ref": null,
                    "text": "BTC broke above 70000 (now 70100)."
                }
            }
            // "error": "..." if the watch could not be evaluated
        },
    ...
    ]
}
```

`next_last_value` is always present, also when `fired` is `false`. The
receptacle stores it and passes it back as `last_value` on the next tick:
`price_delta` keeps its reference price there, and `news_event` remembers what
it has already reported.

## Adding a kind of watch

1. Add a function in `watch_eval_mcp/conditions.py`.
2. Call it from `_evaluate_batch()` in `watch_eval_mcp/server.py`.
3. If it needs other data, extend `watch_eval_mcp/data.py`.
4. Add tests in `tests/test_conditions.py`.

## Environment variables

| Variable | Default | Purpose |
|----------|---------|---------|
| `WATCH_EVAL_MCP_OFFLINE` | `0` | `1` fetches nothing and returns an error for every watch. For tests. |
| `WATCH_EVAL_MCP_LOG_LEVEL` | `INFO` | Python logging level. |

The `market_mcp` and `news_mcp` variables for caching and time limits apply
here too, except `MARKET_MCP_CACHE_TTL_SEC`.

## Tests

In the virtual environment described in the [handlers guide](../README.md):

```bash
pip install pytest
python3 -m pytest tests
```
