// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpSamplingReceiver — bridge-side MCP sampling.
//
// y-news (and any other MCP server with modules that borrow the client's
// model) issues `sampling/createMessage` as a *server-initiated* JSON-RPC
// request. With Streamable HTTP those ride a persistent GET SSE stream on
// the same Mcp-Session-Id the bridge established via initialize — not the
// tool-call POST path.
//
// This class owns that GET loop for one sampling-enabled McpClient:
//
//   1. After handshake, open GET <url> Accept: text/event-stream.
//   2. Prime the configured tool so the server captures this live stream's
//      sampling-capable session, including after idle reconnects.
//   3. Parse SSE events; dispatch sampling/createMessage (and ping).
//   4. Map params → ChatCompletionRequest on the shared LlmClient
//      (exclusive, so sampling never interleaves with a user skill turn).
//   5. POST the JSON-RPC response (result or error) back to <url>.
//   6. On stream close, back off and reconnect (NetAlertPump discipline).
//
// Opt-in per server via McpServerConfig.sampling.enabled. Advertise the
// capability and start this receiver together — advertising alone leaves
// create_message futures hanging on the server.
#pragma once

#include "y_llm_bridge/config.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/mcp_client.h"
#include "y_llm_bridge/sampling_core.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace y_llm_bridge
{
    class McpSamplingReceiver
    {
    public:
        struct Config
        {
            int max_per_minute = 100;
            int max_queue_wait_seconds = 15;
            int max_tokens = 600;
            int reconnect_backoff_seconds = 5;
            // Tool called after every successful GET SSE open. This refreshes
            // the server's sampling-capable Session object after idle reconnects.
            std::string prime_tool;
            int prime_timeout_seconds = 30;
            // Echoed in CreateMessageResult.model when the completion omits it.
            std::string model_name;
            // Dashboard/event name for this provider — the SAME string mcp_up emits
            // (event_name(serverInfo.name, name_hint)), so the sample_start/_end EVT
            // markers attribute to the exact MCP node the dashboard renders. Falls
            // back to McpClient::server_name() when empty.
            std::string event_name;
        };

        McpSamplingReceiver(std::shared_ptr<McpClient> mcp,
                            std::shared_ptr<LlmClient> llm,
                            Config cfg);
        ~McpSamplingReceiver();

        McpSamplingReceiver(const McpSamplingReceiver &) = delete;
        McpSamplingReceiver &operator=(const McpSamplingReceiver &) = delete;

        bool start();
        void stop();
        bool running() const { return running_.load(); }

        // SSE reassembly for the receive loop lives in the shared plugin SDK:
        // agent::plugin::util::feed_sse (agent/plugin_util.h).

    private:
        void loop();
        bool open_get_stream();
        void prime_session();
        // Decode one SSE event as JSON-RPC, answer it via SamplingCore, and
        // POST the response back on the session that delivered it.
        void handle_jsonrpc(const std::string &payload,
                            const McpClient::SessionHeaders &session);
        void post_json(const nlohmann::json &body,
                       const McpClient::SessionHeaders &session);
        void wait_or_stop(std::chrono::seconds backoff);
        void mark_stream_open(bool open);

        std::shared_ptr<McpClient> mcp_;
        std::shared_ptr<LlmClient> llm_;
        std::shared_ptr<SamplingCore> core_;
        Config cfg_;

        std::atomic<bool> running_{false};
        // True only while the GET SSE stream is up. That stream is the only path
        // a server-initiated request can arrive on; prime_tool must not run
        // before it is, or the server's create_message hangs until its deadline.
        std::atomic<bool> stream_open_{false};
        std::atomic<std::uint64_t> stream_open_generation_{0};
        std::thread worker_;
        std::mutex wake_mu_;
        std::condition_variable wake_cv_;
        std::mutex stream_mu_;
        std::condition_variable stream_cv_;
        // How long the last GET stream stayed up. Only the loop thread touches it.
        long last_stream_seconds_ = 0;
    };

} // namespace y_llm_bridge
