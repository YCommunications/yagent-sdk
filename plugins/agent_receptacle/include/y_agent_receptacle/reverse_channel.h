// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Reverse MCP request tunnel: upstream server -> paired bridge over Y.
#pragma once

#include "y_agent_receptacle/config.h"
#include "y_agent_receptacle/router.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace y_agent_receptacle
{
    class ReverseChannelHub
    {
    public:
        using SendFn = std::function<bool(
            const std::string &session_id,
            const std::string &envelope_json,
            const std::string &message_id,
            std::chrono::milliseconds timeout,
            std::string *error)>;

        void set_transport(SendFn send, AuditSink audit = {});
        bool ready() const;

        // Forward one raw server-initiated JSON-RPC request and return the raw
        // response. Every exit path returns a JSON-RPC result/error object.
        std::string forward(const McpServerConfig &server,
                            const std::string &request_json,
                            const std::shared_ptr<std::atomic<bool>> &cancel = {});

        // Cancels only requests owned by one HTTP listener generation. Setting
        // the token before scanning closes the race with a worker that has not
        // registered its Pending entry yet.
        void cancel_pending(
            const std::shared_ptr<std::atomic<bool>> &cancel,
            const std::string &reason);

        // Called before PluginClient enqueues a Deliver on its per-session lane.
        // Returns true for any delivery targeting a pending reverse request so
        // unauthorized replies are consumed; only the expected capability and
        // session complete the waiter.
        bool handle_reply(std::string_view session_id,
                          std::string_view envelope_wire);

        void shutdown();

        // SIGHUP support. A reload tears down and rebuilds MCP clients, and that
        // teardown joins each server's SSE listener thread — which may be parked
        // inside forward() waiting on the peer. begin_drain() releases every
        // parked request and makes new ones fail fast, so the join returns at
        // once instead of blocking McpServerManager::mu_ for a whole reverse
        // timeout. end_drain() re-arms the hub for the rebuilt clients.
        void begin_drain();
        void end_drain();

    private:
        struct Pending
        {
            std::mutex mutex;
            std::condition_variable cv;
            bool done = false;
            std::string peer_session_id;
            std::shared_ptr<std::atomic<bool>> cancel;
            std::string response_json;
            // Set when the hub released this request itself (drain/shutdown)
            // rather than the peer answering it.
            std::string cancel_reason;
        };

        // Completes every parked request with `reason` so its forward() unwinds
        // immediately. Caller must not hold mu_.
        void release_all_pending(const std::string &reason);

        std::string mint_message_id();
        void emit_audit(const McpServerConfig &server,
                        const std::string &message_id,
                        std::size_t request_bytes,
                        std::size_t response_bytes,
                        bool ok,
                        const std::string &detail);

        mutable std::mutex mu_;
        SendFn send_;
        AuditSink audit_;
        std::unordered_map<std::string, std::shared_ptr<Pending>> pending_;
        std::size_t inflight_ = 0;
        std::uint64_t counter_ = 0;
        bool stopping_ = false;
        bool draining_ = false;
        static constexpr std::size_t kMaxInflight = 4;
    };
} // namespace y_agent_receptacle
