// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// mcp.call handler + wrappers — see include/y_agent_receptacle/mcp_handler.h.
#include "y_agent_receptacle/mcp_handler.h"
#include "y_agent_receptacle/reverse_channel.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <iostream>
#include <sstream>
#include <utility>

namespace y_agent_receptacle
{
    using json = nlohmann::json;

    namespace
    {
        std::string to_string(const std::vector<std::uint8_t> &b)
        {
            return std::string(b.begin(), b.end());
        }

        CapabilityResult jsonrpc_error_result(const std::string &id_json,
                                              int code,
                                              const std::string &message)
        {
            CapabilityResult r;
            r.content_type = std::string(kContentTypeJson);
            const std::string body = make_jsonrpc_error(id_json, code, message);
            r.payload.assign(body.begin(), body.end());
            r.is_error = true;
            return r;
        }

        json jsonrpc_id_value(const std::string &id_json)
        {
            json id = json::parse(id_json, nullptr, /*allow_exceptions=*/false);
            return id.is_discarded() ? json(nullptr) : id;
        }

        std::string filtered_tools_list_json(
            const std::string &id_json,
            const std::vector<ToolInfo> &tools,
            const McpServerManager &mgr,
            const McpServerConfig &server,
            const std::vector<std::string> &envelope_allowed)
        {
            json out_tools = json::array();
            for (const auto &t : tools)
            {
                if (!mgr.tool_permitted(server, t.name, envelope_allowed, nullptr))
                    continue;
                json jt = {{"name", t.name}};
                if (!t.description.empty())
                    jt["description"] = t.description;
                if (!t.input_schema_json.empty())
                {
                    json schema = json::parse(t.input_schema_json, nullptr,
                                              /*allow_exceptions=*/false);
                    jt["inputSchema"] = schema.is_discarded() ? json::object()
                                                              : std::move(schema);
                }
                out_tools.push_back(std::move(jt));
            }
            json r = {
                {"jsonrpc", "2.0"},
                {"id", jsonrpc_id_value(id_json)},
                {"result", {{"tools", std::move(out_tools)}}},
            };
            return r.dump();
        }

        std::string initialize_result_json(const std::string &id_json,
                                           const McpClient &client,
                                           const McpServerConfig &server)
        {
            json result = {
                {"protocolVersion", client.protocol_version()},
                {"capabilities", {{"tools", json::object()}}},
                {"serverInfo",
                 {{"name", client.server_name().empty() ? server.name
                                                        : client.server_name()},
                  {"version", client.server_version()}}},
            };
            const std::string instructions = client.server_instructions();
            if (!instructions.empty())
                result["instructions"] = instructions;
            return json{{"jsonrpc", "2.0"},
                        {"id", jsonrpc_id_value(id_json)},
                        {"result", std::move(result)}}
                .dump();
        }

        bool contains_ci(const std::vector<std::string> &v, const std::string &s)
        {
            return std::find(v.begin(), v.end(), s) != v.end();
        }
    } // namespace

    // ---------------------------------------------------------------------------
    // McpServerManager
    // ---------------------------------------------------------------------------
    namespace
    {
        // Two server configs are "launch-equivalent" iff spawning a new McpClient
        // from one would behave identically to the existing one. Tool gating is
        // pure policy and changes don't require a child-process restart, so it's
        // deliberately ignored here — reload() handles those without a respawn.
        bool launch_equivalent(const McpServerConfig &a, const McpServerConfig &b)
        {
            return a.transport == b.transport && a.command == b.command && a.env == b.env && a.url == b.url && a.reverse_channel.enabled == b.reverse_channel.enabled && a.reverse_channel.timeout == b.reverse_channel.timeout && a.reverse_channel.peer_session_id == b.reverse_channel.peer_session_id;
        }
    } // namespace

    McpServerManager::McpServerManager(McpConfig cfg)
        : cfg_(std::move(cfg)),
          reverse_channel_(std::make_shared<ReverseChannelHub>())
    {
        for (const auto &s : cfg_.servers)
        {
            if (auto c = make_mcp_client(s, reverse_channel_))
            {
                clients_.emplace(s.name, std::shared_ptr<McpClient>(std::move(c)));
            }
        }
    }

