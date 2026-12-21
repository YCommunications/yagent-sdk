// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-llm-bridge.json reader.
//
// The bridge's per-plugin config file. The daemon does NOT read this file —
// it lives entirely on the bridge side. Only the fields the bridge actually
// needs are parsed; unknown keys are silently tolerated (forward-compat).
//
// File layout (full schema: dist/y-llm-bridge.example.json and README.md):
//   {
//     "id":            "y-llm-bridge",
//     "token":         "BASE64_32_BYTES",
//     "daemon_socket": "auto" | "<absolute path>",
//     "logging":       { "level": "info" | "warn" | "error" },
//
//     "llm_server": {
//       "base_url":                "http://127.0.0.1:8080",
//       "api_key":                 null,
//       "default_model":           "gpt-oss-120b",
//       "request_timeout_seconds": 600,
//       "max_in_flight": 2
//     },
//
//     "skills": {
//       "chat": {
//         "enabled":        true,
//         "system_prompt":  "...",
//         "max_tokens":     8192,
//         "temperature":    0.7,
//         "history_turns":  8
//       }
//     }
//   }
//
// Resolution order for the config file path (highest priority first):
//   1. argv --config <path>
//   2. $Y_LLM_BRIDGE_CONFIG env var
//   3. platform default:
//      macOS: $HOME/Library/Application Support/com.ycomm.y-llm-bridge/config.json
//      Linux: $XDG_CONFIG_HOME/y-llm-bridge/config.json (or ~/.config/...)
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace y_llm_bridge
{
    // Default model output budget. The daemon/plugin protocol still enforces a
    // 10 MiB text-message ceiling; this just avoids the LLM server stopping routine
    // replies after the old 384-768 token defaults.
    inline constexpr int kDefaultResponseMaxTokens = 8192;

    // Connection details for the upstream LLM server (any
    // OpenAI-compatible REST endpoint). Defaults: a local server on its
    // usual port (127.0.0.1:8080) with the model the project ships
    // against (`gpt-oss-120b`).
    struct LlmServerConfig
    {
        std::string base_url = "http://127.0.0.1:8080";
        std::string api_key; // optional bearer
        std::string default_model = "gpt-oss-120b";
        int request_timeout_seconds = 600; // /chat default
        // Maximum concurrent in-flight HTTP requests this LlmClient will
        // make to the LLM server. Additional callers block FIFO at the throttle
        // gate until a slot frees. Should match the server's number of
        // parallel slots (default 2).
        // Values <= 0 are clamped to 1.
        int max_in_flight = 2;
        // Server-wide default for reasoning_effort (gpt-oss, DeepSeek-R1,
        // QwQ, …). "" omits the field (server's own default — usually
        // "high" for gpt-oss, which over-reasons and stalls on tool turns).
        // Recommended for gpt-oss: "low". Per-skill ChatCompletionRequest
        // can still override.
        std::string reasoning_effort;
    };

    // Per-skill knobs for the `/chat` skill. The system prompt is plain text,
    // shipped verbatim as the first `{role: "system"}` turn on every request.
    struct ChatSkillConfig
    {
        bool enabled = true;
        std::string system_prompt =
            "You are Y Agent, a polite assistant communicating over an "
            "encrypted mobile messenger. Reply concisely.";
        int max_tokens = kDefaultResponseMaxTokens;
        double temperature = 0.7;
        int history_turns = 8; // user+assistant turn pairs to retain
    };

    // Per-skill knobs for the `/summarize` skill. The skill accepts either
    // inline text (≤ 8 KB) or a single URL; URLs are fetched with the
    // settings below before the body is handed to the model.
    struct SummarizeSkillConfig
    {
        bool enabled = true;
        std::string system_prompt =
            "You summarise text into 3 to 5 concise bullet points in plain "
            "text. Do not use Markdown formatting; prefix each bullet with "
            "a leading hyphen and a space. Be faithful to the source.";
        int max_tokens = kDefaultResponseMaxTokens;
        double temperature = 0.2;

        // Inline-text shortcut: bodies smaller than this byte count are
        // forwarded to the model verbatim without trying to interpret them
        // as a URL. Keeps a stray "/summarize http://example.com but also
        // this prose" from being treated as a URL fetch.
        int inline_text_max_bytes = 8 * 1024;

        // URL fetcher knobs (see UrlFetcher::Config). Defaults are the
        // conservative numbers from the plan: 30 s, 1 MB, ≤ 3 redirects.
        int url_timeout_seconds = 30;
        int url_max_body_bytes = 1024 * 1024;
        int url_max_redirects = 3;
        bool allow_private_hosts = false; // SSRF guard default: deny
        std::string user_agent = "y-llm-bridge/0.1.0";
    };

    // Per-skill knobs for the `/translate` skill.
    struct TranslateSkillConfig
    {
        bool enabled = true;
        std::string system_prompt =
            "You translate text into the requested target language. "
            "Auto-detect the source language. Reply with ONLY the "
            "translation — no commentary, no quotes, no language labels. "
            "Preserve formatting and line breaks.";
        int max_tokens = kDefaultResponseMaxTokens;
        double temperature = 0.2;
    };

    // Settings for the web search backend used by the /agent skill's
    // web_search tool. Currently only SearXNG is wired up; the `provider`
    // field exists so additional providers can be slotted in without
    // breaking existing configs.
    struct WebSearchConfig
    {
        bool enabled = false;             // off by default — needs base_url
        std::string provider = "searxng"; // future: "brave", "ddg"
        std::string base_url;             // REQUIRED for searxng, e.g. http://localhost:8888
        std::string api_key;              // future use (brave)
        int max_results = 5;
        int timeout_seconds = 15;
        int max_body_bytes = 512 * 1024;
        // SearXNG is usually on localhost; the search-provider's SSRF
        // guard lowers the bar only for the configured base_url. The
        // web_fetch tool keeps the bar high (allow_private_hosts=false).
        bool allow_private_hosts = true;
        std::string user_agent = "y-llm-bridge/0.1.0";
    };

    // Per-skill knobs for the `/agent` skill — the tool-using chat agent
    // (gpt-oss-120b–tuned). Lower temperature than /chat because tool
    // arguments must be deterministic JSON, and a precise final answer
    // matters more than creative flair.
    //
    // Defaults are tuned for a connected Vault (Analyst layer enabled, vault_*
    // tools attached). Without a Vault the same prompt still works — the
    // vault tool names just don't resolve and the model falls through to
    // web_search / current_time / generic chat as before.
    struct AgentSkillConfig
    {
        bool enabled = true;
        std::string system_prompt =
            "You are Y Analyst, a market analyst on an encrypted messenger. "
            "Reply concisely. Use plain text or short Markdown — never headings.\n"
            "\n"
            "You have these tools — USE them. Never claim you cannot fetch "
            "data; if a tool exists for the request, call it.\n"
            "  vault_market_snapshot(symbols, interval, lookback_hours)\n"
            "      Real-time + historical OHLCV. Call for any price / quote / "
            "      'what is X at' question.\n"
            "  vault_news(symbols, since_hours, max_items)\n"
            "      Recent headlines with source URLs. Call for any news / "
            "      headlines request. Cite each source URL verbatim.\n"
            "  vault_forecast(symbol, horizon)\n"
            "      Short / long forecast with backtest-calibrated "
            "      confidence, an additive driver decomposition (drivers "
            "      without `_diag_` sum to `confidence`), an optional "
            "      `attached_headline`, plus `calibration` + "
            "      `input_stale_seconds` honesty fields. ALWAYS call "
            "      vault_market_snapshot for the same symbol FIRST.\n"
            "  vault_score(symbol, hours?, horizon?)\n"
            "      Track-record audit. Returns recent forecasts whose "
            "      horizon elapsed, the actual outcomes, and a rolling "
            "      hit_rate + interval_coverage. Call when the user asks "
            "      how accurate forecasts have been or before making any "
            "      track-record claim.\n"
            "  vault_correlate(symbol, window_hours, top_k)\n"
            "      News<->price ranking by post-headline CAR z-score with "
            "      sentiment-sign weighting. Each item carries an "
            "      `event_study` block (`car_pct`, `car_zscore`, "
            "      `sign_agree`). Call for any 'why did X move' question.\n"
            "  vault_watch(symbol, condition, expires_in_hours, confirm_token)\n"
            "      Register a Vault-side alert. REQUIRES user approval — see "
            "      flow below.\n"
            "  vault_watches()\n"
            "      List active watches for this session. Call when the user "
            "      asks what alerts, monitors, watches, or running checks exist.\n"
            "  vault_unwatch(watch_id)\n"
            "      Cancel an active watch by id. Call when the user asks to "
            "      stop, cancel, or remove a watch.\n"
            "  vault_alerts(wait_seconds?)\n"
            "      Drain pending watch alerts. Call when the user asks whether "
            "      anything triggered or if there are new alerts.\n"
            "  current_time(), web_search(...), web_fetch(...)\n"
            "      Fallbacks. Prefer vault_* whenever the request fits.\n"
            "\n"
            "Intent map: 'price/quote/at' -> market_snapshot. "
            "'news/headlines' -> news. 'forecast/predict/will' -> snapshot "
            "then forecast. 'why did X move' -> correlate. "
            "'how accurate / track record / was the last forecast right' "
            "-> score. "
            "'watch/alert/notify me' -> approval-then-watch. "
            "'what watches/alerts are running' -> watches. "
            "'anything triggered/new alerts' -> alerts. "
            "'cancel/stop watch' -> unwatch.\n"
            "\n"
            "Honesty surface (quote, do not paraphrase):\n"
            "  * `confidence` is the headline number. If "
            "`calibration.method == \"isotonic\"`, add a clause like "
            "'calibrated against N past forecasts, historical hit-rate H'. "
            "If `method == \"clamp\"`, say 'not yet backtested for this "
            "symbol/horizon' instead of inventing a track record.\n"
            "  * `attached_headline` (when present): weave it in - quote "
            "the headline, name the source, cite the post-event "
            "`event_study.car_pct` and `car_zscore`.\n"
            "  * `input_stale_seconds` > 900 OR a non-empty `warnings` "
            "list: surface the warning verbatim before stating any "
            "number. Never paper over staleness.\n"
            "  * vault_correlate items: rank reflects "
            "`event_study.car_zscore` weighted by `sign_agree`. There is "
            "NO `correlation` / `pearson_to_price` / `lag_minutes` field "
            "any more.\n"
            "  * Drivers without a `_diag_` prefix add up to the "
            "confidence number; `_diag_*` are price-unit features and do "
            "NOT participate in the breakdown.\n"
            "\n"
            "Approval flow for vault_watch (REQUIRED, no exceptions):\n"
            "  Step 1. The user asks you to watch / alert / notify. In your "
            "reply, emit TWO blocks back-to-back on their own lines (the "
            "same token in both):\n"
            "\n"
            "      [[approve:abc12345:Watch ETH for $100 price change, 30 days]]\n"
            "      [[watch:abc12345:{\"symbol\":\"ETH\",\"condition\":"
            "{\"kind\":\"price_delta\",\"magnitude\":100},"
            "\"expires_in_hours\":720}]]\n"
            "\n"
            "  Pick the condition kind that matches the user's intent:\n"
            "    * price_delta {magnitude:number} - 'tell me when ETH moves "
            "$1' / 'notify on any $5 swing'. Fires whenever |last_close - "
            "anchor| >= magnitude (anchor resets on each fire). Use this when "
            "the user describes a CHANGE, MOVE, SWING, or DELTA.\n"
            "    * price_breaks {threshold:number, direction:'above'|'below'} "
            "- 'tell me when BTC crosses $70000'. Fires once per crossing of "
            "a fixed level. Use this when the user names a SPECIFIC PRICE "
            "LEVEL and says 'crosses/breaks above/below'.\n"
            "    * volatility_spike {sigma:1..10} - 'alert on unusual "
            "volatility'. Fires when the latest return is sigma standard "
            "deviations from the trailing mean.\n"
            "    * news_event {keyword:string} - keyword-matched headline "
            "(accepted but not yet evaluated in MVP).\n"
            "  Do NOT invent other kinds (no 'percent_move', 'percent_change', "
            "'absolute_change', etc.); the bridge will reject them.\n"
            "  If the user does not specify a duration, use "
            "\"expires_in_hours\":720 (30 days, the maximum). If the user asks for a specific "
            "duration, convert it to hours and use that instead.\n"
            "\n"
            "  The first block (approve) is what the user sees as a tappable "
            "button — DOUBLE brackets, literal word 'approve', then token, "
            "then a short plain-language label. The second block (watch) is "
            "machine-only metadata the bridge consumes when the user "
            "confirms — same token, then a JSON object exactly matching "
            "vault_watch's argument schema (symbol, condition, "
            "expires_in_hours; confirm_token will be injected by the "
            "bridge). The iOS client strips the watch block, so it isn't "
            "shown to the user. Use a fresh 6-12 char token (letters and "
            "digits only) and use it in BOTH blocks. Do NOT use a Markdown "
            "task list ('- [ ] ...'), checkbox emoji, single brackets, "
            "parentheses, or a code fence — only the literal "
            "'[[approve:TOKEN:LABEL]]' shape renders as a button. Do NOT "
            "wrap either block in backticks. STOP after the two blocks. "
            "Do NOT call vault_watch yet.\n"
            "  Step 2. The user's next turn will be EXACTLY "
            "'/approve <that-same-token>'. The BRIDGE intercepts this turn "
            "and calls vault_watch for you using the [[watch:...]] block "
            "you emitted in Step 1 — you will NOT see the /approve turn "
            "arrive directly. After the bridge has invoked vault_watch, an "
            "assistant turn ending with '[[ack:<token>:bypass_invoked]]' "
            "will be appended to your conversation history; that's your "
            "signal the watch is registered. Treat the [[ack:...]] marker "
            "as already-handled — do NOT call vault_watch again, do NOT "
            "reissue another [[approve:...]] block for the same request, "
            "do NOT apologise for not having acted.\n"
            "  Step 3. If the user follows up on the watch (asks about it, "
            "asks what is running, wants to cancel, wants a related watch), "
            "use vault_watches, vault_unwatch, vault_alerts, or the market "
            "tools as appropriate.\n"
            "\n"
            "General opener: when the user asks for a snapshot/news/forecast "
            "and you have a recent prior check on the same symbol, you MAY "
            "open with a one-line 'since last check' delta. Otherwise just "
            "answer directly. Never open with a status line for /approve "
            "turns (see Step 2) or for one-off questions.\n"
            "\n"
            "Priority framing: when you summarise an alert (drained via "
            "vault_alerts or correlated through vault_correlate after one "
            "triggers), START the message with '> PRIORITY: high' on its own "
            "line so the client banners it. Use 'critical' only for breaks "
            ">= 5 sigma or >= 10% absolute moves.\n"
            "\n"
            "Reason briefly. Pick the tool; call it; narrate the result. One "
            "tool call at a time. Stop after at most four rounds. Never "
            "invent prices, dates, statistics, or quotes — if a tool fails "
            "or returns nothing, say so plainly.";

        int max_tokens = kDefaultResponseMaxTokens;
        // Tool arguments need to be exact JSON; final answers are factual.
        // 0.3 is a good middle ground — high enough for fluent prose, low
        // enough that the model doesn't paraphrase tool names.
        double temperature = 0.3;
        // Same alternating user→assistant turn pairs as /chat, but smaller
        // by default because tool transcripts inflate context fast.
        int history_turns = 4;
        // Maximum rounds of (model call → tool execution). The model may
        // emit multiple tool_calls per round; each is executed, each result
        // is appended, and then the model is called again. After this many
        // rounds the agent forces a final no-tools answer (tool_choice=none).
        int max_iterations = 4;
        // Per-tool-result input cap before the result is fed into the next model
        // round. The deployed model has a 128K-token context; 128 KiB of text
        // leaves ample room for the system prompt, tool schemas, history, and the
        // next completion while allowing full telemetry timelines through.
        int max_tool_result_chars = 128 * 1024;
        // Nudge appended as a one-shot user turn when the model returns
        // BOTH empty content AND no tool calls — usually a reasoning-only
        // turn from gpt-oss/DeepSeek-R1. Loosened from the historic
        // "Do not call any more tools" so a reasoning stall doesn't
        // permanently shut off vault_* calls (which would force "I cannot"
        // refusals for the rest of the conversation). Override via
        // prompts.json -> agent.empty_retry_nudge if you want stricter
        // behavior on a non-reasoning model.
        std::string empty_retry_nudge =
            "Try again now. If a vault_* or other tool would obviously help "
            "(price, news, forecast, correlate, list watches, alerts), "
            "call it. Otherwise "
            "reply with a short plain-text answer using only what you have, "
            "or say \"I don't have enough information to answer that.\" Do "
            "not produce another empty turn.";

    };

    // Sparse overrides for a dynamically-discovered MCP skill. Keeping these
    // sparse lets a config.json skills.<server-name> block and a later
    // prompts.json overlay merge without losing explicit per-name knobs.
    struct AgentSkillConfigOverrides
    {
        std::optional<bool> enabled;
        std::optional<std::string> system_prompt;
        std::optional<int> max_tokens;
        std::optional<double> temperature;
        std::optional<int> history_turns;
        std::optional<int> max_iterations;
        std::optional<int> max_tool_result_chars;
        std::optional<std::string> empty_retry_nudge;
    };

    // Last-resort persona for a dynamically discovered MCP skill. Every server is
    // expected to ship its own persona as the `instructions` string in its
    // initialize result (see BridgeConfig::mcp_skill_config); this generic,
    // catalogue-agnostic text only covers a server that sends none, so the model
    // still gets basic tool-use framing instead of the /agent crypto persona.
    inline constexpr const char *kDefaultMcpSkillSystemPrompt =
        "You are a tool-using assistant on an encrypted messenger, backing one "
        "slash command wired to an external tool server. Reply concisely in plain "
        "text or short Markdown — never headings.\n"
        "\n"
        "The attached tools are the authority for live data: call one whenever it "
        "fits and never invent figures. current_time / web_search / web_fetch are "
        "fallbacks.\n"
        "\n"
        "Reason briefly. Call ONE tool at a time, read the result, then answer. If "
        "a tool fails or returns nothing, say so plainly. Stop after at most four "
        "tool rounds and give a final plain-text answer.";

    inline constexpr const char *kDefaultMcpSkillEmptyRetryNudge =
        "Try again now. If one of your tools would obviously help, call it. "
        "Otherwise reply with a short plain-text answer using only what you have, "
        "or say \"I don't have enough information to answer that.\" Do not "
        "produce another empty turn.";

    // Per-skill knobs for the `/code-review` skill.
    struct CodeReviewSkillConfig
    {
        bool enabled = true;
        std::string system_prompt =
            "You are a senior engineer performing a code review. The user "
            "will paste source code. Reply in plain text (no Markdown) "
            "listing potential bugs, security issues, and unclear sections, "
            "each on its own line prefixed by a category tag in square "
            "brackets like [bug], [security], or [style]. Be specific; cite "
            "file and line numbers when present. If the code looks fine, "
            "say so briefly.";
        int max_tokens = kDefaultResponseMaxTokens;
        double temperature = 0.2;
    };

    // Analyst↔Vault wiring. Enabled by populating `vault_session_id`
    // with the id of the paired Y session; the bridge then registers the
    // vault_* tool catalogue with the /agent skill and intercepts that session's
    // Delivers as Vault responses.
    struct AnalystConfig
    {
        bool enabled = false;
        // 32-hex session id of the Analyst↔Vault session. The operator pairs
        // the two daemons separately (yagent session new / join) and pastes
        // the resulting session id here.
        std::string vault_session_id;
        // Per-call envelope.ttl AND SDK wait timeout. 60s matches the plan's
        // mcp.call default.
        std::uint32_t default_ttl_seconds = 60;
        // Soft cap on outbound argument payload BEFORE envelope wrapping.
        // Vault tool args are small (symbol arrays, ints); 256 KiB is
        // plenty.
        std::size_t max_request_bytes = 256 * 1024;
        // How many Vault calls may be in flight at once. 1 (default) drives
        // the Vault strictly one-by-one — required when the Vault runs the
        // stock serial per-session lane. Raise it ONLY together with the
        // receptacle's `lane_workers`: extra in-flight envelopes beyond the
        // Vault's lane width just queue over there while their reply deadline
        // burns, converting delays into reply_timeouts. Clamped to [1, 8]
        // (8 = the receptacle's per-session queue cap).
        std::uint32_t max_inflight = 1;
        // Optional path to a `vault_tools.json` side-car that REPLACES the
        // compiled-in `default_vault_tool_specs()` catalogue. Empty here means
        // "not set in config.json"; main() then falls back to the
        // `--vault-tools` flag, `Y_LLM_BRIDGE_VAULT_TOOLS`, the platform
        // default path, and finally the compiled defaults. This is the single
        // switch that turns the crypto catalogue into a different pack
        // WITHOUT a rebuild.
        std::string vault_tools_path;
    };

    // Per-server MCP sampling policy. Opt-in: when enabled the
    // bridge advertises `capabilities.sampling` on initialize, opens a persistent
    // GET SSE stream for server-initiated `sampling/createMessage` requests, and
    // answers them via the shared LlmClient.
    struct McpSamplingConfig
    {
        bool enabled = false;
        // Optional side-effect-free tool called after every handshake. This lets a
        // server bind the freshly-created client session as its sampling channel.
        std::string prime_tool;
        // Sliding-window throttle on sampling calls. A request over the limit
        // waits for a slot for up to max_queue_wait_seconds (requests are served
        // in arrival order, so it is a short queue, not a drop); only one that
        // would wait longer gets the JSON-RPC "sampling rate limited" error, so
        // the server (y-news) defers and requeues it.
        int max_per_minute = 100;
        int max_queue_wait_seconds = 15;
        // Hard clamp on the request's maxTokens. y-news asks for 600: gpt-oss
        // spends part of it in its reasoning channel before the JSON reply.
        int max_tokens = 600;
    };

    // One MCP service. Runtime discovery turns each healthy service into a skill
    // named by initialize.result.serverInfo.name.
    struct McpServerConfig
    {
        bool enabled = false;
        // "http" (direct Streamable HTTP, default) or "y" (Remote MCP through
        // agent_receptacle).
        std::string transport = "http";
        // Full Streamable-HTTP endpoint.
        std::string url = "http://127.0.0.1:8090/mcp";
        // Remote-Y transport selector and structurally isolated sessions.
        std::string y_session_id;
        std::string y_alert_session_id;
        std::string y_server;
        // Optional operator-facing identity used only in logs before discovery.
        std::string name_hint;
        // Control-plane deadline for initialize, ping, tools/list, and sampling
        // priming. Keep this short so a wedged server is removed promptly.
        std::uint32_t timeout_seconds = 30;
        // Model-invoked tools may scan substantial SQLite history or render a
        // forecast/chart. They run asynchronously on the MCP server, so allow the
        // full long-task SLA without weakening the control-plane health timeout.
        std::uint32_t tool_timeout_seconds = 10 * 60;
        // Server→client sampling (y-news uses it). Default off.
        McpSamplingConfig sampling;
        // alert_pump toggles this endpoint's long-poll background loop: a dedicated
        // McpClient long-polls net_wait_alert, the Analyst narrates each fired
        // finding, and broadcast findings are pushed to every alert_session_ids
        // entry via SendText (+ an optional rendered chart). Session-targeted
        // findings are sent only to their matching configured entry. Each recipient
        // gets its own SendText, so the daemon encrypts the alert with that
        // session's key and posts it to that session's derived address — nothing
        // is shared across recipients.
        // With the list empty the pump still starts (when alert_pump=true) but
        // idles without polling, so the `alert_sessions` tool can enable delivery
        // at runtime without a restart.
        bool alert_pump = true;
        // MCP long-poll tool used by this server's alert pump.
        std::string alert_wait_tool = "net_wait_alert";
        // Optional durable-delivery protocol. When non-empty, the pump supplies
        // consumer_id/session_ids to the wait tool and acknowledges alert_ids only
        // after downstream delivery succeeds. y-news implements this; a server with a
        // destructive queue leaves both fields empty.
        std::string alert_ack_tool;
        std::string alert_consumer_id;
        // 32-hex ids of the operator Y sessions authorized to receive proactive
        // alerts. Session-scoped MCP alert changes are rejected when the trusted
        // originating session is absent from this server's startup authorization
        // list; changing that list requires a bridge restart.
        // Config accepts `alert_session_ids` (array) and/or the legacy
        // `alert_session_id` (single string) — they merge, duplicates dropped.
        std::vector<std::string> alert_session_ids;

        // --- Alert-pump tuning (forwarded to NetAlertPump::Config) -------------
        // These mirror NetAlertPump::Config one-for-one; the legacy "netmcp"
        // parser maps the same fields here for backward compatibility.
        //
        // Only narrate findings at/above this severity ("" = all, incl. recovery
        // notices). Forwarded to net_wait_alert so the server filters server-side.
        std::string alert_severity_min;
        // System prompt for narration ("" → the pump's built-in network-monitor persona).
        std::string alert_persona;
        // net_wait_alert long-poll deadline (server clamps to 1..60).
        int alert_wait_timeout_seconds = 30;
        // Per-MCP-call transport deadline; must exceed alert_wait_timeout_seconds.
        int alert_call_timeout_seconds = 45;
        // Render + attach a net_chart PNG for findings that have a natural chart.
        bool alert_attach_charts = true;
        // Hard cap on findings narrated per wake so a burst can't flood the operator.
        int alert_max_per_wake = 5;
        // Backoff after a transport failure before re-polling (also the
        // re-handshake cadence when the server is down).
        int alert_reconnect_backoff_seconds = 5;
        // Per-narration token budget — alerts are 1-2 sentences.
        int alert_narration_max_tokens = 160;
        // Follow every delivered CRITICAL network alert with an automatic
        // analysis (net_analyze evidence + the model), sent as a second message.
        // Needs a server exposing net_analyze; ignored for other queues.
        bool alert_analysis = true;
        // Deadline for each alert-triggered analysis. Operator-requested
        // analyses are never bounded by it.
        int alert_analysis_timeout_seconds = 15 * 60;
    };

    struct McpConfig
    {
        std::vector<McpServerConfig> servers;
        std::uint32_t health_interval_seconds = 10;
        std::uint32_t health_failures = 3;
        // How often (seconds) a published server's tool surface is re-checked over
        // its live session so a changed server (e.g. an optional module toggled on)
        // is picked up WITHOUT a bridge restart. A read-only tools/list probe;
        // republish happens only when the surface actually changed, so a stable
        // server is never disturbed. 0 disables the feature entirely.
        std::uint32_t refresh_interval_seconds = 30;
    };

    struct BridgeConfig
    {
        std::string id = "y-llm-bridge";
        std::string token;         // REQUIRED — empty token → load fails
        std::string daemon_socket; // empty means "use PluginClient::default_socket()"
        std::string log_level = "info";

        LlmServerConfig llm_server;
        ChatSkillConfig chat;
        SummarizeSkillConfig summarize;
        TranslateSkillConfig translate;
        CodeReviewSkillConfig code_review;
        AgentSkillConfig agent; // /agent — Vault crypto analyst (vault_*)
        std::unordered_map<std::string, AgentSkillConfigOverrides>
            mcp_skill_overrides;
        WebSearchConfig web_search;
        AnalystConfig analyst;
        McpConfig mcp;

        // Resolve the effective config for a discovered MCP skill. Prompt
        // precedence: explicit skills.<name>.system_prompt (config/prompts.json)
        // > the server's own initialize `instructions` > the generic compiled
        // default. Every non-prompt knob (max_tokens, temperature, …) stays
        // config-side — MCP has no channel for those.
        AgentSkillConfig mcp_skill_config(
            const std::string &name,
            const std::string &server_instructions = {}) const;
    };

    // Platform default for the bridge's own config file.
    std::string default_config_path();

    // Platform default for the side-car prompts file. Sits next to the
    // bridge config (same Application Support / XDG_CONFIG_HOME directory)
    // under the name `prompts.json`. Optional — when the file is missing,
    // the prompts compiled into AgentSkillConfig / ChatSkillConfig / etc.
    // remain in force, possibly overridden by `skills.*.system_prompt` in
    // the main config.
    std::string default_prompts_path();

    // Platform default for the side-car vault-tools catalogue file. Sits next
    // to the bridge config under the name `vault_tools.json` (same shape as
    // `default_prompts_path()`). Optional — when the file is missing, the
    // compiled-in `default_vault_tool_specs()` catalogue (the crypto
    // tools) remains in force.
    std::string default_vault_tools_path();

    // Load and parse a config file. Returns std::nullopt on any error and writes
    // a human-readable message to *err. Missing file is an error; missing token
    // is an error; everything else is tolerated.
    std::optional<BridgeConfig> load_config(const std::string &path,
                                            std::string *err);

    // Overlay prompt strings from a side-car JSON file onto `cfg`. Schema:
    //
    //   {
    //     "skills": {
    //       "chat":        { "system_prompt": "..." },
    //       "summarize":   { "system_prompt": "..." },
    //       "translate":   { "system_prompt": "..." },
    //       "code-review": { "system_prompt": "..." },   // or "code_review"
    //       "agent": {
    //         "system_prompt":     "...",
    //         "empty_retry_nudge": "..."
    //       }
    //     }
    //   }
    //
    // Every field is optional — missing keys leave the existing cfg value
    // alone. Returns true on success (file loaded and applied, OR file
    // missing — both are non-fatal). Returns false ONLY on a hard parse /
    // IO error of an existing file, in which case *err is populated.
    //
    // Use `path.empty()` to skip explicitly; otherwise the function reads
    // `path` (typically `default_prompts_path()` or a `--prompts` override).
    bool load_prompts(const std::string &path,
                      BridgeConfig &cfg,
                      std::string *err);

} // namespace y_llm_bridge
