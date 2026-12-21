// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_agent_receptacle/reverse_channel.h"

#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/mcp_client.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace y_agent_receptacle
{
    using json = nlohmann::json;

    void ReverseChannelHub::set_transport(SendFn send, AuditSink audit)
    {
        std::lock_guard<std::mutex> lock(mu_);
        send_ = std::move(send);
        audit_ = std::move(audit);
        stopping_ = false;
    }

    bool ReverseChannelHub::ready() const
    {
        std::lock_guard<std::mutex> lock(mu_);
        return static_cast<bool>(send_) && !stopping_;
    }

    std::string ReverseChannelHub::mint_message_id()
    {
        const auto now = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        std::uint64_t sequence;
        {
            std::lock_guard<std::mutex> lock(mu_);
            sequence = ++counter_;
        }
        char value[33];
        std::snprintf(value, sizeof(value), "%016llx%016llx",
                      static_cast<unsigned long long>(now),
                      static_cast<unsigned long long>(sequence));
        return value;
    }

    std::string ReverseChannelHub::forward(
        const McpServerConfig &server, const std::string &request_json,
        const std::shared_ptr<std::atomic<bool>> &cancel)
    {
        const std::string request_id = extract_jsonrpc_id(request_json);
        const json request =
            json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (request.is_discarded() || !request.is_object())
        {
            return make_jsonrpc_error(request_id, -32700,
                                      "invalid reverse MCP request");
        }

        const std::string message_id = mint_message_id();
        const auto pending = std::make_shared<Pending>();
        pending->peer_session_id = server.reverse_channel.peer_session_id;
        pending->cancel = cancel;
        SendFn send;
        bool unavailable = false;
        bool reloading = false;
        bool cancelled = false;
        bool busy = false;
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (stopping_ || !send_)
            {
                unavailable = true;
            }
            else if (draining_)
            {
                reloading = true;
            }
            else if (cancel && cancel->load(std::memory_order_acquire))
            {
                cancelled = true;
            }
            else if (inflight_ >= kMaxInflight)
            {
                busy = true;
            }
            else
            {
                ++inflight_;
                pending_[message_id] = pending;
                send = send_;
            }
        }
        if (unavailable)
        {
            return make_jsonrpc_error(
                request_id, -32000, "reverse MCP transport unavailable");
        }
        if (reloading)
        {
            // SIGHUP is rebuilding the MCP clients. Fail fast with a real
            // JSON-RPC error so the upstream server's create_message returns
            // instead of parking a request the reload is about to tear down.
            return make_jsonrpc_error(
                request_id, -32000, "reverse MCP channel reloading");
        }
        if (cancelled)
        {
            return make_jsonrpc_error(
                request_id, -32000, "reverse MCP session closing");
        }
        if (busy)
        {
            emit_audit(server, message_id, request_json.size(), 0, false,
                       "reverse MCP in-flight limit reached");
            return make_jsonrpc_error(
                request_id, -32000, "reverse MCP channel busy");
        }

        json payload = {{"server", server.name}, {"request", request}};
        const std::string payload_json = payload.dump();
        Envelope envelope;
        envelope.message_id = message_id;
        envelope.capability = "mcp.server_request";
        envelope.content_type = std::string(kContentTypeJson);
        envelope.payload.assign(payload_json.begin(), payload_json.end());
        envelope.ttl_seconds = static_cast<std::uint64_t>(
            std::max<std::int64_t>(
                1, (server.reverse_channel.timeout.count() + 999) / 1000));
        const std::string wire = encode_json(envelope);

        std::string send_error;
        const bool sent = send(
            server.reverse_channel.peer_session_id, wire, message_id,
            std::chrono::seconds(15), &send_error);

        bool completed = false;
        std::string response;
        std::string cancel_reason;
        if (sent)
        {
            std::unique_lock<std::mutex> lock(pending->mutex);
            completed = pending->cv.wait_for(
                lock, server.reverse_channel.timeout,
                [&]
                { return pending->done; });
            if (completed)
            {
                response = pending->response_json;
                cancel_reason = pending->cancel_reason;
            }
        }

        {
            std::lock_guard<std::mutex> lock(mu_);
            pending_.erase(message_id);
            if (inflight_ > 0)
                --inflight_;
        }

        if (!sent)
        {
            const std::string detail = send_error.empty()
                                           ? "reverse MCP send failed"
                                           : "reverse MCP send failed: " + send_error;
            response =
                make_jsonrpc_error(request_id, -32000, detail);
            emit_audit(server, message_id, request_json.size(), response.size(),
                       false, detail);
            return response;
        }
        if (!completed)
        {
            response = make_jsonrpc_error(
                request_id, -32000, "reverse MCP request timed out");
            emit_audit(server, message_id, request_json.size(), response.size(),
                       false, "reverse MCP request timed out");
            return response;
        }
        if (!cancel_reason.empty() || response.empty())
        {
            const std::string detail = cancel_reason.empty()
                                           ? std::string("reverse MCP channel shutting down")
                                           : cancel_reason;
            response = make_jsonrpc_error(request_id, -32000, detail);
            emit_audit(server, message_id, request_json.size(), response.size(),
                       false, detail);
            return response;
        }

        const json parsed =
            json::parse(response, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_discarded() || !parsed.is_object())
        {
            response = make_jsonrpc_error(
                request_id, -32000, "reverse MCP peer returned invalid JSON-RPC");
            emit_audit(server, message_id, request_json.size(), response.size(),
                       false, "invalid reverse MCP response");
            return response;
        }
        emit_audit(server, message_id, request_json.size(), response.size(), true,
                   "reverse MCP request completed");
        return response;
    }

    bool ReverseChannelHub::handle_reply(std::string_view session_id,
                                         std::string_view envelope_wire)
    {
        const auto envelope = decode(envelope_wire);
        if (!envelope || envelope->reply_to.empty())
            return false;

        std::shared_ptr<Pending> pending;
        {
            std::lock_guard<std::mutex> lock(mu_);
            const auto found = pending_.find(envelope->reply_to);
            if (found == pending_.end())
                return false;
            pending = found->second;
        }
        if (envelope->capability != "mcp.server_request" ||
            session_id != pending->peer_session_id)
        {
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(pending->mutex);
            if (pending->done)
                return true;
            pending->response_json.assign(envelope->payload.begin(),
                                          envelope->payload.end());
            pending->done = true;
        }
        pending->cv.notify_all();
        return true;
    }

    void ReverseChannelHub::cancel_pending(
        const std::shared_ptr<std::atomic<bool>> &cancel,
        const std::string &reason)
    {
        if (!cancel)
            return;
        cancel->store(true, std::memory_order_release);

        std::vector<std::shared_ptr<Pending>> pending;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto &[_, value] : pending_)
            {
                if (value->cancel == cancel)
                    pending.push_back(value);
            }
        }
        for (const auto &value : pending)
        {
            {
                std::lock_guard<std::mutex> lock(value->mutex);
                if (value->done)
                    continue;
                value->done = true;
                value->response_json.clear();
                value->cancel_reason = reason;
            }
            value->cv.notify_all();
        }
    }

    void ReverseChannelHub::release_all_pending(const std::string &reason)
    {
        std::vector<std::shared_ptr<Pending>> pending;
        {
            std::lock_guard<std::mutex> lock(mu_);
            for (const auto &[_, value] : pending_)
                pending.push_back(value);
        }
        for (const auto &value : pending)
        {
            {
                std::lock_guard<std::mutex> lock(value->mutex);
                if (value->done)
                    continue; // the peer beat us to it
                value->done = true;
                value->response_json.clear();
                value->cancel_reason = reason;
            }
            value->cv.notify_all();
        }
    }

    void ReverseChannelHub::shutdown()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stopping_ = true;
            send_ = {};
        }
        release_all_pending("reverse MCP channel shutting down");
    }

    void ReverseChannelHub::begin_drain()
    {
        {
            std::lock_guard<std::mutex> lock(mu_);
            if (draining_)
                return;
            draining_ = true;
        }
        release_all_pending("reverse MCP channel reloading");
    }

    void ReverseChannelHub::end_drain()
    {
        std::lock_guard<std::mutex> lock(mu_);
        draining_ = false;
    }

    void ReverseChannelHub::emit_audit(
        const McpServerConfig &server,
        const std::string &message_id,
        std::size_t request_bytes,
        std::size_t response_bytes,
        bool ok,
        const std::string &detail)
    {
        AuditSink audit;
        {
            std::lock_guard<std::mutex> lock(mu_);
            audit = audit_;
        }
        if (!audit)
            return;
        AuditRecord record;
        record.session_id = server.reverse_channel.peer_session_id;
        record.capability = "mcp.server_request";
        record.message_id = message_id;
        record.request_bytes = request_bytes;
        record.reply_bytes = response_bytes;
        record.status =
            ok ? DispatchStatus::Ok : DispatchStatus::HandlerError;
        record.detail = server.name + ": " + detail;
        audit(record);
    }
} // namespace y_agent_receptacle
