// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpClient — see include/y_llm_bridge/mcp_client.h for the contract.
//
// JSON-RPC 2.0 over Streamable HTTP. Each call is one libcurl POST; the
// (possibly SSE-wrapped) response body is parsed back into a JSON-RPC object.
// Modelled on agent_receptacle/src/mcp_client.cpp's McpHttpClient, trimmed to
// the single HTTP transport the Analyst needs.
#include "y_llm_bridge/mcp_client.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>
#include <curl/curl.h>

#include <algorithm>
#include <iostream>
#include <mutex>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        // MCP protocol version we negotiate. Matches the value the Python `mcp` SDK
        // and the receptacle's client speak.
        constexpr const char *kMcpProtocolVersion = "2024-11-05";

        std::once_flag g_curl_once;
        void ensure_curl_global()
        {
            std::call_once(g_curl_once, []
                           { curl_global_init(CURL_GLOBAL_DEFAULT); });
        }

        std::vector<McpToolInfo> parse_tools_list(const std::string &raw_json)
        {
            std::vector<McpToolInfo> out;
            json j = json::parse(raw_json, nullptr, /*allow_exceptions=*/false);
            if (j.is_discarded() || !j.is_object())
                return out;
            if (!j.contains("result") || !j["result"].is_object())
                return out;
            const auto &result = j["result"];
            if (!result.contains("tools") || !result["tools"].is_array())
                return out;
            for (const auto &t : result["tools"])
            {
                if (!t.is_object())
                    continue;
                McpToolInfo info;
                if (t.contains("name") && t["name"].is_string())
                    info.name = t["name"].get<std::string>();
                if (t.contains("description") && t["description"].is_string())
                    info.description = t["description"].get<std::string>();
                if (t.contains("inputSchema"))
                    info.input_schema_json = t["inputSchema"].dump();
                if (!info.name.empty())
                    out.push_back(std::move(info));
            }
            return out;
        }

        struct CurlWriteCtx
        {
            std::string *body = nullptr;
            std::size_t max_response_bytes = 0;
            bool too_large = false;
        };

        std::size_t curl_write(char *ptr, std::size_t size, std::size_t nmemb,
                               void *userdata)
        {
            auto *ctx = static_cast<CurlWriteCtx *>(userdata);
            const std::size_t n = size * nmemb;
            if (!ctx || !ctx->body)
                return 0;
            if (ctx->max_response_bytes > 0 &&
                ctx->body->size() + n > ctx->max_response_bytes)
            {
                ctx->too_large = true;
                return 0; // abort the transfer
            }
            ctx->body->append(ptr, n);
            return n;
        }

        // Capture the Mcp-Session-Id response header (case-insensitive). The Streamable
        // HTTP transport mints the session on the initialize response and requires it
        // on every later request; without it a stateful server 4xx's tools/list.
        std::size_t curl_header(char *buffer, std::size_t size, std::size_t nitems,
                                void *userdata)
        {
            auto *out = static_cast<std::string *>(userdata);
            const std::size_t n = size * nitems;
            if (out)
            {
                std::string line(buffer, n);
                const std::size_t colon = line.find(':');
                if (colon != std::string::npos)
                {
                    std::string name = line.substr(0, colon);
                    for (auto &c : name)
                        c = static_cast<char>(::tolower(c));
                    if (name == "mcp-session-id")
                    {
                        std::string val = line.substr(colon + 1);
                        // trim CR/LF + surrounding whitespace
                        while (!val.empty() && (val.front() == ' ' || val.front() == '\t'))
                            val.erase(val.begin());
                        while (!val.empty() && (val.back() == '\r' || val.back() == '\n' ||
                                                val.back() == ' ' || val.back() == '\t'))
                            val.pop_back();
                        if (!val.empty())
                            *out = val;
                    }
                }
            }
            return n;
        }

    } // namespace

    std::string jsonrpc_request_id(const std::string &request_json)
    {
        json req = json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (!req.is_discarded() && req.is_object() && req.contains("id"))
            return req["id"].dump();
        return "null";
    }

    std::string synth_rpc_error(const std::string &id_json,
                                int code,
                                const std::string &message)
    {
        json id = json::parse(id_json, nullptr, /*allow_exceptions=*/false);
        if (id.is_discarded())
            id = nullptr;
        json j = {{"jsonrpc", "2.0"},
                  {"id", id},
                  {"error", {{"code", code}, {"message", message}}}};
        return j.dump();
    }

    McpClient::McpClient(Config cfg) : cfg_(std::move(cfg))
    {
        ensure_curl_global();
    }

    McpClient::~McpClient() = default;

    bool McpClient::started() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return started_;
    }

    bool McpClient::ensure_started()
    {
        if (started())
            return true;
        // Serialise with any in-progress handshake, then re-check: a racing caller
        // may have completed the handshake while we waited, so we must not kick off
        // a redundant second one (which would reset the freshly-minted session_id_).
        std::lock_guard<std::mutex> hs(handshake_mu_);
        if (started())
            return true;
        return start_locked(nullptr);
    }

    std::vector<McpToolInfo> McpClient::tools() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return tools_;
    }

    std::string McpClient::server_name() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return server_name_;
    }

    std::string McpClient::server_version() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return server_version_;
    }

    std::string McpClient::server_instructions() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return server_instructions_;
    }

    bool McpClient::ping(std::string *err)
    {
        if (!started())
        {
            if (err)
                *err = "MCP client is not started";
            return false;
        }

        json request = {{"jsonrpc", "2.0"},
                        {"id", next_id()},
                        {"method", "ping"}};
        const auto timeout = std::chrono::seconds(
            std::max(1, cfg_.timeout_seconds));
        CallResult response = call_raw(request.dump(), timeout);
        if (!response.ok)
        {
            if (err)
                *err = "ping failed (" + response.error + ")";
            return false;
        }
        json parsed = json::parse(response.response_json, nullptr,
                                  /*allow_exceptions=*/false);
        if (parsed.is_discarded() || !parsed.is_object())
        {
            if (err)
                *err = "ping returned a malformed response";
            return false;
        }
        if (parsed.contains("error"))
        {
            if (err)
            {
                const auto &rpc_error = parsed["error"];
                *err = "ping returned JSON-RPC error";
                if (rpc_error.is_object() && rpc_error.contains("message") &&
                    rpc_error["message"].is_string())
                {
                    *err += ": " + rpc_error["message"].get<std::string>();
                }
            }
            return false;
        }
        if (!parsed.contains("result"))
        {
            if (err)
                *err = "ping returned no result";
            return false;
        }
        if (err)
            err->clear();
        return true;
    }

    std::string McpClient::next_id()
    {
        std::lock_guard<std::mutex> lk(call_mu_);
        return std::to_string(++id_counter_);
    }

    McpClient::SessionHeaders McpClient::session_headers() const
    {
        std::lock_guard<std::mutex> lk(call_mu_);
        return SessionHeaders{session_id_, protocol_version_, session_generation_};
    }

    McpClient::CallResult McpClient::post_body_for_session(
        const std::string &body, std::chrono::milliseconds timeout,
        const SessionHeaders &session)
    {
        return call_raw_impl(body, timeout, &session);
    }

    McpClient::CallResult McpClient::call_raw(const std::string &request_json,
                                              std::chrono::milliseconds timeout)
    {
        return call_raw_impl(request_json, timeout, nullptr);
    }

    McpClient::CallResult McpClient::call_raw_impl(
        const std::string &request_json, std::chrono::milliseconds timeout,
        const SessionHeaders *fixed_session)
    {
        CallResult r;
        if (cfg_.url.empty())
        {
            r.error = "not_configured";
            r.response_json = synth_rpc_error("null", -32099,
                                              "MCP server url not configured");
            return r;
        }

        // Recover the request id so synthesised errors correlate.
        const std::string id_json = jsonrpc_request_id(request_json);

        CURL *curl = curl_easy_init();
        if (!curl)
        {
            r.error = "transport";
            r.response_json = synth_rpc_error(id_json, -32099, "curl_easy_init failed");
            return r;
        }

        struct curl_slist *headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers,
                                    "Accept: application/json, text/event-stream");
        // Echo the session id + negotiated protocol version once initialize has
        // established them. Snapshot them under call_mu_ (a handshake on another
        // lane may be resetting them) but DON'T hold the lock across the transfer
        // below — each POST is an independent libcurl handle, so serialising the
        // network I/O here would funnel every session's tool calls through one
        // lock and let a slow/long-poll call (net_wait_alert) starve every other
        // session. curl_slist_append copies the strings, so the temporaries are
        // safe to drop when the lock is released.
        SessionHeaders request_session;
        {
            std::lock_guard<std::mutex> lk(call_mu_);
            request_session = fixed_session
                                  ? *fixed_session
                                  : SessionHeaders{session_id_, protocol_version_,
                                                   session_generation_};
            if (!request_session.session_id.empty())
            {
                headers = curl_slist_append(
                    headers,
                    ("Mcp-Session-Id: " + request_session.session_id).c_str());
            }
            if (!request_session.protocol_version.empty())
            {
                headers = curl_slist_append(
                    headers, ("MCP-Protocol-Version: " +
                              request_session.protocol_version)
                                 .c_str());
            }
        }

        std::string body;
        std::string resp_session_id;
        CurlWriteCtx wctx;
        wctx.body = &body;
        wctx.max_response_bytes = cfg_.max_response_bytes;

        curl_easy_setopt(curl, CURLOPT_URL, cfg_.url.c_str());
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request_json.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                         static_cast<long>(request_json.size()));
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &wctx);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, &resp_session_id);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        if (timeout.count() > 0)
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                             static_cast<long>(timeout.count()));
        // http/https only — never let a config typo reach file:// etc.
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

        const CURLcode rc = curl_easy_perform(curl);
        long http_status = 0;
        if (rc == CURLE_OK)
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        // Adopt the session id the server minted (sent on the initialize response).
        // Captured even on a 4xx so a re-handshake can pick it up; harmless to
        // store an empty value. Brief lock — the transfer already ran unlocked.
        if (!fixed_session && !resp_session_id.empty())
        {
            std::lock_guard<std::mutex> lk(call_mu_);
            // Ignore a late response from a request sent on a session generation
            // that a concurrent re-handshake has already invalidated.
            if (session_generation_ == request_session.generation &&
                session_id_ != resp_session_id)
            {
                session_id_ = resp_session_id;
                ++session_generation_;
            }
        }

        if (wctx.too_large)
        {
            r.error = "bad_response";
            r.response_json = synth_rpc_error(id_json, -32099,
                                              "MCP server response exceeds max_response_bytes");
            return r;
        }
        if (rc == CURLE_OPERATION_TIMEDOUT)
        {
            r.error = "timeout";
            r.response_json = synth_rpc_error(id_json, -32099, "MCP server call timed out");
            return r;
        }
        if (rc != CURLE_OK)
        {
            r.error = "transport";
            r.response_json = synth_rpc_error(id_json, -32099,
                                              std::string("MCP server transport error: ") +
                                                  curl_easy_strerror(rc));
            return r;
        }
        if (http_status >= 400)
        {
            r.error = "http_error";
            r.response_json = synth_rpc_error(id_json, -32099,
                                              "MCP server http status " +
                                                  std::to_string(http_status));
            return r;
        }

        // Empty 2xx bodies are success for notifications/initialized and for
        // POSTed JSON-RPC *responses* to server-initiated requests (sampling
        // answers get HTTP 202 with no body from the Python MCP SDK).
        if (body.empty())
        {
            r.ok = true;
            r.response_json = "{}";
            return r;
        }

        const std::string jsonrpc = agent::plugin::util::extract_jsonrpc_body(body);
        json parsed = json::parse(jsonrpc, nullptr, /*allow_exceptions=*/false);
        if (parsed.is_discarded() || !parsed.is_object())
        {
            r.error = "bad_response";
            r.response_json = synth_rpc_error(id_json, -32099,
                                              "MCP server returned a non-JSON-RPC body");
            return r;
        }
        // Best-effort id check — notifications (handshake) pass id_json "null".
        r.ok = true;
        r.response_json = jsonrpc;
        return r;
    }

    McpClient::CallResult McpClient::call_tool(const std::string &tool_name,
                                               const std::string &arguments_json,
                                               std::chrono::milliseconds timeout)
    {
        // Normalise arguments to a JSON object — the model occasionally emits an
        // empty string for a nullary tool. Non-object / unparseable args used to
        // silently become {} (weak models then called tools with empty params);
        // fail loudly like VaultTool's bad_arguments_json path instead.
        json args = json::object();
        {
            std::string trimmed = arguments_json;
            // cheap left-trim
            std::size_t s = trimmed.find_first_not_of(" \t\r\n");
            if (s == std::string::npos)
                trimmed.clear();
            if (!trimmed.empty())
            {
                json parsed = json::parse(trimmed, nullptr,
                                          /*allow_exceptions=*/false);
                if (parsed.is_discarded() || !parsed.is_object())
                {
                    CallResult bad;
                    bad.ok = false;
                    bad.error = "bad_arguments_json";
                    bad.response_json =
                        "{\"error\":\"tool arguments must be a JSON object\"}";
                    return bad;
                }
                args = std::move(parsed);
            }
        }

        // Build a fresh JSON-RPC request (new id each attempt so a retry never
        // reuses an id).
        auto build = [&]() -> std::string
        {
            json req = {
                {"jsonrpc", "2.0"},
                {"id", next_id()},
                {"method", "tools/call"},
                {"params", {{"name", tool_name}, {"arguments", args}}},
            };
            return req.dump();
        };

        // Lazy connect: if we never handshook (the server came up after the bridge),
        // do it now so start order doesn't matter.
        ensure_started();

        CallResult cr = call_raw(build(), timeout);

        // A restarted MCP server invalidates our cached session id, so the next call
        // gets a transport failure or an HTTP 4xx ("Missing/invalid session ID").
        // Re-handshake once and retry so a server bounce self-heals without a
        // bridge restart. We only retry these two wire tags — never a timeout
        // (a long-poll) or a JSON-RPC/isError result (those are ok at the wire).
        if (!cr.ok && (cr.error == "transport" || cr.error == "http_error"))
        {
            if (start(nullptr))
            {
                cr = call_raw(build(), timeout);
            }
        }
        return cr;
    }

    bool McpClient::list_tools_probe(std::vector<McpToolInfo> *out,
                                     std::string *err)
    {
        // Read-only re-list on the existing session. No handshake_mu_ / no session
        // reset — this is just another RPC (like call_tool), so it runs concurrently
        // with in-flight tool calls on other lanes and never disturbs session_id_.
        if (err)
            err->clear(); // a stale err must never survive a successful probe
        if (!started())
        {
            if (err)
                *err = "not_started";
            return false;
        }
        const auto timeout = std::chrono::seconds(std::max(5, cfg_.timeout_seconds));
        json tl = {{"jsonrpc", "2.0"},
                   {"id", next_id()},
                   {"method", "tools/list"}};
        CallResult tr = call_raw(tl.dump(), timeout);
        if (!tr.ok)
        {
            if (err)
                *err = tr.error;
            return false;
        }
        if (out)
            *out = parse_tools_list(tr.response_json);
        return true;
    }

    bool McpClient::start(std::string *err)
    {
        // Public re-handshake entry point (also the call_tool retry path): always
        // performs the handshake, but under handshake_mu_ so two callers can't
        // interleave their initialize / follow-up requests.
        std::lock_guard<std::mutex> hs(handshake_mu_);
        return start_locked(err);
    }

    bool McpClient::start_locked(std::string *err)
    {
        // Precondition: handshake_mu_ held by the caller.
        const auto handshake_timeout =
            std::chrono::seconds(std::max(5, cfg_.timeout_seconds));

        // A fresh handshake re-establishes session + version from scratch. Reset
        // under call_mu_ so the clear is atomic against a concurrent call_raw() on
        // another lane that reads session_id_ to build its request headers.
        {
            std::lock_guard<std::mutex> lk(call_mu_);
            session_id_.clear();
            protocol_version_.clear();
            ++session_generation_;
        }

        std::string discovered_server_name;
        std::string discovered_server_version;
        std::string discovered_server_instructions;

        // 1. initialize
        {
            json caps = json::object();
            // Advertise sampling only when a receive loop will be started
            // on this session (see McpSamplingReceiver). Empty object = the
            // SamplingCapability shape the Python SDK checks for.
            if (cfg_.sampling_enabled)
            {
                caps["sampling"] = json::object();
            }
            json init = {
                {"jsonrpc", "2.0"},
                {"id", next_id()},
                {"method", "initialize"},
                {"params", {
                               {"protocolVersion", kMcpProtocolVersion},
                               {"capabilities", std::move(caps)},
                               {"clientInfo", {{"name", cfg_.client_name}, {"version", cfg_.client_version}}},
                           }},
            };
            CallResult ir = call_raw(init.dump(), handshake_timeout);
            if (!ir.ok)
            {
                if (err)
                    *err = "initialize failed (" + ir.error + ")";
                return false;
            }
            json parsed = json::parse(ir.response_json, nullptr,
                                      /*allow_exceptions=*/false);
            if (parsed.is_discarded() || !parsed.is_object() ||
                !parsed.contains("result"))
            {
                if (err)
                    *err = "initialize returned no result";
                return false;
            }
            // Adopt the server's negotiated protocol version so the required
            // MCP-Protocol-Version header on later requests matches what the
            // server chose (it may differ from the version we proposed).
            std::string negotiated_protocol = kMcpProtocolVersion;
            if (parsed["result"].is_object() &&
                parsed["result"].contains("protocolVersion") &&
                parsed["result"]["protocolVersion"].is_string())
            {
                negotiated_protocol = parsed["result"]["protocolVersion"].get<std::string>();
            }
            {
                std::lock_guard<std::mutex> lk(call_mu_);
                protocol_version_ = std::move(negotiated_protocol);
            }
            const auto &result = parsed["result"];
            if (result.is_object() && result.contains("serverInfo") &&
                result["serverInfo"].is_object())
            {
                const auto &server_info = result["serverInfo"];
                if (server_info.contains("name") &&
                    server_info["name"].is_string())
                {
                    discovered_server_name = server_info["name"].get<std::string>();
                }
                if (server_info.contains("version") &&
                    server_info["version"].is_string())
                {
                    discovered_server_version = server_info["version"].get<std::string>();
                }
            }
            if (result.is_object() && result.contains("instructions") &&
                result["instructions"].is_string())
            {
                discovered_server_instructions = result["instructions"].get<std::string>();
            }
        }

        // 2. notifications/initialized (no id → no response expected)
        {
            json inited = {{"jsonrpc", "2.0"},
                           {"method", "notifications/initialized"}};
            // Fire-and-best-effort: a 200/202 with empty body is fine. We reuse
            // call_raw but tolerate a non-JSON-RPC (empty) reply.
            (void)call_raw(inited.dump(), handshake_timeout);
        }

        // 3. tools/list
        std::vector<McpToolInfo> discovered;
        {
            json tl = {{"jsonrpc", "2.0"},
                       {"id", next_id()},
                       {"method", "tools/list"}};
            CallResult tr = call_raw(tl.dump(), handshake_timeout);
            if (!tr.ok)
            {
                if (err)
                    *err = "tools/list failed (" + tr.error + ")";
                return false;
            }
            discovered = parse_tools_list(tr.response_json);
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            tools_ = std::move(discovered);
            server_name_ = std::move(discovered_server_name);
            server_version_ = std::move(discovered_server_version);
            server_instructions_ = std::move(discovered_server_instructions);
            started_ = true;
        }
        return true;
    }

} // namespace y_llm_bridge
