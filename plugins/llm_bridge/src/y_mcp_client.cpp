// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_llm_bridge/y_mcp_client.h"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace y_llm_bridge
{
    YMcpClient::YMcpClient(Config config,
                           std::shared_ptr<VaultClient> envelope_transport,
                           std::string session_id,
                           std::string server_name,
                           std::uint32_t relay_slack_seconds)
        : McpClient(std::move(config)),
          session_id_(std::move(session_id)),
          server_name_(std::move(server_name)),
          relay_slack_seconds_(relay_slack_seconds)
    {
        if (envelope_transport)
        {
            raw_call_ =
                [transport = std::move(envelope_transport)](
                    const std::string &target_session,
                    const std::string &target_server,
                    const std::string &request,
                    std::chrono::milliseconds timeout,
                    std::uint32_t ttl)
            {
                return transport->call_raw_over_y(
                    target_session, target_server, request, timeout, ttl);
            };
        }
    }

    YMcpClient::YMcpClient(Config config,
                           RawCall raw_call,
                           std::string session_id,
                           std::string server_name,
                           std::uint32_t relay_slack_seconds)
        : McpClient(std::move(config)),
          raw_call_(std::move(raw_call)),
          session_id_(std::move(session_id)),
          server_name_(std::move(server_name)),
          relay_slack_seconds_(relay_slack_seconds) {}

    McpClient::CallResult YMcpClient::call_raw(
        const std::string &request_json,
        std::chrono::milliseconds timeout)
    {
        CallResult result;
        if (!raw_call_ || session_id_.empty() || server_name_.empty())
        {
            result.error = "not_configured";
            result.response_json = synth_rpc_error(
                jsonrpc_request_id(request_json), -32099,
                "Y MCP transport is not configured");
            return result;
        }

        // A Y envelope cannot wait forever — it needs a TTL. An untimed call
        // (0, which plain HTTP honours as "no deadline") gets a generous one
        // instead of collapsing to 1 ms.
        if (timeout.count() <= 0)
            timeout = std::chrono::hours(1);
        const std::int64_t timeout_ms = timeout.count();
        const std::uint64_t timeout_seconds =
            static_cast<std::uint64_t>((timeout_ms + 999) / 1000);
        const std::uint64_t ttl_wide =
            timeout_seconds + relay_slack_seconds_;
        const std::uint32_t ttl = static_cast<std::uint32_t>(
            std::min<std::uint64_t>(
                ttl_wide, std::numeric_limits<std::uint32_t>::max()));

        const auto response = raw_call_(
            session_id_, server_name_, request_json, timeout, ttl);
        result.ok = response.ok;
        result.response_json =
            response.response_json.empty() ? "{}" : response.response_json;
        result.error = response.error;
        return result;
    }

} // namespace y_llm_bridge
