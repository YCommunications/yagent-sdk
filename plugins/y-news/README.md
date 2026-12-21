# News MCP service

y-news is a **sample Python MCP service**. Modify `plugins/y-news/` to
collect your own feeds or add tools. It stores articles in SQLite. The
[LLM bridge](../llm_bridge/README.md) exposes its tools as `/ynews` on
your phone and forwards alerts.

```mermaid
---
config:
  htmlLabels: false
  flowchart:
    minNodeWidth: 0
    padding: 10
    rankSpacing: 28
    wrappingWidth: 200
---
flowchart LR
    accTitle: y-news connections
    accDescr: y-news collects news feeds into its archive and serves MCP on 127.0.0.1:8091. The LLM bridge uses it with your LLM and reaches the phone through yagentd over a Y session.

    feeds["News feeds"] --> news["y-news<br/>archive and MCP<br/>on 127.0.0.1:8091"]
    news <-->|MCP| bridge["y-llm-bridge"]
    bridge <--> model["Your LLM"]
    bridge <--> daemon["yagentd"]
    daemon <-->|Y session| phone["Y Communicator"]
```

Your model does the language work through the bridge: it writes the English
summaries and judges which stories match your watches. While the model is
unreachable, new articles wait in a queue. Major breaking stories still
surface with their original title.

## Install

Use Python 3.11+ with `venv` (3.13 on Windows on Arm). For `/ynews` on
your phone, run `./install.py --with bridge --with news` from the SDK root
(`python install.py --with bridge --with news` on Windows). Choosing only
`news` installs the local MCP service without configuring the bridge.

To install the service separately, use the scripts below.

### macOS and Linux

```bash
cd plugins/y-news
./scripts/install.sh --enable-service      # a LaunchAgent, or a systemd --user unit
./scripts/uninstall.sh                     # add --purge-data --purge-venv to delete the archive and venv
```

On Linux, `--system` installs a unit that starts at boot under an existing
account. The SDK installer sets this up for you. By hand, pass a config
whose `store.db_path` is `/opt/y-news/data/ynews.db`, because the service
can't write under `/etc`:

```bash
sudo ./scripts/install.sh --system --enable-service --run-as-user <user> --config my-config.json
sudo ./scripts/uninstall.sh --system       # add --purge-data to delete /etc/y-news too
```

A system uninstall always removes `/opt/y-news`, including the archive.
Without `--enable-service`, the installer only builds the virtualenv. Use
`--python python3.11` to choose the interpreter.

### Windows

The scheduled task `\Y-agent\y-news` starts at boot under the installing
account and restarts after a failure. From an elevated PowerShell:

```powershell
cd plugins\y-news
powershell -ExecutionPolicy Bypass -File scripts\install-windows.ps1     # options: -Port -Python -Config -RunAsUser
Get-ScheduledTask -TaskPath '\Y-agent\' -TaskName y-news                 # status
powershell -ExecutionPolicy Bypass -File scripts\uninstall-windows.ps1   # add -Purge to delete the config, archive and logs
```

On Windows on Arm, `requirements.txt` caps `cryptography` at 46.0.3, the
last release with an arm64 wheel. A later one would need Rust and OpenSSL
to build.

### Where things go

On macOS, the SDK installer copies y-news to
`~/Library/Application Support/com.ycomm.y-news/`. Use that directory in
place of `plugins/y-news/` below. The standalone per-user script runs in
place. On Linux, the SDK installer uses `--system`.