    std::size_t McpServerManager::start_all(std::vector<std::string> *warnings)
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::size_t ok = 0;
        for (auto &[name, client] : clients_)
        {
            std::string err;
            if (client->start(&err))
            {
                ++ok;
            }
            else if (warnings)
            {
                warnings->push_back(name + ": " + err);
            }
        }
        return ok;
    }

    void McpServerManager::shutdown_all()
    {
        // Release parked reverse requests BEFORE the clients: client->shutdown()
        // joins the SSE listener thread, and that thread may be waiting on a peer
        // reply that is never coming now.
        if (reverse_channel_)
            reverse_channel_->shutdown();
        std::lock_guard<std::mutex> lk(mu_);
        for (auto &[name, client] : clients_)
            client->shutdown();
    }

    std::shared_ptr<ReverseChannelHub>
    McpServerManager::reverse_channel() const
    {
        return reverse_channel_;
    }

    void McpServerManager::enable_reverse_channels()
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto &[_, client] : clients_)
            client->enable_reverse_channel();
    }

    std::shared_ptr<McpClient> McpServerManager::server(
        const std::string &name) const
    {
        std::lock_guard<std::mutex> lk(mu_);
        const std::string key = name.empty() ? cfg_.default_server : name;
        auto it = clients_.find(key);
        return it == clients_.end() ? nullptr : it->second;
    }

    std::vector<std::string> McpServerManager::server_names() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<std::string> out;
        out.reserve(clients_.size());
        for (const auto &[name, _] : clients_)
            out.push_back(name);
        return out;
    }

    std::optional<McpServerConfig> McpServerManager::server_config(
        const std::string &name) const
    {
        std::lock_guard<std::mutex> lk(mu_);
        const std::string key = name.empty() ? cfg_.default_server : name;
        for (const auto &s : cfg_.servers)
        {
            if (s.name == key)
                return s;
        }
        return std::nullopt;
    }

    McpConfig McpServerManager::config() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_;
    }

    std::chrono::seconds McpServerManager::call_timeout() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_.call_timeout;
    }

    std::size_t McpServerManager::max_result_bytes() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_.max_result_bytes;
    }

    std::string McpServerManager::default_server_name() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return cfg_.default_server;
    }

    McpReloadReport McpServerManager::reload(McpConfig new_cfg)
    {
        McpReloadReport rep;

        // SIGHUP rebuilds the reverse channels along with their clients: a
        // changed reverse_channel block is not launch_equivalent, so the server
        // is restarted and its listener comes back on the new config. Drain
        // before taking mu_ — tearing a client down joins its SSE listener
        // thread, and that thread may be parked in forward() waiting on the
        // peer, which would otherwise hold mu_ here for a whole reverse timeout.
        // With no reverse channel configured there is nothing parked and this is
        // two uncontended mutex ops.
        struct DrainGuard
        {
            std::shared_ptr<ReverseChannelHub> hub;
            ~DrainGuard()
            {
                if (hub)
                    hub->end_drain();
            }
        } drain_guard;
        if (reverse_channel_)
        {
            reverse_channel_->begin_drain();
            drain_guard.hub = reverse_channel_;
        }

        std::lock_guard<std::mutex> lk(mu_);

        // Index old + new by name for O(1) lookups during the diff.
        std::map<std::string, const McpServerConfig *> old_by_name;
        for (const auto &s : cfg_.servers)
            old_by_name[s.name] = &s;
        std::map<std::string, const McpServerConfig *> new_by_name;
        for (const auto &s : new_cfg.servers)
            new_by_name[s.name] = &s;

        // 1) Removed — present in old, absent in new. Shutdown + drop from map.
        //    Any concurrent caller still holding a shared_ptr to this client
        //    keeps the McpClient alive until they release; its transport is
        //    closed by shutdown() so their next call_raw returns an error.
        for (const auto &[name, old_sc] : old_by_name)
        {
            if (new_by_name.count(name))
                continue;
            auto it = clients_.find(name);
            if (it != clients_.end())
            {
                it->second->shutdown();
                clients_.erase(it);
            }
            rep.removed.push_back(name);
        }

        // 2) Restarted / updated / unchanged — names in both.
        for (const auto &[name, new_sc_ptr] : new_by_name)
        {
            const auto old_it = old_by_name.find(name);
            if (old_it == old_by_name.end())
                continue; // handled in (3)
            const McpServerConfig &old_sc = *old_it->second;
            const McpServerConfig &new_sc = *new_sc_ptr;

            if (!launch_equivalent(old_sc, new_sc))
            {
                // Transport / argv / url changed → restart in place.
                if (auto cit = clients_.find(name); cit != clients_.end())
                {
                    cit->second->shutdown();
                    clients_.erase(cit);
                }
                if (auto c = make_mcp_client(new_sc, reverse_channel_))
                {
                    std::string err;
                    if (c->start(&err))
                    {
                        if (reverse_channel_ && reverse_channel_->ready())
                            c->enable_reverse_channel();
                        clients_.emplace(name, std::shared_ptr<McpClient>(std::move(c)));
                        rep.restarted.push_back(name);
                    }
                    else
                    {
                        rep.warnings.push_back(name + ": restart failed: " + err);
                    }
                }
                else
                {
                    rep.warnings.push_back(name + ": make_mcp_client returned null on restart");
                }
            }
            else if (old_sc.tool_allowlist != new_sc.tool_allowlist ||
                     old_sc.tool_denylist != new_sc.tool_denylist)
            {
                // Policy-only change — no child-process restart needed. The
                // gate reads cfg_ on every tool_permitted call, so swapping
                // cfg_ at the end of reload is enough.
                rep.updated.push_back(name);
            }
            else
            {
                rep.unchanged.push_back(name);
            }
        }

        // 3) Added — names in new but not in old. Construct + start.
        for (const auto &[name, new_sc_ptr] : new_by_name)
        {
            if (old_by_name.count(name))
                continue;
            if (auto c = make_mcp_client(*new_sc_ptr, reverse_channel_))
            {
                std::string err;
                if (c->start(&err))
                {
                    if (reverse_channel_ && reverse_channel_->ready())
                        c->enable_reverse_channel();
                    clients_.emplace(name, std::shared_ptr<McpClient>(std::move(c)));
                    rep.added.push_back(name);
                }
                else
                {
                    rep.warnings.push_back(name + ": start failed: " + err);
                }
            }
            else
            {
                rep.warnings.push_back(name + ": make_mcp_client returned null");
            }
        }

        // Swap the config last so server_config() returns the new tool_allowlist
        // /denylist consistently with the live clients_ map.
        cfg_ = std::move(new_cfg);
        return rep;
    }

    void McpServerManager::set_global_tool_ceiling(
        std::vector<std::string> ceiling)
    {
        std::lock_guard<std::mutex> lk(mu_);
        global_tool_ceiling_ = std::move(ceiling);
    }

    bool McpServerManager::tool_permitted(
        const McpServerConfig &server,
        const std::string &tool,
        const std::vector<std::string> &envelope_allowed,
        std::string *reason) const
    {
        // Denylist wins outright.
        if (contains_ci(server.tool_denylist, tool))
        {
            if (reason)
                *reason = "tool '" + tool + "' is denylisted on server '" +
                          server.name + "'";
            return false;
        }
        // Host-wide ceiling (policy.global_tool_ceiling): cannot be widened by
        // per-server allowlists or peer envelopes.
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!global_tool_ceiling_.empty() &&
                !contains_ci(global_tool_ceiling_, tool))
            {
                if (reason)
                    *reason = "tool '" + tool +
                              "' is outside policy.global_tool_ceiling";
                return false;
            }
        }
        // Allowlist: if present, tool must be in it.
        if (!server.tool_allowlist.empty() &&
            !contains_ci(server.tool_allowlist, tool))
        {
            if (reason)
                *reason = "tool '" + tool + "' is not in the allowlist for "
                                            "server '" +
                          server.name + "'";
            return false;
        }
        // Envelope narrowing: the peer can only NARROW, never widen. If the
        // envelope listed any tools, the requested tool must be among them.
        if (!envelope_allowed.empty() && !contains_ci(envelope_allowed, tool))
        {
            if (reason)
                *reason = "tool '" + tool + "' is excluded by the "
                                            "envelope's allowed_tools narrowing";
            return false;
        }
        return true;
    }

    // ---------------------------------------------------------------------------
    // McpCallHandler — passthrough
    // ---------------------------------------------------------------------------
    CapabilityResult McpCallHandler::handle(const Envelope &env,
                                            const CallContext &ctx)
    {
        std::string request_json = to_string(env.payload);

        // Determine the target server. The analyst-private
        // selector is `params._server` (NOT a top-level `server` field). The
        // receptacle reads it and strips it before forwarding so the upstream
        // MCP server never sees the extension.
        //
        // We also accept legacy shapes for forward-compat: a top-level
        // `_server` or top-level `server`. The bridge's vault_client.cpp has
        // always emitted params._server (see comment at vault_client.cpp:147),
        // but earlier receptacle code read top-level `server` — which silently
        // fell back to cfg_.default_server (typically "files") and rejected
        // every Vault snapshot/news/forecast/correlate call with
        // "tool 'X' is not in the allowlist for server 'files'".
        std::string server_name;
        {
            json j = json::parse(request_json, nullptr, /*allow_exceptions=*/false);
            if (j.is_discarded() || !j.is_object())
            {
                return jsonrpc_error_result(
                    "null", -32700,
                    "mcp.call payload is not a JSON-RPC request object");
            }
            // Canonical location.
            if (j.contains("params") && j["params"].is_object() &&
                j["params"].contains("_server") &&
                j["params"]["_server"].is_string())
            {
                server_name = j["params"]["_server"].get<std::string>();
                j["params"].erase("_server");
                request_json = j.dump();
            }
            // Legacy / fallback shapes.
            else if (j.contains("_server") && j["_server"].is_string())
            {
                server_name = j["_server"].get<std::string>();
                j.erase("_server");
                request_json = j.dump();
            }
            else if (j.contains("server") && j["server"].is_string())
            {
                server_name = j["server"].get<std::string>();
                j.erase("server");
                request_json = j.dump();
            }
        }

        auto scfg = mgr_->server_config(server_name);
        auto client = mgr_->server(server_name);
        const std::string id = extract_jsonrpc_id(request_json);
        if (!client || !scfg)
        {
            return jsonrpc_error_result(
                id, -32601,
                "unknown mcp server '" +
                    (server_name.empty() ? mgr_->default_server_name()
                                         : server_name) +
                    "'");
        }

        const std::string method = jsonrpc_method(request_json);

        // Deny-by-default for MCP methods. The handshake is terminated locally
        // so the receptacle continues to own exactly one upstream session.
        if (method != "initialize" &&
            method != "notifications/initialized" &&
            method != "ping" &&
            method != "tools/list" &&
            method != "tools/call")
        {
            return jsonrpc_error_result(
                id, -32601,
                "mcp method '" + (method.empty() ? std::string("<missing>") : method) +
                    "' is not permitted (allowed: initialize, "
                    "notifications/initialized, ping, tools/list, tools/call)");
        }

        if (method == "initialize")
        {
            std::string err;
            if (!client->start(&err))
            {
                return jsonrpc_error_result(id, -32099,
                                            "mcp server unavailable: " + err);
            }
            const std::string body =
                initialize_result_json(id, *client, *scfg);
            CapabilityResult r;
            r.content_type = std::string(kContentTypeJson);
            r.payload.assign(body.begin(), body.end());
            return r;
        }

        if (method == "notifications/initialized")
        {
            // The paired bridge is acknowledging the receptacle's local
            // handshake, not opening another upstream session. The Y envelope
            // reply itself is the transport acknowledgement.
            CapabilityResult r;
            r.content_type = std::string(kContentTypeJson);
            return r;
        }

        // Discovery is policy-filtered too: a peer may list only the tools it
        // could actually invoke under host policy + envelope narrowing.
        if (method == "tools/list")
        {
            std::string err;
            if (!client->start(&err))
            {
                return jsonrpc_error_result(id, -32099,
                                            "mcp server unavailable: " + err);
            }
            const std::string body = filtered_tools_list_json(
                id, client->tools(), *mgr_, *scfg, env.policy.allowed_tools);
            CapabilityResult r;
            r.content_type = std::string(kContentTypeJson);
            r.payload.assign(body.begin(), body.end());
            return r;
        }

        if (method == "tools/call")
        {
            // Tool gating for tools/call — denied / unparseable names never reach
            // the server.
            const auto tool = tools_call_name(request_json);
            if (!tool || tool->empty())
            {
                return jsonrpc_error_result(
                    id, -32602,
                    "tools/call requires a parseable params.name tool name");
            }
            {
                std::string reason;
                if (!mgr_->tool_permitted(*scfg, *tool,
                                          env.policy.allowed_tools, &reason))
                {
                    return jsonrpc_error_result(id, -32601, reason);
                }
            }
        }

        // ping and tools/call both run on the receptacle-owned upstream session.
        // In particular, ping is not answered locally: remote health tracking
        // must observe a stopped upstream service.
        const std::size_t max_result_bytes = mgr_->max_result_bytes();
        const McpResponse resp = client->call_raw(request_json,
                                                  mgr_->call_timeout(),
                                                  ctx.cancel,
                                                  max_result_bytes);

        // Size cap — defence-in-depth above the daemon's message limit. A reply
        // larger than the configured cap is replaced with a JSON-RPC error so we
        // never emit a truncated (and therefore invalid) JSON-RPC response.
        if (resp.raw_json.size() > max_result_bytes)
        {
            return jsonrpc_error_result(
                id, -32099,
                "mcp result exceeds max_result_bytes (" +
                    std::to_string(max_result_bytes) + ")");
        }

        CapabilityResult r;
        r.content_type = std::string(kContentTypeJson);
        r.payload.assign(resp.raw_json.begin(), resp.raw_json.end());
        // is_error reflects a TRANSPORT/policy failure on our side. A JSON-RPC
        // `error` member from the server is a valid response and forwarded
        // verbatim without the ".error" capability suffix.
        r.is_error = !resp.ok();
        return r;
    }

    // ---------------------------------------------------------------------------
    // McpToolsHandler — formatted tools/list
    // ---------------------------------------------------------------------------
    CapabilityResult McpToolsHandler::handle(const Envelope &env,
                                             const CallContext & /*ctx*/)
    {
        // Optional payload = a server name; otherwise the default server.
        std::string server_name;
        {
            std::string body = to_string(env.payload);
            // Trim whitespace.
            const auto b = body.find_first_not_of(" \t\r\n");
            const auto e = body.find_last_not_of(" \t\r\n");
            if (b != std::string::npos)
                server_name = body.substr(b, e - b + 1);
        }

        auto scfg = mgr_->server_config(server_name);
        auto client = mgr_->server(server_name);
        if (!client || !scfg)
        {
            return make_error_result(
                "unknown mcp server '" +
                    (server_name.empty() ? mgr_->default_server_name()
                                         : server_name) +
                    "'",
                "unknown_server");
        }
        std::string err;
        if (!client->start(&err))
        {
            return make_error_result("mcp server unavailable: " + err,
                                     "server_unavailable");
        }

        std::vector<ToolInfo> tools;
        for (const auto &t : client->tools())
        {
            if (mgr_->tool_permitted(*scfg, t.name, env.policy.allowed_tools,
                                     nullptr))
            {
                tools.push_back(t);
            }
        }
        std::ostringstream os;
        os << "MCP server '" << client->name() << "' exposes " << tools.size()
           << " tool(s):\n";
        for (const auto &t : tools)
        {
            os << "  - " << t.name;
            if (!t.description.empty())
                os << " — " << t.description;
            os << "\n";
        }

        CapabilityResult r;
        r.content_type = std::string(kContentTypeText);
        const std::string text = os.str();
        r.payload.assign(text.begin(), text.end());
        return r;
    }

    // ---------------------------------------------------------------------------
    // McpCallToolHandler — "<tool> <json-args>" → tools/call
    // ---------------------------------------------------------------------------
    CapabilityResult McpCallToolHandler::handle(const Envelope &env,
                                                const CallContext &ctx)
    {
        const std::string body = to_string(env.payload);

        // Split into "<tool>" and "<json-args>" on first whitespace run.
        const auto first = body.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
        {
            return make_error_result("usage: <tool> <json-args>", "bad_request");
        }
        const auto sp = body.find_first_of(" \t\r\n", first);
        std::string tool = body.substr(first, sp - first);
        std::string args = (sp == std::string::npos) ? "{}" : body.substr(sp);
        {
            const auto ab = args.find_first_not_of(" \t\r\n");
            args = (ab == std::string::npos) ? "{}" : args.substr(ab);
        }

        json args_json = json::parse(args, nullptr, /*allow_exceptions=*/false);
        if (args_json.is_discarded())
        {
            return make_error_result("arguments are not valid JSON", "bad_args");
        }

        const std::string server_name; // wrappers use the default server
        auto scfg = mgr_->server_config(server_name);
        auto client = mgr_->server(server_name);
        if (!client || !scfg)
        {
            return make_error_result("no default mcp server configured",
                                     "unknown_server");
        }

        std::string reason;
        if (!mgr_->tool_permitted(*scfg, tool, env.policy.allowed_tools, &reason))
        {
            return make_error_result(reason, "tool_denied");
        }

        json req = {
            {"jsonrpc", "2.0"},
            {"id", "recept-call"},
            {"method", "tools/call"},
            {"params", {{"name", tool}, {"arguments", std::move(args_json)}}},
        };
        const McpResponse resp = client->call_raw(req.dump(),
                                                  mgr_->call_timeout(),
                                                  ctx.cancel,
                                                  mgr_->max_result_bytes());
        if (!resp.ok())
        {
            return make_error_result(
                std::string("mcp call failed: ") + mcp_status_label(resp.status) +
                    (resp.error_message.empty() ? "" : " (" + resp.error_message + ")"),
                "mcp_error");
        }

        // Extract textual content from the JSON-RPC result for a human reply.
        json parsed = json::parse(resp.raw_json, nullptr, /*allow_exceptions=*/false);
        std::string text;
        if (!parsed.is_discarded() && parsed.is_object())
        {
            if (parsed.contains("error"))
            {
                std::string msg = "tool error";
                if (parsed["error"].is_object() && parsed["error"].contains("message") &&
                    parsed["error"]["message"].is_string())
                    msg = parsed["error"]["message"].get<std::string>();
                return make_error_result(msg, "tool_error");
            }
            if (parsed.contains("result") && parsed["result"].is_object())
            {
                const auto &result = parsed["result"];
                if (result.contains("content") && result["content"].is_array())
                {
                    for (const auto &c : result["content"])
                    {
                        if (c.is_object() && c.contains("type") &&
                            c["type"] == "text" && c.contains("text") &&
                            c["text"].is_string())
                        {
                            if (!text.empty())
                                text += "\n";
                            text += c["text"].get<std::string>();
                        }
                    }
                }
                if (text.empty())
                    text = result.dump();
            }
        }
        if (text.empty())
            text = resp.raw_json;

        CapabilityResult r;
        r.content_type = std::string(kContentTypeText);
        r.payload.assign(text.begin(), text.end());
        return r;
    }
} // namespace y_agent_receptacle
