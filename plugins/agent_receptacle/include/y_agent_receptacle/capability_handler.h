// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// CapabilityHandler — the smallest unit of work behind the receptacle.
//
// Each handler owns exactly one `capability` label (e.g. "echo", "mcp.call",
// "shell.request"). When a Deliver arrives with that capability, the router
// parses the envelope, runs policy checks, then calls handle(). The handler
// returns a CapabilityResult; the router wraps it back into a y-agent/1
// reply envelope and ships it as a ReplyText.
//
// Threading: handle() is invoked from a per-session worker lane (see
// PluginClient). Handlers for the same session run serially; different
// sessions can run concurrently. Long-running handlers MUST honour the
// CallContext::cancel flag (or rely on PluginClient's per-message cancel
// atomic — see g_dispatch_cancel_token in PluginClient) so the daemon's
// DeliverCancel actually aborts in-flight work.
#pragma once

#include "y_agent_receptacle/envelope.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace y_agent_receptacle
{
    // Per-call context. Everything a handler might need that isn't in the
    // envelope itself.
    struct CallContext
    {
        std::string session_id;
        std::string peer_device_hash;
        // Wall-clock millis when the daemon received the Deliver. 0 if the
        // daemon's clock is unavailable (very early dispatch path).
        std::uint64_t received_at_ms = 0;
        // Wall-clock millis at which the Y session deemed this message expired.
        // 0 = no Y-level deadline (envelope's `ttl_seconds` still applies).
        std::uint64_t expires_at_ms = 0;
        // Cancellation flag flipped by the router when the daemon sends a
        // DeliverCancel for this message_id, or when the session is closing.
        // Handlers MUST poll it periodically for any work expected to exceed
        // a second or two.
        std::shared_ptr<std::atomic<bool>> cancel;
    };

    struct CapabilityResult
    {
        // Defaults to JSON so handlers that build a small structured response
        // don't have to think about it. Set explicitly for binary results.
        std::string content_type = std::string(kContentTypeJson);
        // The reply payload bytes. May be empty for "fire-and-forget" replies;
        // the router will still wrap it in an envelope and send a ReplyText so
        // the peer's request correlation succeeds.
        std::vector<std::uint8_t> payload;
        // If true, the router emits the reply envelope with capability ".error"
        // appended to the original capability (e.g. "mcp.call.error") so peers
        // can branch on the label rather than parsing the payload. The payload
        // itself is left to the handler — convention is a JSON object with at
        // least `{"error":"<message>"}`.
        bool is_error = false;
    };

    // Quick helpers — most handlers return either a JSON object or a single
    // short error string, and we'd rather they not have to deal with raw bytes.
    CapabilityResult make_json_result(std::string_view json_text);
    CapabilityResult make_error_result(std::string_view message,
                                       std::string_view code = "handler_error");
    CapabilityResult make_bytes_result(std::vector<std::uint8_t> bytes,
                                       std::string_view content_type =
                                           kContentTypeOctets);

    class CapabilityHandler
    {
    public:
        virtual ~CapabilityHandler() = default;

        // Routing label. Must be non-empty, lowercase, '.' / '_' / '-' allowed.
        // The router refuses to register duplicates.
        virtual std::string capability() const = 0;

        // Free-text shown by /capabilities (and the receptacle's PluginEvent
        // log). One short sentence; omit trailing punctuation.
        virtual std::string description() const { return {}; }

        // Whether this handler intends to act on the envelope's `policy` block
        // beyond what the router already enforces (allowlist, ttl, approval).
        // Returning true tells the router to skip its own allowlist ceiling so
        // the handler can apply a different ceiling (e.g. a per-server allowlist
        // for mcp.call). Defaults to false.
        virtual bool owns_policy() const { return false; }

        // Configured tool ceiling — the *upper bound* of tools this handler
        // will ever execute for this peer/session pair. The router intersects
        // env.policy.allowed_tools with this ceiling; empty here means "the
        // handler has no per-tool concept" and no intersection happens.
        virtual const std::vector<std::string> &allowed_tools_ceiling() const
        {
            static const std::vector<std::string> kEmpty;
            return kEmpty;
        }

        // Called for every envelope routed to this capability. The router
        // guarantees env.capability == capability() on entry.
        virtual CapabilityResult handle(const Envelope &env,
                                        const CallContext &ctx) = 0;
    };

    // ---------------------------------------------------------------------------
    // Reference handlers
    // ---------------------------------------------------------------------------

    // `echo` — returns the envelope's payload back unchanged with the original
    // content_type. Useful for round-trip diagnostics and as the simplest
    // possible implementation of CapabilityHandler.
    class EchoHandler final : public CapabilityHandler
    {
    public:
        std::string capability() const override { return "echo"; }
        std::string description() const override
        {
            return "Echoes the inbound envelope payload back unchanged.";
        }
        CapabilityResult handle(const Envelope &env,
                                const CallContext &ctx) override;
    };

    // `custom` — a generic catch-all for inline-registered handlers. Used by
    // tests and by operators who want to expose a one-off capability without
    // authoring a full handler class. Construct with a name and a function;
    // the function receives the envelope and returns the bytes-to-reply-with.
    class CustomHandler final : public CapabilityHandler
    {
    public:
        // Take a session id + envelope + payload bytes; return a result. The
        // function MUST be thread-safe — it can run on multiple session lanes
        // concurrently.
        using Fn = std::function<CapabilityResult(const Envelope &,
                                                  const CallContext &)>;

        CustomHandler(std::string name, Fn fn,
                      std::string description = {})
            : name_(std::move(name)),
              fn_(std::move(fn)),
              description_(std::move(description)) {}

        std::string capability() const override { return name_; }
        std::string description() const override { return description_; }
        CapabilityResult handle(const Envelope &env,
                                const CallContext &ctx) override
        {
            return fn_(env, ctx);
        }

    private:
        std::string name_;
        Fn fn_;
        std::string description_;
    };
} // namespace y_agent_receptacle
