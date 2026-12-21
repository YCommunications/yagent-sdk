// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Receptacle config — loaded from JSON on startup. Schema mirrors the
// per-plugin convention used by y-llm-bridge: a top-level `id` + `token`
// plus a `capabilities` block describing which handlers to register.
//
// Example:
//
//   {
//     "id":    "y-agent-receptacle",
//     "token": "<base64 from `yagent plugin register`>",
//     "daemon_socket": "auto",
//     "logging": { "level": "info" },
//     "policy": {
//       "global_tool_ceiling": [],
//       "always_require_approval": ["shell.request", "payment.intent"],
//       "approval_ttl_seconds": 600
//     },
//     "capabilities": {
//       "echo":   { "enabled": true },
//       "custom": { "enabled": false }
//     }
//   }
//
// The parser is permissive: missing keys take their compile-time defaults
// (declared inline below). A missing `token` is the only hard failure.
#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace y_agent_receptacle
{
    struct CapabilityFlag
    {
        bool enabled = false;
    };

    struct ReverseChannelConfig
    {
        bool enabled = false;
        std::chrono::milliseconds timeout = std::chrono::seconds(120);
        // Interactive bridge↔receptacle Y session that owns the LLM turn.
        std::string peer_session_id;
    };

    // One upstream MCP server the `mcp.call` handler can reach. A server is
    // either a child process (stdio transport) or a localhost HTTP endpoint
    // (Streamable HTTP transport).
    struct McpServerConfig
    {
        std::string name;      // unique label; selected by peers
        std::string transport; // "stdio" | "http"
        // stdio: argv of the child process (argv[0] is the executable).
        std::vector<std::string> command;
        // stdio: extra environment entries ("KEY=VAL") merged into the child
        // environment at spawn. Empty ⇒ inherit the receptacle process env only.
        // Populated from handler.json `command.env` (and optional inline config).
        std::vector<std::string> env;
        // http: the JSON-RPC endpoint, e.g. "http://127.0.0.1:8088/mcp".
        std::string url;
        // Deny-by-default tool ceiling. If non-empty, ONLY these tool names may
        // be invoked via tools/call. Empty ⇒ no allowlist (every tool the
        // server exposes is reachable, subject to the denylist).
        std::vector<std::string> tool_allowlist;
        // Always-denied tool names, applied AFTER the allowlist (denylist wins).
        std::vector<std::string> tool_denylist;
        // Optional server→client MCP request tunnel (sampling/createMessage).
        ReverseChannelConfig reverse_channel;
    };

    // The `mcp.call` capability section of the config.
    struct McpConfig
    {
        bool enabled = false;
        std::vector<McpServerConfig> servers;
        std::string default_server; // used when peer omits one
        std::chrono::seconds call_timeout = std::chrono::minutes(10);
        std::size_t max_result_bytes = 1024u * 1024u; // 1 MiB
        // Human-sugar wrappers (`/tools`, `/call`). Off by default — the
        // passthrough `mcp.call` capability is the core surface.
        bool enable_wrappers = false;
    };

    struct PolicyConfig
    {
        std::vector<std::string> global_tool_ceiling;
        std::vector<std::string> always_require_approval;
        std::chrono::milliseconds approval_ttl = std::chrono::minutes(10);
        std::size_t max_pending = 256;
    };

    // custom.watch / custom.alerts — the receptacle's universal alert
    // transport. SQLite-backed store + delivery live in the binary; the
    // actual condition evaluation (what fires when, what text to send) is
    // delegated to a configurable evaluator MCP server.
    //
    // The binary is intentionally kind-agnostic: a "watch" is opaque
    // `{kind, params}` to it, and an "alert" is whatever payload JSON the
    // evaluator returns. That lets third-party evaluator handlers add new
    // condition kinds without recompiling the receptacle.
    struct AlertsConfig
    {
        bool enabled = false;
        // SQLite database path. Empty ⇒ default at
        //   macOS — $HOME/Library/Application Support/com.ycomm.y-agent-receptacle/alerts.db
        //   Linux — ${XDG_DATA_HOME:-$HOME/.local/share}/y-agent-receptacle/alerts.db
        std::string db_path;
        // Name of the McpServerConfig entry the evaluator tick calls into.
        // Must match an existing mcp.servers[].name. Empty ⇒ the evaluator
        // never fires anything (registration still works; watches just
        // accumulate state until a server is configured).
        std::string evaluator_server;
        // Tool name to invoke on `evaluator_server`. The MCP contract is
        // documented in handlers/watch_eval_mcp/README.md; in short:
        //   evaluate_watches({watches, now_unix, eval_interval_bars,
        //                     eval_lookback_hours})
        //     -> {results: [{watch_id, fired, next_last_value?, payload?, error?}]}
        std::string evaluator_tool = "evaluate_watches";
        // Tick interval. The plan's "evaluate on its own clock" — too tight
        // and we hammer the upstream APIs; too loose and an alert lags.
        //
        // Default is 60 s (was 30 s pre-rate-limit-review). Reasoning: every
        // tick fans out one upstream HTTP request per UNIQUE (symbol, interval,
        // lookback) bucket. CoinGecko's free public tier is ~30 req/min/IP;
        // the analyst chat (forecast/snapshot/correlate) shares that budget.
        // At 30 s we were burning >50 % of the budget on the evaluator alone
        // before the user even typed anything. 60 s keeps a 6-symbol watchlist
        // at ~6 req/min from the evaluator (one every 10 s on average), which
        // is the user-stated comfort line. Operators may tune via
        // `eval_interval_seconds` in config.json.
        std::chrono::seconds eval_interval = std::chrono::seconds(60);
        // Per-session cap on simultaneously-active watches.
        std::size_t max_active_per_session = 32;
        // Forwarded verbatim to the evaluator; not interpreted by the binary.
        // Existed before the refactor for the C++ price-bars math; kept so
        // existing operator configs continue to work without edits.
        int eval_lookback_hours = 24;
        std::string eval_interval_bars = "1h";

        // Forwarder-trust policy. Audit C3: default is now `false`. When
        // false, a peer-supplied notify_session_id is ignored unless the
        // requesting peer's device hash is in trusted_forwarder_device_hashes
        // below. The watch's notify destination falls back to ctx.session_id
        // — i.e., alerts land on the SAME session that registered the watch.
        //
        // Why the default changed: with `true`, any paired peer could request
        // alerts be delivered to any session ID they could guess/learn,
        // including push notifications carrying attacker-influenced text.
        // The Analyst↔Vault topology still works after the flip —
        // operators just have to opt in by listing the Analyst bridge's
        // device hash in trusted_forwarder_device_hashes (or set
        // `trust_all_forwarders=true` explicitly if they prefer the old
        // permissive behaviour). register.sh emits the needed YAML stub.
        bool trust_all_forwarders = false;

        // Allowlist consulted only when trust_all_forwarders=false. Peer
        // device hashes permitted to set a notify_session_id different from
        // ctx.session_id when registering a watch.
        std::vector<std::string> trusted_forwarder_device_hashes;
    };

    // Per-handler operator override consulted when merging `handlers.d/`
    // manifests. A missing entry means "use the manifest's `enabled_by_default`".
    struct HandlerOverride
    {
        // tri-state: -1 unset, 0 false, 1 true. The loader treats unset as
        // "fall back to the manifest's enabled_by_default".
        int enabled_override = -1;
    };

    struct ReceptacleConfig
    {
        std::string id = "y-agent-receptacle";
        std::string token;
        std::string daemon_socket; // empty ⇒ default plugin socket
        std::string log_level = "info";

        // Worker threads per session lane (top-level "lane_workers" in
        // config.json). 1 = strictly serial per session (the historical
        // default). The Vault deployment raises this so concurrent Analyst
        // tool calls — which all arrive on the single paired session — can
        // overlap instead of head-of-line blocking behind one slow mcp.call.
        int lane_workers = 1;

        PolicyConfig policy;

        // Defaults reflect what `register.sh` provisions: echo on, custom off.
        // Operators turn on custom only if they want the dummy passthrough
        // surface (the reference handler in capability_handler.h).
        CapabilityFlag echo{/*enabled=*/true};
        CapabilityFlag custom{/*enabled=*/false};

        // `mcp.call` — disabled until at least one server is configured.
        McpConfig mcp;

        // Vault-side watches and alerts.
        AlertsConfig alerts;

        // Per-handler enable overrides keyed by manifest `name`. Populated
        // from the optional top-level `handlers` block in config.json.
        std::map<std::string, HandlerOverride> handler_overrides;

        // Names that drop-in handler manifests may read via
        // `${VAR}` / `${VAR:-default}` in `command.argv`, `command.env`,
        // and `url`. Empty by default — the receptacle does not know which
        // env vars any specific handler wants and MUST NOT bake handler-
        // specific names into the binary. Operators declare what they need
        // via `allowed_passthrough_vars` in config.json, or `register.sh`
        // writes the list when it provisions known handlers.
        std::vector<std::string> allowed_passthrough_vars;
    };

    // Per-platform default config path:
    //   macOS — $HOME/Library/Application Support/com.ycomm.y-agent-receptacle/config.json
    //   Linux — ${XDG_CONFIG_HOME:-$HOME/.config}/y-agent-receptacle/config.json
    std::string default_config_path();

    // Parse a config file. err receives a human-readable explanation on failure.
    std::optional<ReceptacleConfig> load_config(const std::string &path,
                                                std::string *err = nullptr);

} // namespace y_agent_receptacle
