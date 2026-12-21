// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_llm_bridge/y_sampling_responder.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    YSamplingResponder::YSamplingResponder(
        std::shared_ptr<LlmClient> llm, const McpConfig &mcp)
    {
        for (const auto &server : mcp.servers)
        {
            if (!server.enabled || server.transport != "y" ||
                !server.sampling.enabled || server.y_server.empty())
            {
                continue;
            }
            SamplingCore::Config config;
            config.max_per_minute =
                server.sampling.max_per_minute;
            config.max_queue_wait = std::chrono::seconds(
                std::max(0, server.sampling.max_queue_wait_seconds));
            config.max_tokens = server.sampling.max_tokens;
            if (llm && !llm->config().default_model.empty())
                config.model_name = llm->config().default_model;
            config.event_name =
                server.name_hint.empty() ? server.y_server
                                         : server.name_hint;
            cores_[server.y_server] = Entry{
                server.y_session_id,
                std::make_shared<SamplingCore>(llm, std::move(config))};
        }
    }

    std::string YSamplingResponder::respond(
        const std::string &session_id,
        const std::string &payload_json)
    {
        const json payload =
            json::parse(payload_json, nullptr, /*allow_exceptions=*/false);
        if (payload.is_discarded() || !payload.is_object() ||
            !payload.contains("request") ||
            !payload["request"].is_object())
        {
            return json{{"jsonrpc", "2.0"},
                        {"id", nullptr},
                        {"error",
                         {{"code", -32600},
                          {"message",
                           "invalid mcp.server_request payload"}}}}
                .dump();
        }
        const json &request = payload["request"];
        const json id = request.value("id", json(nullptr));
        const std::string server =
            payload.value("server", std::string{});
        const auto found = cores_.find(server);
        if (found == cores_.end())
        {
            return json{{"jsonrpc", "2.0"},
                        {"id", id},
                        {"error",
                         {{"code", -32601},
                          {"message",
                           "sampling is not enabled for server '" +
                               server + "'"}}}}
                .dump();
        }
        if (session_id != found->second.session_id)
        {
            return json{{"jsonrpc", "2.0"},
                        {"id", id},
                        {"error",
                         {{"code", -32000},
                          {"message",
                           "sampling request arrived on an unauthorized Y session"}}}}
                .dump();
        }
        return found->second.core->handle(request.dump(), server);
    }
} // namespace y_llm_bridge