| | macOS and Linux (per user) | Linux (`--system`) | Windows |
|---|---|---|---|
| Program and venv | `plugins/y-news/` | `/opt/y-news/` | `%ProgramFiles%\Y-agent\y-news\` |
| Config | `plugins/y-news/config.json` | `/etc/y-news/config.json` | `%ProgramData%\Y-agent\y-news\config.json` |
| Archive | `plugins/y-news/data/ynews.db` | `/opt/y-news/data/ynews.db` | `%ProgramData%\Y-agent\y-news\data\ynews.db` |
| Logs | `plugins/y-news/data/` | `/var/log/y-news/` | `%ProgramData%\Y-agent\y-news\logs\` |

The installers create `config.json` from `config.example.json` on the first
install and keep it on later runs, unless you pass `--config`. Restart the
service after you edit it.

### Running it by hand

```bash
cd plugins/y-news
cp config.example.json config.json
python3.11 -m venv .venv
.venv/bin/pip install -r requirements.txt
.venv/bin/python -m y_news.main --config config.json     # serves http://127.0.0.1:8091/mcp
.venv/bin/pytest test
```

```powershell
cd plugins\y-news
copy config.example.json config.json
py -3 -m venv .venv
.venv\Scripts\python -m pip install -r requirements.txt
.venv\Scripts\python -m y_news.main --config config.json
.venv\Scripts\python -m pytest test
```

`news_chart` draws its images with matplotlib and networkx. Install both
into the virtualenv to enable it. Without them, it returns a note instead.

## Connect it to the bridge

If you installed both samples together, the installer configured this
connection. Otherwise, add this entry to the bridge's `mcp.servers` and
restart the bridge.

```json
{
    "enabled": true,
    "name_hint": "ynews",
    "url": "http://127.0.0.1:8091/mcp",
    "timeout_seconds": 30,
    "alert_pump": true,
    "alert_wait_tool": "news_wait_alert",
    "alert_ack_tool": "news_ack_alert",
    "alert_consumer_id": "ynews-primary",
    "alert_session_ids": ["<session id>"],
    "sampling": {
        "enabled": true,
        "prime_tool": "news_status",
        "max_per_minute": 100,
        "max_queue_wait_seconds": 15,
        "max_tokens": 600
    }
}
```

`sampling` lets y-news use your model. Keep `max_tokens` at 600 or more,
or summaries are cut short. To check it, call `news_status`: `sampling_live`
is true while a bridge that can sample is connected, and `sampling` shows
whether the model behind it is answering now (`ready`, `retry_in_secs`,
`last_error`). `add-session.py --alerts ynews` adds a phone to
`alert_session_ids`. See the bridge guide for the
[alert commands](../llm_bridge/README.md#mcp-servers).

## Sources

The example config lists more than 40 international feeds in several
languages. Each source is configuration, not code:

```json
{
    "name": "dw-en-top",
    "kind": "rss",
    "url": "https://rss.dw.com/rdf/rss-en-top",
    "language": "en",
    "region": "DE",
    "weight": 1.0,
    "enabled": true,
    "group": "dw",
    "origin": "independent_foreign"
}
```

| Field | Notes |
|---|---|
| `name` | A unique, stable name. |
| `kind` | `rss`, `atom`, `gdelt`, `json` or `mcp`. |
| `group`, `origin` | Optional. With `alerts.use_source_groups`, feeds in one group count as one publisher when y-news decides how widely a story is reported. |
| `api_key_env` | For `json` sources: the environment variable that holds the API key. Never put secrets in the config. |
| `min_interval_secs` | Optional. The shortest time between polls of this source. The default is `collector.min_source_interval_secs` (60 s). |

To add sources without editing the main list, put JSON files in
`sources.d/` next to the config. Each file holds a list of sources, or an
object with a `sources` list. Names must stay unique.

**What a poll downloads.** Feeds also list old items, so y-news admits an
item by its published date. A source's first poll takes the last day
(`collector.first_poll_lookback_secs`). Later polls take everything since the
last successful poll, minus one hour of overlap for late items
(`poll_overlap_secs`), and never more than eight hours back
(`max_lookback_secs`). Items without a published date are skipped.
`news_status` counts skipped items per source. Each response is limited to
10 MiB (`collector.max_body_bytes`).

Every result that cites an article includes `published_at`, in the server's
time zone, for example `2026-11-18 06:05 PST`, or the date alone when the
feed gives no time.

## Alerts and watches

Ask from the phone, for example "alert me about elections in France". The
model adds a watch with `news_watch`. A watch subject is plain language and
is matched by meaning, not by keywords. When a story matches, the bridge
delivers one alert to the conversation that asked. The same story alerts
again only when it reports a new development (at most every 15 minutes,
`alerts.development_min_secs`), or when its severity rises or twice as many
sources carry it (at most every 30 minutes, `alerts.cooldown_secs`).

Each story is scored from 0 to 1 against each watch. It must reach
`alerts.relevance_min` (0.35) to alert; a watch can set its own
`relevance_min`. Raise it for fewer, closer alerts.

Big stories that match no watch are not sent by default. Set
`alerts.breaking_scope` to `watchers` to send them to conversations that
hold any watch, or to `all` for every alert conversation.

## Tools

The example config enables all three optional modules, so the server offers
15 tools. Results come from the archive; a tool call never fetches a feed.
Times such as `since` and `as_of` are Unix seconds.

**Core**

| Tool | What it returns |
|---|---|
| `news_status` | Service state, per-source health, archive statistics and the model connection. |
| `news_headlines(topic, region, language, limit)` | Recent headlines, newest first, with the original title and an English headline. |
| `news_watch(action, subject, ...)` | `add`, `remove` or `list` the conversation's watches. Options: `severity_min`, `expires`, `relevance_min`, and `mode` (`observed`, `forecast` or `both`) with `probability_min` and `probability_delta_min` for forecast watches. |
| `news_wait_alert(timeout, ...)`, `news_ack_alert(consumer_id, alert_ids)` | Used by the bridge to wait for alerts and confirm delivery. An unconfirmed alert is sent again. |

**Query module** (`modules.query`)

| Tool | What it returns |
|---|---|
| `news_search(query, since, until, region, limit)` | Stories that best match a free-text query. |
| `news_story(story_id)` | One story in full: articles in order, sources and summary revisions. |
| `news_digest(period)` | Top stories of the last `hour`, `day` (default) or `week`, grouped by topic. |

**Events module** (`modules.events`)

| Tool | What it returns |
|---|---|
| `news_events(since, min_weight, episode_id, limit)` | Events, the episodes that group them and how they relate. |
| `news_chart(kind, window)` | A PNG chart: `graph`, `volume`, `map`, `timeline` or `state`, over a `day`, `week` or `month`. |

**Forecast module** (`modules.forecast`, which also turns on events)

| Tool | What it returns |
|---|---|
| `news_forecast(query, episode_id, status, limit)` | Scored predictions for a topic, resolved automatically. |
| `news_forecast_history(forecast_id)` | How one forecast's probability changed, and its outcome. |
| `news_forecast_explain(forecast_id)` | What drives one forecast, with its evidence. |
| `news_scenarios(query, episode_id, limit)` | Escalation, continuation and de-escalation branches with probabilities. |
| `news_forecast_score(family, bins)` | Accuracy and calibration of resolved forecasts. |

Forecasts need weeks of collected events. Until then, probabilities stay
close to the base rate.

Most query, event and forecast tools also accept `as_of` to answer as of an
earlier time. In the SDK,
[`plugins/y-news/docs/AGENT_GUIDE.md`](docs/AGENT_GUIDE.md) describes what to
ask from the phone.

## Support

Feedback and issues: support@y-communications.com.
