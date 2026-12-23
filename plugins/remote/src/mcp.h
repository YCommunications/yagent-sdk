// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// `yagent mcp`: a stdio MCP server with two tools, ask_human and notify_human,
// so any MCP client can reach the paired phone.
//
// McpServer is the protocol: JSON-RPC lines in, JSON-RPC lines out. How a
// question gets to the phone is the McpCall it is given (main.cpp: the running
// agent's ask/1 socket, else a one-off agent), so the tests need no daemon.
//
// It speaks both generations of MCP: `initialize` (2024-11-05 to 2025-11-25)
// and `server/discover` with per-request _meta (2026-07-28).
//
// A question outlives the tool call that asked it. Clients give a call up
// after a while (60 s in some), so a call returns "pending" with a request_id
// after `wait_seconds` and the client calls again with it. Only an explicit
// Approve gives approved:true; a timeout, a cancelled call, a lost daemon or
// any error does not. A cancelled call, or the client going away, withdraws
// the question from the phone.
#pragma once

#include "json.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace yrun
{
    // Set once, from any thread. `on_cancel` runs then (or at once when it
    // already happened); only one hook is kept.
    class CancelToken
    {
    public:
        void cancel();
        bool cancelled() const { return flag_.load(); }
        const std::atomic<bool> &flag() const { return flag_; }
        void on_cancel(std::function<void()> hook);

    private:
        std::mutex mu_;
        std::atomic<bool> flag_{false};
        std::function<void()> hook_;
    };

    // Carry one ask/1 request ("ask" or "notify") to the phone and return the
    // ask/1 response. Blocks; returns soon after `cancel` is set.
    using McpCall = std::function<json::Value(const json::Value &request, CancelToken &cancel)>;

    class McpServer
    {
    public:
        // `write` gets one JSON-RPC message, without the newline; calls to it
        // are serialised.
        McpServer(McpCall call, std::function<void(const std::string &)> write, int wait_seconds);
        ~McpServer();
        McpServer(const McpServer &) = delete;
        McpServer &operator=(const McpServer &) = delete;

        void handle_line(const std::string &line);

        // Withdraw every open question and wait up to `wait_ms` for the
        // calls in progress to end. True when they have.
        bool shutdown(int wait_ms);

        // Questions open at once; one more is refused.
        static constexpr std::size_t kMaxOpen = 8;
        // The wait of one tool call. The default is under the 60 s after
        // which some clients give up.
        static constexpr int kDefaultWaitSeconds = 50;

    private:
        struct Question
        {
            std::string id;
            bool approval = false;
            CancelToken cancel;
            bool done = false;
            json::Value response;
        };
        struct Call
        {
            json::Value id;
            json::Value progress_token;
            bool modern = false;
            bool cancelled = false;
            std::shared_ptr<Question> question;
        };

        void send(const json::Value &message);
        void reply(const json::Value &id, json::Value result, bool modern);
        void reply_error(const json::Value &id, int code, const std::string &message,
                         json::Value data = json::Value());
        void run_thread(std::function<void()> fn);
        void tools_call(const json::Value &id, const json::Value &params, bool modern);
        json::Value ask(const std::shared_ptr<Call> &call, const json::Value &args);
        json::Value notify(const std::shared_ptr<Call> &call, const json::Value &args);

        const McpCall call_;
        const std::function<void(const std::string &)> write_;
        const int wait_seconds_;

        std::mutex write_mu_;
        std::mutex mu_; // everything below
        std::condition_variable cv_;
        int threads_ = 0;
        bool stopping_ = false;
        std::map<std::string, std::shared_ptr<Call>> calls_; // by request id (as JSON)
        std::deque<std::shared_ptr<Question>> questions_;    // oldest first; answered ones are kept a while
    };

} // namespace yrun
