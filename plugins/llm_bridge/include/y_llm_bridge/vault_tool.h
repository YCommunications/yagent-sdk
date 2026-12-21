// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// VaultTool — adapts a Vault capability into an AgentTool the /agent
// skill can hand the LLM. The default catalogue exposes nine Vault tools:
//
//     vault_market_snapshot   → mcp.call (market.snapshot)
//     vault_forecast          → mcp.call (forecast.predict)
//     vault_score             → mcp.call (forecast.score) — track-record audit
//     vault_news              → mcp.call (news.fetch)
//     vault_correlate         → mcp.call (correlate.explain) — CAR z-score
//     vault_watch             → custom.watch (native; requires approval)
//     vault_watches           → custom.watches
//     vault_unwatch           → custom.unwatch
//     vault_alerts            → custom.alerts
//
// All tools share the same wire mechanics — assemble envelope, send via
// VaultClient, wait for the response — so this header exposes ONE
// parameterised class plus a factory that returns the concrete
// instances. The LLM-facing schema/description for each tool comes from
// the compiled-in spec strings.
//
// Approval flow (vault_watch): the schema marks `confirm_token` as
// required. The LLM cannot call without first emitting an [[approve:…]]
// block (the UX layer turns that block into a button row and the
// confirming envelope echoes the token via Y's existing message). For
// MVP we DO NOT validate the token client-side — the receptacle's
// PolicyEngine (always_require_approval) is the load-bearing check.
// vault_tool passes the token through verbatim.
#pragma once

#include "y_llm_bridge/agent_tool.h"
#include "y_llm_bridge/vault_client.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    // One Vault tool definition, including the wire binding.
    struct VaultToolSpec
    {
        // LLM-facing identity
        std::string name;
        std::string description;
        std::string parameters_schema_json;

        // Wire binding
        // capability:  "mcp.call"  →  uses VaultClient::call_mcp; mcp_server +
        //                              mcp_tool must be set
        //              "custom.*"  →  uses VaultClient::call_custom; mcp_server
        //                              and mcp_tool are ignored
        std::string capability;
        std::string mcp_server;
        std::string mcp_tool;

        // Vault-side policy hint. `requires_user_approval=true` flips the
        // envelope's policy block on. Only meaningful for capabilities the
        // receptacle's always_require_approval list flags (vault_watch
        // qualifies). The receptacle's PolicyEngine is the real ceiling.
        bool requires_user_approval = false;

        // Per-call deadline. The plan recommends 60 s for mcp.call and 30 s
        // for the watch round-trip; we pick safe defaults that the
        // caller can override at registration time.
        std::uint32_t ttl_seconds = 60;
    };

    // Construct the default (crypto) Vault tool catalogue.
    // Schemas are baked in; they're the LLM-facing contract and don't change
    // per deployment. Caller can drop any tool they don't want enabled by
    // filtering the returned vector before registering with SkillAgent.
    std::vector<VaultToolSpec> default_vault_tool_specs();

    // Load a `vault_tools.json` side-car into a spec list. This is the single
    // data-driven switch that lets the same binary run a DIFFERENT tool
    // catalogue (another Vault's handlers) without a rebuild. Precedence mirrors the
    // prompts.json side-car: a present, well-formed file REPLACES
    // `default_vault_tool_specs()`.
    //
    // Return contract (fail-safe, matching load_prompts):
    //   * empty path, or a file that does not exist  → std::nullopt
    //     (caller keeps the compiled-in defaults; the crypto demo is
    //     unaffected when no side-car is installed).
    //   * file present but malformed / missing the tools array / a tool
    //     missing a required field → logs to stderr and returns std::nullopt
    //     (fall back to defaults rather than starting with a broken or empty
    //     catalogue).
    //   * file present and valid → the parsed spec list.
    //
    // Accepted JSON shapes (top level):
    //   { "tools": [ <toolspec>, ... ] }     (preferred)
    //   [ <toolspec>, ... ]                  (bare array, also accepted)
    //
    // Each <toolspec> object maps 1:1 to VaultToolSpec:
    //   {
    //     "name":                   "vault_market_snapshot",   // required
    //     "description":            "...",                      // required
    //     "parameters_schema":      { ...JSON Schema... },      // object OR
    //     "parameters_schema_json": "{...}",                    //   string form
    //     "capability":             "mcp.call" | "custom.*",    // required
    //     "mcp_server":             "market",   // required when capability=mcp.call
    //     "mcp_tool":               "snapshot", // required when capability=mcp.call
    //     "requires_user_approval": false,       // optional, default false
    //     "ttl_seconds":            60           // optional, default 60
    //   }
    std::optional<std::vector<VaultToolSpec>>
    load_vault_tool_specs(const std::string &path);

    // Inverse of load_vault_tool_specs: render a spec list as the
    // `vault_tools.json` side-car format (pretty-printed, `{ "tools": [...] }`).
    // Used to generate the checked-in `vault_tools.crypto.json` parity fixture
    // and to drift-test the compiled defaults round-trip cleanly.
    std::string serialize_vault_tool_specs(const std::vector<VaultToolSpec> &specs);

    // AgentTool subclass that closes over a VaultToolSpec and a VaultClient.
    // One instance per spec; all instances share the same VaultClient so the
    // pending-reply map stays unified.
    class VaultTool final : public AgentTool
    {
    public:
        VaultTool(VaultToolSpec spec,
                  std::shared_ptr<VaultClient> client);

        std::string name() const override { return spec_.name; }
        std::string description() const override { return spec_.description; }
        std::string parameters_schema_json() const override { return spec_.parameters_schema_json; }
        ToolResult invoke(const std::string &arguments_json) override;
        ToolResult invoke_for_session(const std::string &session_id,
                                      const std::string &arguments_json) override;
        bool requires_user_approval() const override { return spec_.requires_user_approval; }

    private:
        ToolResult invoke_impl(const std::string &arguments_json,
                               const std::string &origin_session_id);

        VaultToolSpec spec_;
        std::shared_ptr<VaultClient> client_;
    };
} // namespace y_llm_bridge
