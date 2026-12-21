// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Transport-independent MCP sampling/createMessage request handler.
#pragma once

#include "y_llm_bridge/llm_client.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

namespace y_llm_bridge
{
    class SamplingCore
    {
    public:
        struct Config
        {
            int max_per_minute = 100;
            // How long an over-limit request may wait for a slot before it is
            // refused (see McpSamplingConfig::max_queue_wait_seconds).
            std::chrono::milliseconds max_queue_wait{15000};
            // The limiter's window. Always a minute in production; tests shrink
            // it so a queued request frees within the test's time.
            std::chrono::milliseconds rate_window{60000};
            int max_tokens = 600;
            std::string model_name;
            std::string event_name;
        };

        SamplingCore(std::shared_ptr<LlmClient> llm, Config config);

        // Returns a raw JSON-RPC response for every request, including malformed
        // and unsupported methods, so the upstream server never hangs.
        std::string handle(const std::string &request_json,
                           const std::string &server_name = {});

        static bool map_params(const nlohmann::json &params,
                               int max_tokens_cap,
                               ChatCompletionRequest *out,
                               std::string *error);

    private:
        bool allow_request();

        std::shared_ptr<LlmClient> llm_;
        Config config_;
        std::mutex rate_mu_;
        std::deque<std::chrono::steady_clock::time_point> recent_;
    };
} // namespace y_llm_bridge
