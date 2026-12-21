// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// MCP client transport that carries raw JSON-RPC over a paired Y session.
#pragma once

#include "y_llm_bridge/mcp_client.h"
#include "y_llm_bridge/vault_client.h"

#include <functional>
#include <memory>
#include <string>

namespace y_llm_bridge
{
    class YMcpClient final : public McpClient
    {
    public:
        using RawCall = std::function<VaultClient::CallResult(
            const std::string &session_id,
            const std::string &server_name,
            const std::string &request_json,
            std::chrono::milliseconds timeout,
            std::uint32_t ttl_seconds)>;

        YMcpClient(Config config,
                   std::shared_ptr<VaultClient> envelope_transport,
                   std::string session_id,
                   std::string server_name,
                   std::uint32_t relay_slack_seconds = 15);
        // Test seam; production uses the shared VaultClient constructor above.
        YMcpClient(Config config,
                   RawCall raw_call,
                   std::string session_id,
                   std::string server_name,
                   std::uint32_t relay_slack_seconds = 15);

        CallResult call_raw(const std::string &request_json,
                            std::chrono::milliseconds timeout) override;

    private:
        RawCall raw_call_;
        std::string session_id_;
        std::string server_name_;
        std::uint32_t relay_slack_seconds_;
    };

} // namespace y_llm_bridge
