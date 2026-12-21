// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// mcp.call capability handler + human-sugar wrappers.
//
// McpServerManager owns one McpClient per configured upstream server and is
// shared by every mcp.* handler. The three handlers:
//
//   * McpCallHandler   ("mcp.call") — the passthrough core. The envelope
//     payload IS a raw MCP JSON-RPC request; the handler picks a server,
//     enforces the per-server tool allowlist/denylist (+ envelope
//     allowed_tools narrowing) for tools/call, forwards the request
//     verbatim, and returns the raw JSON-RPC response. To the peer, the Y
//     session is a remote MCP transport.
//
//   * McpToolsHandler  ("tools") — formats tools/list of the default (or a
//     named) server as human-readable text. Optional sugar.
//
//   * McpCallToolHandler ("call") — parses "<tool> <json-args>" from the
//     envelope payload, synthesises a tools/call request, and returns the
//     result content. Optional sugar.
//
// All three honour CallContext::cancel via McpClient::call_raw.
#pragma once

#include "y_agent_receptacle/capability_handler.h"
#include "y_agent_receptacle/config.h"
#include "y_agent_receptacle/mcp_client.h"

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace y_agent_receptacle
{
    class ReverseChannelHub;

    // Outcome of a SIGHUP-driven McpServerManager::reload. Each vector lists
    // server names by category — `main.cpp` logs this verbatim so an operator
    // can see what their config edit actually changed.
    struct McpReloadReport
    {
        std::vector<std::string> added;     // brand-new servers, started ok
        std::vector<std::string> removed;   // dropped servers, cleanly shut down
        std::vector<std::string> restarted; // same name, launch fields changed
        std::vector<std::string> updated;   // only tool_allowlist/denylist changed
        std::vector<std::string> unchanged; // no diff
        std::vector<std::string> warnings;  // failed start / failed restart, etc.
    };

    class McpServerManager
    {
    public:
        explicit McpServerManager(McpConfig cfg);

        // Eagerly start every server's handshake. Non-fatal per server: a server
        // that fails to come up is logged to `warnings` and retried lazily on
        // first use. Returns the count of servers that started cleanly.
        std::size_t start_all(std::vector<std::string> *warnings = nullptr);

        void shutdown_all();
        std::shared_ptr<ReverseChannelHub> reverse_channel() const;
        void enable_reverse_channels();

        // Resolve a server by name; empty name ⇒ default_server. nullptr if the
        // name is unknown. Returns a shared_ptr — callers hold their own
        // reference for the duration of the call so a concurrent reload that
        // drops/replaces the same server doesn't UAF the in-flight request.
        std::shared_ptr<McpClient> server(const std::string &name) const;

        std::vector<std::string> server_names() const;

        McpConfig config() const;

        // Narrow accessors for the dispatch path. config() copies the WHOLE
        // McpConfig by value — every server entry with its command vector, env
        // map, and both tool lists — and the tools/call path was paying for that
        // three times per request while also serialising every lane on mu_.
        // These copy one field under the lock instead.
        std::chrono::seconds call_timeout() const;
        std::size_t max_result_bytes() const;
        std::string default_server_name() const;

        // Host-wide tool ceiling (from policy.global_tool_ceiling). When
        // non-empty, tools outside this set are denied even if the per-server
        // allowlist would permit them. Set by main after constructing the
        // manager from the same config the router uses.
        void set_global_tool_ceiling(std::vector<std::string> ceiling);

        // Tool gate for tools/call. Returns true if `tool` may run on `server`
        // given the per-server allowlist/denylist, the global ceiling, and the
        // envelope's allowed_tools (empty envelope list ⇒ no extra narrowing).
        // `reason` (if non-null) explains a denial.
        bool tool_permitted(const McpServerConfig &server,
                            const std::string &tool,
                            const std::vector<std::string> &envelope_allowed,
                            std::string *reason = nullptr) const;

        // Look up the config entry for a server name. Returns a value copy so
        // the caller's snapshot survives a concurrent reload.
        std::optional<McpServerConfig> server_config(const std::string &name) const;

        // SIGHUP-driven hot reload (P5). Diffs `new_cfg.servers[]` against the
        // currently-running set by `name` and:
        //   * drops any server missing from new_cfg (clean shutdown);
        //   * restarts any server whose transport/command/url changed;
        //   * hot-swaps tool_allowlist/tool_denylist for servers that only
        //     changed those (no child-process restart);
        //   * starts any net-new server.
        //
        // After return, server() and server_config() reflect `new_cfg`. A
        // restart's old McpClient is shut down under the lock — any concurrent
        // caller holding a shared_ptr to the previous client gets clean
        // transport-level errors on its next call (rather than UAF). The new
        // client is constructed + started while holding mu_; reload blocks
        // until every changed server has had its handshake attempted.
        McpReloadReport reload(McpConfig new_cfg);

    private:
        McpConfig cfg_;
        std::vector<std::string> global_tool_ceiling_;
        mutable std::mutex mu_;
        std::map<std::string, std::shared_ptr<McpClient>> clients_;
        std::shared_ptr<ReverseChannelHub> reverse_channel_;
    };

    // ---------------------------------------------------------------------------
    // mcp.call — passthrough
    // ---------------------------------------------------------------------------
    class McpCallHandler final : public CapabilityHandler
    {
    public:
        explicit McpCallHandler(std::shared_ptr<McpServerManager> mgr)
            : mgr_(std::move(mgr)) {}

        std::string capability() const override { return "mcp.call"; }
        std::string description() const override
        {
            return "Forwards a raw MCP JSON-RPC request to a local MCP server "
                   "and returns the response.";
        }
        // We enforce a per-server allowlist ourselves, so opt out of the
        // router's global tool-ceiling intersection.
        bool owns_policy() const override { return true; }

        CapabilityResult handle(const Envelope &env,
                                const CallContext &ctx) override;

    private:
        std::shared_ptr<McpServerManager> mgr_;
    };

    // ---------------------------------------------------------------------------
    // /tools — formatted tools/list
    // ---------------------------------------------------------------------------
    class McpToolsHandler final : public CapabilityHandler
    {
    public:
        explicit McpToolsHandler(std::shared_ptr<McpServerManager> mgr)
            : mgr_(std::move(mgr)) {}

        std::string capability() const override { return "tools"; }
        std::string description() const override
        {
            return "Lists the tools exposed by the local MCP server(s).";
        }
        CapabilityResult handle(const Envelope &env,
                                const CallContext &ctx) override;

    private:
        std::shared_ptr<McpServerManager> mgr_;
    };

    // ---------------------------------------------------------------------------
    // /call — "<tool> <json-args>" → tools/call
    // ---------------------------------------------------------------------------
    class McpCallToolHandler final : public CapabilityHandler
    {
    public:
        explicit McpCallToolHandler(std::shared_ptr<McpServerManager> mgr)
            : mgr_(std::move(mgr)) {}

        std::string capability() const override { return "call"; }
        std::string description() const override
        {
            return "Invokes one MCP tool: payload is '<tool> <json-args>'.";
        }
        bool owns_policy() const override { return true; }

        CapabilityResult handle(const Envelope &env,
                                const CallContext &ctx) override;

    private:
        std::shared_ptr<McpServerManager> mgr_;
    };
} // namespace y_agent_receptacle
