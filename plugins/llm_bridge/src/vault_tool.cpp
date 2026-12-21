// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// VaultTool — see include/y_llm_bridge/vault_tool.h for contract.
#include "y_llm_bridge/vault_tool.h"
#include "y_llm_bridge/log_line.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        // Human-readable reason out of a receptacle error body. Two shapes are
        // in use: the PolicyEngine's {"error":"policy_denied","detail":"…"} and
        // a handler's {"error":"<message>","code":"<code>"}. Returns "" when the
        // body is not one of those (or not JSON at all).
        std::string vault_error_reason(const std::string &response_json)
        {
            if (response_json.empty())
                return {};
            auto body = json::parse(response_json, nullptr,
                                    /*allow_exceptions=*/false);
            if (body.is_discarded() || !body.is_object())
                return {};
            const std::string err = body.value("error", std::string{});
            const std::string detail = body.value("detail", std::string{});
            const std::string code = body.value("code", std::string{});
            if (!detail.empty())
                return err.empty() ? detail : (err + " (" + detail + ")");
            if (!err.empty())
                return code.empty() ? err : (err + " [" + code + "]");
            return {};
        }
    } // namespace

    VaultTool::VaultTool(VaultToolSpec spec,
                         std::shared_ptr<VaultClient> client)
        : spec_(std::move(spec)), client_(std::move(client)) {}

    ToolResult VaultTool::invoke(const std::string &arguments_json)
    {
        return invoke_impl(arguments_json, {});
    }

    ToolResult VaultTool::invoke_for_session(const std::string &session_id,
                                             const std::string &arguments_json)
    {
        return invoke_impl(arguments_json, session_id);
    }

    ToolResult VaultTool::invoke_impl(const std::string &arguments_json,
                                      const std::string &origin_session_id)
    {
        ToolResult out;
        if (!client_)
        {
            out.ok = false;
            out.error_message = "vault client not configured";
            LogLine() << "[vault_tool] invoke FAIL early: name=" << spec_.name
                      << " reason=client_not_configured\n";
            return out;
        }

        const auto timeout = std::chrono::seconds(spec_.ttl_seconds == 0
                                                      ? 60
                                                      : spec_.ttl_seconds);

        // Diagnostic: log entry with the full wire-binding so we can correlate
        // an LLM-facing tool name to which MCP server / native handler it
        // actually targets, plus the ttl that will be enforced waiting for a
        // reply.
        LogLine() << "[vault_tool] invoke: name=" << spec_.name
                  << " capability=" << spec_.capability
                  << " mcp_server=" << spec_.mcp_server
                  << " mcp_tool=" << spec_.mcp_tool
                  << " approval=" << (spec_.requires_user_approval ? "yes" : "no")
                  << " ttl_s=" << timeout.count()
                  << " args_bytes=" << arguments_json.size()
                  << "\n";

        // Dashboard marker: a clean "Analyst used tool X" event the dashboard can
        // render without scraping the free-text diagnostic above.
        LogLine() << "[bridge] EVT tool_call session="
                  << (origin_session_id.empty() ? std::string("-")
                                                : origin_session_id.substr(0, 8))
                  << " tool=" << spec_.name
                  << " capability=" << spec_.capability << "\n";

        VaultClient::CallResult cr;
        if (spec_.capability == "mcp.call")
        {
            cr = client_->call_mcp(spec_.mcp_server, spec_.mcp_tool,
                                   arguments_json, timeout);
        }
        else
        {
            cr = client_->call_custom(spec_.capability, arguments_json,
                                      spec_.requires_user_approval, timeout);
        }

        // Diagnostic: log the call's wire outcome BEFORE the error-tag mapping
        // below munges it. Bridge operators care about the raw tag (timeouts
        // vs policy denials vs send failures route to different fixes).
        LogLine() << "[vault_tool] result: name=" << spec_.name
                  << " wire_ok=" << (cr.ok ? "true" : "false")
                  << " raw_error=" << (cr.error.empty() ? std::string("<none>") : cr.error)
                  << " response_bytes=" << cr.response_json.size()
                  << "\n";

        if (!cr.error.empty() && cr.response_json.empty())
        {
            // Wire-level failure. Map common tags to user-readable strings
            // for the LLM (which sees this as a role=tool message and decides
            // whether to retry or apologise).
            const std::string &e = cr.error;
            if (e == "reply_timeout")
                out.error_message =
                    "Vault did not respond in time. The tool call timed out; try again or proceed without it.";
            else if (e == "not_paired")
                out.error_message =
                    "Analyst and Vault are not paired right now. Tool unavailable.";
            else if (e == "not_bound")
                out.error_message =
                    "Analyst plugin is not bound to the Vault session. Configuration error.";
            else if (e == "send_failed")
                out.error_message =
                    "Failed to deliver the request to the Vault.";
            else if (e == "ack_timeout")
                out.error_message =
                    "Daemon did not acknowledge the send.";
            else if (e == "envelope_invalid")
                out.error_message =
                    "Vault returned an unparseable response envelope.";
            else if (e == "request_too_large")
                out.error_message =
                    "Request arguments too large.";
            else
                out.error_message =
                    "Vault tool error: " + cr.error;
            return out;
        }

        // Happy path. The LLM gets the JSON-RPC response (or native body)
        // verbatim — the plan deliberately keeps this passthrough so the
        // model "sees what an MCP client would see."
        out.ok = cr.ok;
        out.content = cr.response_json;
        if (!cr.error.empty())
        {
            // Wire OK but the Vault rejected at the policy/handler layer. The
            // raw tag ("vault_rejected") says nothing on its own — the receptacle
            // puts the actual reason in the reply body, as either
            // {"error":"policy_denied","detail":"…"} (PolicyEngine) or
            // {"error":"…","code":"…"} (handler). Lift it into error_message so
            // the reason reaches the LLM's role=tool message AND the user-visible
            // bypass reply, instead of being stranded in a body nobody prints.
            out.error_message = cr.error;
            const std::string reason = vault_error_reason(cr.response_json);
            if (!reason.empty())
                out.error_message += ": " + reason;
        }
        // Defence-in-depth: a `pending_approval` body means the approval
        // round-trip did NOT complete (the receptacle replied with capability
        // "approval", which is not a "<cap>.error", so cr.ok is true). Never
        // let that masquerade as a successful registration — the watch was
        // NOT persisted. VaultClient::dispatch normally completes the
        // round-trip for approval-gated calls, so reaching here indicates the
        // resubmit itself was re-challenged or the body was malformed.
        if (out.ok && !out.content.empty())
        {
            auto parsed = json::parse(out.content, nullptr,
                                      /*allow_exceptions=*/false);
            if (!parsed.is_discarded() && parsed.is_object() &&
                parsed.value("status", "") == "pending_approval")
            {
                out.ok = false;
                out.error_message =
                    "Vault returned a pending-approval challenge; the request "
                    "was not executed (approval round-trip did not complete).";
                LogLine() << "[vault_tool] result: name=" << spec_.name
                          << " pending_approval body treated as failure\n";
                return out;
            }
        }
        if (out.ok && spec_.name == "vault_watch" && !origin_session_id.empty())
        {
            try
            {
                auto parsed = json::parse(out.content);
                if (parsed.is_object() && parsed.contains("watch_id") &&
                    parsed["watch_id"].is_string())
                {
                    client_->remember_watch_route(parsed["watch_id"].get<std::string>(),
                                                  origin_session_id);
                }
            }
            catch (const std::exception &)
            {
                // Non-JSON success bodies are not expected for custom.watch,
                // but they should not turn a registered watch into a user error.
            }
        }
        return out;
    }

    // ----- Default spec catalogue ---------------------------------------------

    namespace
    {

        constexpr const char *kSchemaMarketSnapshot = R"({
  "type": "object",
  "properties": {
    "symbols":        {"type":"array","items":{"type":"string"},"minItems":1,"maxItems":16},
    "interval":       {"type":"string","enum":["1m","5m","15m","1h","1d"],"default":"1h"},
    "lookback_hours": {"type":"integer","minimum":1,"maximum":720,"default":168}
  },
  "required": ["symbols"]
})";

        constexpr const char *kSchemaForecast = R"({
  "type": "object",
  "properties": {
    "symbol":  {"type":"string"},
    "horizon": {"type":"string","enum":["24h","7d"]},
    "explain": {"type":"boolean","default":true}
  },
  "required": ["symbol","horizon"]
})";

        constexpr const char *kSchemaScore = R"({
  "type": "object",
  "properties": {
    "symbol":  {"type":"string"},
    "hours":   {"type":"integer","minimum":1,"maximum":720,"default":24,
                 "description":"How far back to roll up the scorecard."},
    "horizon": {"type":["string","null"],"enum":["24h","7d",null],"default":null,
                 "description":"null = mix both horizons; otherwise filter to one."}
  },
  "required": ["symbol"]
})";

        constexpr const char *kSchemaNews = R"({
  "type": "object",
  "properties": {
    "symbols":     {"type":"array","items":{"type":"string"},"minItems":1},
    "since_hours": {"type":"integer","minimum":1,"maximum":168,"default":24},
    "max_items":   {"type":"integer","minimum":1,"maximum":50,"default":10}
  },
  "required": ["symbols"]
})";

        constexpr const char *kSchemaCorrelate = R"({
  "type": "object",
  "properties": {
    "symbol":       {"type":"string"},
    "window_hours": {"type":"integer","minimum":1,"maximum":168,"default":6},
    "top_k":        {"type":"integer","minimum":1,"maximum":10,"default":3}
  },
  "required": ["symbol"]
})";

        constexpr const char *kSchemaWatch = R"({
  "type": "object",
  "properties": {
    "symbol": {"type":"string"},
    "condition": {
      "oneOf": [
        {"type":"object","properties":{
          "kind":{"const":"price_breaks"},
          "threshold":{"type":"number"},
          "direction":{"enum":["above","below"]}},
         "required":["kind","threshold","direction"]},
        {"type":"object","properties":{
          "kind":{"const":"price_delta"},
          "magnitude":{"type":"number","exclusiveMinimum":0}},
         "required":["kind","magnitude"]},
        {"type":"object","properties":{
          "kind":{"const":"volatility_spike"},
          "sigma":{"type":"number","minimum":1,"maximum":10}},
         "required":["kind","sigma"]},
        {"type":"object","properties":{
          "kind":{"const":"news_event"},
          "keyword":{"type":"string","minLength":1}},
         "required":["kind","keyword"]}
      ]
    },
    "expires_in_hours": {"type":"integer","minimum":1,"maximum":720,"default":720},
    "confirm_token":    {"type":"string","description":"Required; the token the user confirmed."}
  },
  "required": ["symbol","condition","confirm_token"]
})";

        constexpr const char *kSchemaWatches = R"({
  "type": "object",
  "properties": {},
  "additionalProperties": false
})";

        constexpr const char *kSchemaUnwatch = R"({
  "type": "object",
  "properties": {
    "watch_id": {"type":"string","description":"The watch id returned by vault_watch or vault_watches."}
  },
  "required": ["watch_id"]
})";

        constexpr const char *kSchemaAlerts = R"({
  "type": "object",
  "properties": {
    "wait_seconds": {"type":"integer","minimum":0,"maximum":60,"default":0,
                      "description":"Optional long-poll wait for a new alert before returning."}
  }
})";

    } // namespace

    std::vector<VaultToolSpec> default_vault_tool_specs()
    {
        std::vector<VaultToolSpec> v;
        v.reserve(9);

        {
            VaultToolSpec s;
            s.name = "vault_market_snapshot";
            s.description =
                "Fetch real-time and historical OHLCV (open/high/low/close/volume) "
                "for one or more market symbols. Use when you need current prices, "
                "recent ranges, or before producing a forecast.";
            s.parameters_schema_json = kSchemaMarketSnapshot;
            s.capability = "mcp.call";
            s.mcp_server = "market";
            s.mcp_tool = "snapshot";
            s.ttl_seconds = 60;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_forecast";
            s.description =
                "Produce a short- or long-horizon forecast for one symbol with "
                "backtest-calibrated confidence, an additive driver "
                "decomposition (drivers without a `_diag_` prefix sum to "
                "`confidence`), and an optional `attached_headline` carrying "
                "the top correlated news item + its post-event CAR. The "
                "response also exposes `calibration.method`, "
                "`calibration.n_samples`, `calibration.actual_hit_rate`, and "
                "`input_stale_seconds` so the narration stays honest. Use "
                "after fetching a snapshot. NEVER call this without a recent "
                "market_snapshot for the same symbol.";
            s.parameters_schema_json = kSchemaForecast;
            s.capability = "mcp.call";
            s.mcp_server = "forecast";
            s.mcp_tool = "predict";
            // Interactive bound. The forecast handler itself is fast (warm
            // subprocess, naive backend, CoinGecko fast-return), so the long
            // pole is the Analyst<->Vault relay round-trip. This TTL is the
            // ceiling on how long a single forecast can pin the serial
            // per-session lane before it frees up for queued messages; 60 s
            // tolerates a slow relay poll while still bounding the chat stall.
            // (The non-interactive alerts evaluator uses a higher floor of its
            // own — see agent_receptacle/src/alerts.cpp.)
            s.ttl_seconds = 60;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_score";
            s.description =
                "Audit the forecast system against reality. Walks recent "
                "forecasts whose horizon has elapsed, fetches the actual "
                "close from market data, and returns hit_rate, "
                "interval_coverage, and a `latest` block (last forecast + "
                "the actual outcome). Use when the user asks how accurate "
                "the forecasts have been, before making any track-record "
                "claim, or to back up a confidence number in narration.";
            s.parameters_schema_json = kSchemaScore;
            s.capability = "mcp.call";
            s.mcp_server = "forecast";
            s.mcp_tool = "score";
            s.ttl_seconds = 60;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_news";
            s.description =
                "Pull recent headlines relevant to a symbol set. Use to ground "
                "any claim about WHY a price moved. Always cite the source URL "
                "in your reply.";
            s.parameters_schema_json = kSchemaNews;
            s.capability = "mcp.call";
            s.mcp_server = "news";
            s.mcp_tool = "fetch";
            s.ttl_seconds = 30;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_correlate";
            s.description =
                "Given a symbol and a recent time window, return the news "
                "items with the largest post-headline abnormal price moves "
                "(cumulative abnormal return / CAR z-score), weighted by "
                "sentiment-sign agreement, with FinBERT sentiment and a "
                "rationale. Each item carries an `event_study` block "
                "(`car_pct`, `car_zscore`, `post_window_min`, `sign_agree`) "
                "and an `input_stale_seconds`/`warnings` freshness signal. "
                "Use to answer 'why did X move?'. Surface co-occurrence, "
                "not causation.";
            s.parameters_schema_json = kSchemaCorrelate;
            s.capability = "mcp.call";
            s.mcp_server = "correlate";
            s.mcp_tool = "explain";
            s.ttl_seconds = 60;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_watch";
            s.description =
                "Register a Vault-side watch. Vault evaluates on its own clock "
                "and pushes an alert when triggered. Supported condition kinds: "
                "price_delta {magnitude} (any move >= magnitude), price_breaks "
                "{threshold,direction} (crossing a fixed level), volatility_spike "
                "{sigma}, news_event {keyword}. If the user does not specify a "
                "duration, set expires_in_hours to 720 (30 days). ALWAYS request user "
                "approval before calling this — embed an [[approve:<token>:<label>]] "
                "block in your reply and only fire the tool after the user confirms.";
            s.parameters_schema_json = kSchemaWatch;
            s.capability = "custom.watch";
            s.requires_user_approval = true;
            s.ttl_seconds = 30;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_watches";
            s.description =
                "List active Vault-side watches for this session. Use when the "
                "user asks what alerts, monitors, watches, or running price "
                "checks are currently active.";
            s.parameters_schema_json = kSchemaWatches;
            s.capability = "custom.watches";
            s.ttl_seconds = 30;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_unwatch";
            s.description =
                "Cancel a previously registered Vault-side watch by watch_id. "
                "Use when the user asks to stop, cancel, or remove a watch.";
            s.parameters_schema_json = kSchemaUnwatch;
            s.capability = "custom.unwatch";
            s.ttl_seconds = 30;
            v.push_back(std::move(s));
        }
        {
            VaultToolSpec s;
            s.name = "vault_alerts";
            s.description =
                "Drain pending alerts produced by active Vault watches for this "
                "session. Use when the user asks whether anything triggered or "
                "whether there are new watch alerts.";
            s.parameters_schema_json = kSchemaAlerts;
            s.capability = "custom.alerts";
            s.ttl_seconds = 70;
            v.push_back(std::move(s));
        }
        return v;
    }

    // ----- Data-driven catalogue (vault_tools.json side-car) ----------------

    namespace
    {

        // Decode one tool object into `out`. On any required-field problem, writes
        // a human-readable reason into `why` and returns false so the caller can
        // fail-safe to the compiled defaults (a half-built catalogue is worse than
        // the known-good defaults).
        bool spec_from_json(const json &o, VaultToolSpec &out, std::string &why)
        {
            if (!o.is_object())
            {
                why = "tool entry is not a JSON object";
                return false;
            }

            if (!o.contains("name") || !o["name"].is_string() ||
                o["name"].get<std::string>().empty())
            {
                why = "a tool entry is missing a non-empty 'name'";
                return false;
            }
            out.name = o["name"].get<std::string>();

            if (!o.contains("description") || !o["description"].is_string())
            {
                why = "tool '" + out.name + "' is missing a string 'description'";
                return false;
            }
            out.description = o["description"].get<std::string>();

            if (!o.contains("capability") || !o["capability"].is_string() ||
                o["capability"].get<std::string>().empty())
            {
                why = "tool '" + out.name + "' is missing a non-empty 'capability'";
                return false;
            }
            out.capability = o["capability"].get<std::string>();

            // Schema: accept the structured object form (preferred — keeps the
            // side-car readable) or a pre-serialized string. Either way we store
            // the compact JSON the tool registry hands the LLM.
            if (o.contains("parameters_schema") && o["parameters_schema"].is_object())
            {
                out.parameters_schema_json = o["parameters_schema"].dump();
            }
            else if (o.contains("parameters_schema_json") &&
                     o["parameters_schema_json"].is_string())
            {
                out.parameters_schema_json =
                    o["parameters_schema_json"].get<std::string>();
            }
            else
            {
                why = "tool '" + out.name +
                      "' is missing 'parameters_schema' (object) or "
                      "'parameters_schema_json' (string)";
                return false;
            }

            if (o.contains("mcp_server") && o["mcp_server"].is_string())
                out.mcp_server = o["mcp_server"].get<std::string>();
            if (o.contains("mcp_tool") && o["mcp_tool"].is_string())
                out.mcp_tool = o["mcp_tool"].get<std::string>();
            if (out.capability == "mcp.call" &&
                (out.mcp_server.empty() || out.mcp_tool.empty()))
            {
                why = "tool '" + out.name +
                      "' has capability=mcp.call but is missing mcp_server/mcp_tool";
                return false;
            }

            if (o.contains("requires_user_approval") &&
                o["requires_user_approval"].is_boolean())
                out.requires_user_approval = o["requires_user_approval"].get<bool>();

            // ttl_seconds: tolerate signed or unsigned; ignore non-positive (keep
            // the 60 s default rather than a 0 s deadline that would instant-timeout).
            if (o.contains("ttl_seconds"))
            {
                const auto &t = o["ttl_seconds"];
                if (t.is_number_unsigned())
                {
                    out.ttl_seconds = t.get<std::uint32_t>();
                }
                else if (t.is_number_integer() && t.get<long long>() > 0)
                {
                    out.ttl_seconds = static_cast<std::uint32_t>(t.get<long long>());
                }
            }

            return true;
        }

    } // namespace

    std::optional<std::vector<VaultToolSpec>>
    load_vault_tool_specs(const std::string &path)
    {
        if (path.empty())
            return std::nullopt;

        std::ifstream f(path);
        if (!f.is_open())
        {
            // Missing file is the COMMON case — the crypto demo ships no
            // side-car and keeps the compiled defaults. Stay silent (matches
            // load_prompts' treatment of a missing prompts.json).
            return std::nullopt;
        }
        std::ostringstream oss;
        oss << f.rdbuf();

        json j;
        try
        {
            j = json::parse(oss.str());
        }
        catch (const std::exception &e)
        {
            LogLine() << "[vault_tool] vault_tools.json parse error in " << path
                      << ": " << e.what()
                      << " — falling back to compiled defaults\n";
            return std::nullopt;
        }

        const json *arr = nullptr;
        if (j.is_array())
        {
            arr = &j;
        }
        else if (j.is_object() && j.contains("tools") && j["tools"].is_array())
        {
            arr = &j["tools"];
        }
        else
        {
            LogLine() << "[vault_tool] vault_tools.json in " << path
                      << " has neither a top-level array nor a \"tools\" array"
                         " — falling back to compiled defaults\n";
            return std::nullopt;
        }
        if (arr->empty())
        {
            LogLine() << "[vault_tool] vault_tools.json in " << path
                      << " lists zero tools — falling back to compiled defaults\n";
            return std::nullopt;
        }

        std::vector<VaultToolSpec> specs;
        specs.reserve(arr->size());
        for (const auto &entry : *arr)
        {
            VaultToolSpec s;
            std::string why;
            if (!spec_from_json(entry, s, why))
            {
                LogLine() << "[vault_tool] vault_tools.json in " << path << ": "
                          << why << " — falling back to compiled defaults\n";
                return std::nullopt;
            }
            specs.push_back(std::move(s));
        }

        LogLine() << "[vault_tool] vault_tools.json loaded from " << path
                  << " — " << specs.size()
                  << " tool(s) REPLACE the compiled catalogue\n";
        return specs;
    }

    std::string serialize_vault_tool_specs(const std::vector<VaultToolSpec> &specs)
    {
        json tools = json::array();
        for (const auto &s : specs)
        {
            json o = json::object();
            o["name"] = s.name;
            o["description"] = s.description;
            // Prefer the structured object form (round-trips through the object
            // branch of spec_from_json). If a schema string is somehow not
            // valid JSON, fall back to the string form so the file is still
            // a faithful, reloadable representation.
            json schema = json::parse(s.parameters_schema_json, nullptr,
                                      /*allow_exceptions=*/false);
            if (!schema.is_discarded())
            {
                o["parameters_schema"] = std::move(schema);
            }
            else
            {
                o["parameters_schema_json"] = s.parameters_schema_json;
            }
            o["capability"] = s.capability;
            if (!s.mcp_server.empty())
                o["mcp_server"] = s.mcp_server;
            if (!s.mcp_tool.empty())
                o["mcp_tool"] = s.mcp_tool;
            if (s.requires_user_approval)
                o["requires_user_approval"] = true;
            o["ttl_seconds"] = s.ttl_seconds;
            tools.push_back(std::move(o));
        }
        json root = json::object();
        root["tools"] = std::move(tools);
        return root.dump(2) + "\n";
    }

} // namespace y_llm_bridge
