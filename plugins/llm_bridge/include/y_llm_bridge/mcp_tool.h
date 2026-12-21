// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpTool — adapts one MCP tool into an AgentTool a dynamic MCP skill can
// hand the LLM. Exactly the VaultTool shape, but instead of wrapping a Vault
// capability over a Y session it wraps a `tools/call` to the local MCP server
// server through McpClient.
//
// name()/description()/parameters_schema_json() come straight from the
// server's tools/list (McpToolInfo); invoke() forwards the model's argument
// object to McpClient::call_tool and reshapes the JSON-RPC response into a
// ToolResult:
//
//   * The model sees the tool's structured result (structuredContent when the
//     server provides it, otherwise the concatenated text content blocks) so
//     it "sees what an MCP client would see" — never invented numbers.
//   * A `net_chart`-style result carrying an `image_b64` is special-cased: the
//     base64 PNG is lifted OUT of the model-visible content (it would blow the
//     context window) into ToolResult.image_b64 so SkillAgent can ride it back
//     to the phone on ReplyText.image_b64. The model still sees the caption.
//   * A JSON-RPC `error`, or a result with `isError: true`, becomes
//     ToolResult{ok=false} with a readable message.
//
// One McpTool instance per discovered tool; all instances for a server share the same
// McpClient so the cached handshake/tool state stays unified.
#pragma once

#include "y_llm_bridge/agent_tool.h"
#include "y_llm_bridge/mcp_client.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    class NetAlertPump;

    class McpTool final : public AgentTool
    {
    public:
        McpTool(McpToolInfo info,
                std::shared_ptr<McpClient> client,
                std::uint32_t timeout_seconds,
                std::size_t max_content_chars,
                std::string server_name = {},
                std::shared_ptr<NetAlertPump> alert_pump = {});

        std::string name() const override { return info_.name; }
        std::string description() const override { return info_.description; }
        std::string parameters_schema_json() const override;
        ToolResult invoke(const std::string &arguments_json) override;

        // Session-scoped MCP tools (e.g. ynews `news_watch`) declare a `session_id`
        // parameter in their inputSchema; the bridge lane force-fills it with the
        // ORIGINATING Y session so a watch is owned by the user who asked and
        // neither the model nor a peer can spoof another session. Tools that do not
        // declare `session_id` are unaffected (falls through to invoke()).
        ToolResult invoke_for_session(const std::string &session_id,
                                      const std::string &arguments_json) override;

    private:
        McpToolInfo info_;
        std::shared_ptr<McpClient> client_;
        std::uint32_t timeout_seconds_;
        std::size_t max_content_chars_;
        std::string server_name_;
        std::shared_ptr<NetAlertPump> alert_pump_;
    };

    // Inject the originating Y session into a session-scoped MCP tool's arguments.
    // Returns `arguments_json` unchanged unless the tool's `schema_json` declares a
    // top-level `session_id` property AND `session_id` is non-empty, in which case
    // the returned JSON object carries `session_id` set to that value (overwriting
    // any model-supplied value, so it cannot be spoofed). Exposed as a free
    // function so the injection rule is unit-testable without a live McpClient.
    std::string inject_session_id(const std::string &schema_json,
                                  const std::string &arguments_json,
                                  const std::string &session_id);

    // Build one McpTool per tool advertised by `client` (its cached tools()).
    // Returns an empty vector when the client has discovered no tools. Caller
    // pushes the results into the dynamic skill's tool catalogue.
    std::vector<std::shared_ptr<AgentTool>>
    make_mcp_tools(const std::shared_ptr<McpClient> &client,
                   std::uint32_t timeout_seconds,
                   std::size_t max_content_chars,
                   std::string server_name = {},
                   std::shared_ptr<NetAlertPump> alert_pump = {});

    // Build one McpTool per entry in `infos`, all sharing `client`.
    std::vector<std::shared_ptr<AgentTool>>
    make_mcp_tools(const std::vector<McpToolInfo> &infos,
                   const std::shared_ptr<McpClient> &client,
                   std::uint32_t timeout_seconds,
                   std::size_t max_content_chars,
                   std::string server_name = {},
                   std::shared_ptr<NetAlertPump> alert_pump = {});

} // namespace y_llm_bridge
