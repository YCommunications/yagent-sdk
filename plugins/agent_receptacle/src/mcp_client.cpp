// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpClient implementations — stdio child process + Streamable HTTP.
#include "y_agent_receptacle/mcp_client.h"
#include "y_agent_receptacle/child_process.h"
#include "y_agent_receptacle/reverse_channel.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>
#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace y_agent_receptacle
{
    using json = nlohmann::json;

    namespace
    {
        constexpr const char *kMcpProtocolVersion = "2024-11-05";
        constexpr const char *kClientName = "y-agent-receptacle";
        constexpr const char *kClientVersion = "0.1.0";
        constexpr std::size_t kHandshakeMaxBytes = 2u * 1024u * 1024u;

        std::once_flag g_curl_once;
        void ensure_curl_global()
        {
            std::call_once(g_curl_once, []
                           { curl_global_init(CURL_GLOBAL_DEFAULT); });
        }

        std::uint64_t now_ms()
        {
            using namespace std::chrono;
            return static_cast<std::uint64_t>(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
                    .count());
        }

        // Compact one-line JSON dump (no embedded newlines — required by the MCP
        // stdio framing where messages are newline-delimited).
        std::string compact(const json &j) { return j.dump(); }

        std::vector<ToolInfo> parse_tools_list(const std::string &raw_json)
        {
            std::vector<ToolInfo> out;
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
                ToolInfo info;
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

        struct InitializeMetadata
        {
            std::string server_name;
            std::string server_version;
            std::string instructions;
            std::string protocol_version = kMcpProtocolVersion;
        };

        bool parse_initialize_metadata(const std::string &raw_json,
                                       InitializeMetadata *out)
        {
            if (!out)
                return false;
            const json response =
                json::parse(raw_json, nullptr, /*allow_exceptions=*/false);
            if (response.is_discarded() || !response.is_object() ||
                !response.contains("result") || !response["result"].is_object())
            {
                return false;
            }
            const auto &result = response["result"];
            if (result.contains("protocolVersion") &&
                result["protocolVersion"].is_string())
            {
                out->protocol_version =
                    result["protocolVersion"].get<std::string>();
            }
            if (result.contains("instructions") && result["instructions"].is_string())
                out->instructions = result["instructions"].get<std::string>();
            if (result.contains("serverInfo") && result["serverInfo"].is_object())
            {
                const auto &info = result["serverInfo"];
                if (info.contains("name") && info["name"].is_string())
                    out->server_name = info["name"].get<std::string>();
                if (info.contains("version") && info["version"].is_string())
                    out->server_version = info["version"].get<std::string>();
            }
            return true;
        }

        bool response_would_exceed(std::size_t current,
                                   std::size_t incoming,
                                   std::size_t cap)
        {
            return cap > 0 && incoming > cap - std::min(current, cap);
        }

        std::string restore_jsonrpc_id(const std::string &response_json,
                                       const std::string &caller_id_json)
        {
            json response =
                json::parse(response_json, nullptr, /*allow_exceptions=*/false);
            json caller_id =
                json::parse(caller_id_json, nullptr, /*allow_exceptions=*/false);
            if (response.is_discarded() || !response.is_object() ||
                caller_id.is_discarded())
            {
                return response_json;
            }
            response["id"] = std::move(caller_id);
            return response.dump();
        }
    } // namespace

    const char *mcp_status_label(McpStatus s)
    {
        switch (s)
        {
        case McpStatus::Ok:
            return "ok";
        case McpStatus::NotStarted:
            return "not_started";
        case McpStatus::SpawnFailed:
            return "spawn_failed";
        case McpStatus::Timeout:
            return "timeout";
        case McpStatus::Cancelled:
            return "cancelled";
        case McpStatus::TransportErr:
            return "transport_error";
        case McpStatus::BadResponse:
            return "bad_response";
        case McpStatus::Busy:
            return "busy";
        case McpStatus::StaleSession:
            return "stale_session";
        }
        return "unknown";
    }

    std::string make_jsonrpc_error(const std::string &id_json,
                                   int code,
                                   const std::string &message)
    {
        json id = json::parse(id_json, nullptr, /*allow_exceptions=*/false);
        if (id.is_discarded())
            id = nullptr;
        json j = {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {{"code", code}, {"message", message}}},
        };
        return j.dump();
    }

    std::string extract_jsonrpc_id(const std::string &request_json)
    {
        json j = json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !j.is_object() || !j.contains("id"))
            return "null";
        return j["id"].dump();
    }

    std::string jsonrpc_method(const std::string &request_json)
    {
        json j = json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !j.is_object() || !j.contains("method") ||
            !j["method"].is_string())
            return {};
        return j["method"].get<std::string>();
    }

    std::optional<std::string> tools_call_name(const std::string &request_json)
    {
        json j = json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (j.is_discarded() || !j.is_object())
            return std::nullopt;
        if (!j.contains("method") || !j["method"].is_string())
            return std::nullopt;
        if (j["method"].get<std::string>() != "tools/call")
            return std::nullopt;
        if (!j.contains("params") || !j["params"].is_object())
            return std::nullopt;
        const auto &p = j["params"];
        if (!p.contains("name") || !p["name"].is_string())
            return std::nullopt;
        return p["name"].get<std::string>();
    }

    // ---------------------------------------------------------------------------
    // McpClientBase — shared handshake + tools/list caching + serialisation.
    // ---------------------------------------------------------------------------
    namespace
    {

        class McpClientBase : public McpClient
        {
        public:
            explicit McpClientBase(McpServerConfig cfg) : cfg_(std::move(cfg)) {}

            const std::string &name() const override { return cfg_.name; }
            const std::string &transport() const override { return cfg_.transport; }

            // Audit C4 fix: split state_mu_ (fast accessor) from call_mu_ (in-flight
            // RPC). started()/tools() previously blocked behind a 10-min chat RPC
            // because the same mutex serialised both the accessor and the exchange.
            bool started() const override
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                return started_ && transport_live();
            }

            std::vector<ToolInfo> tools() const override
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                return tools_;
            }

            std::string server_name() const override
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                return server_name_;
            }

            std::string server_version() const override
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                return server_version_;
            }

            std::string server_instructions() const override
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                return server_instructions_;
            }

            std::string protocol_version() const override
            {
                std::lock_guard<std::mutex> lk(state_mu_);
                return protocol_version_;
            }

            bool start(std::string *err) override
            {
                std::lock_guard<std::mutex> lk(call_mu_);
                return start_locked(err);
            }

            void shutdown() override
            {
                std::lock_guard<std::mutex> lk(call_mu_);
                close_transport();
                std::lock_guard<std::mutex> sk(state_mu_);
                started_ = false;
            }

            McpResponse call_raw(
                const std::string &request_json,
                std::chrono::milliseconds timeout,
                const std::shared_ptr<std::atomic<bool>> &cancel,
                std::size_t max_response_bytes,
                bool nowait) override
            {
                // One upstream MCP session may serve several remote clients (for
                // example the interactive client and a dedicated alert client), and
                // those clients can legally reuse the same JSON-RPC ids. Namespace
                // every request on the receptacle-owned session, then restore the
                // caller's id in the response before returning it.
                const std::string caller_id = extract_jsonrpc_id(request_json);
                std::string upstream_request = request_json;
                bool id_rewritten = false;
                {
                    json request =
                        json::parse(request_json, nullptr, /*allow_exceptions=*/false);
                    if (!request.is_discarded() && request.is_object() &&
                        request.contains("id"))
                    {
                        request["id"] = "recept-peer-" +
                                        std::to_string(++peer_request_counter_);
                        upstream_request = request.dump();
                        id_rewritten = true;
                    }
                }
                const std::string upstream_id =
                    extract_jsonrpc_id(upstream_request);

                // stdio: one pipe pair + a shared read buffer — the whole exchange
                // MUST be serialised, so call_mu_ is held from here to return.
                // HTTP: each POST is an independent libcurl transfer, so call_mu_
                // only guards the initialize handshake; once started_, exchanges
                // run concurrently. Serialising them would funnel every session's
                // tool calls through one lock and let a single slow or long-poll
                // call starve every other lane (the receptacle-side mirror of the
                // llm_bridge McpClient fix).
                const bool serialize = !concurrent_calls();
                std::unique_lock<std::mutex> lk(call_mu_, std::defer_lock);
                if (serialize)
                {
                    if (nowait)
                    {
                        // Background pollers (alerts evaluator) fast-fail when a
                        // user-driven RPC holds the lock so the eval cadence is not
                        // stretched out behind a 10-minute chat call.
                        if (!lk.try_lock())
                        {
                            McpResponse r;
                            r.status = McpStatus::Busy;
                            r.error_message = "mcp server busy with another in-flight call";
                            r.raw_json = make_jsonrpc_error(
                                extract_jsonrpc_id(request_json), -32099,
                                "mcp server busy");
                            return r;
                        }
                    }
                    else
                    {
                        lk.lock();
                    }
                }
                bool need_start = false;
                {
                    std::lock_guard<std::mutex> sk(state_mu_);
                    need_start = !started_ || !transport_live();
                }
                if (need_start)
                {
                    if (!serialize)
                    {
                        // Concurrent transport: take the lock just for the
                        // handshake. start_locked() re-checks started_ under
                        // state_mu_, so a second caller queued here returns
                        // immediately instead of re-running initialize.
                        if (nowait)
                        {
                            if (!lk.try_lock())
                            {
                                McpResponse r;
                                r.status = McpStatus::Busy;
                                r.error_message =
                                    "mcp server busy with another in-flight call";
                                r.raw_json = make_jsonrpc_error(
                                    extract_jsonrpc_id(request_json), -32099,
                                    "mcp server busy");
                                return r;
                            }
                        }
                        else
                        {
                            lk.lock();
                        }
                    }
                    std::string err;
                    if (!start_locked(&err))
                    {
                        McpResponse r;
                        r.status = McpStatus::SpawnFailed;
                        r.error_message = err;
                        r.raw_json = make_jsonrpc_error(extract_jsonrpc_id(request_json),
                                                        -32099,
                                                        "mcp server unavailable: " + err);
                        return r;
                    }
                    if (!serialize)
                        lk.unlock();
                }
                McpResponse r = exchange(upstream_request, upstream_id, timeout, cancel,
                                         max_response_bytes);

                // Streamable HTTP sessions can expire independently of the TCP
                // connection. Coordinate recovery through call_mu_: the first caller
                // that observes an expired generation refreshes the handshake and
                // tool cache; callers that raced on the same generation reuse the
                // replacement instead of minting more upstream sessions.
                if (r.status == McpStatus::StaleSession)
                {
                    const std::uint64_t observed_generation = r.transport_generation;
                    std::unique_lock<std::mutex> recovery_lk(call_mu_);
                    if (transport_generation() == observed_generation)
                    {
                        close_transport();
                        {
                            std::lock_guard<std::mutex> sk(state_mu_);
                            started_ = false;
                            tools_.clear();
                        }
                        std::string err;
                        if (!start_locked(&err))
                        {
                            r.status = McpStatus::SpawnFailed;
                            r.error_message = "session re-handshake failed: " + err;
                            r.raw_json = make_jsonrpc_error(
                                caller_id, -32099, "mcp server unavailable: " + err);
                            return r;
                        }
                    }
                    recovery_lk.unlock();
                    // Exactly one retry. A second stale response is surfaced to the
                    // caller; a later call may establish another session.
                    r = exchange(upstream_request, upstream_id, timeout, cancel,
                                 max_response_bytes);
                }
                if (!concurrent_calls() &&
                    (r.status == McpStatus::TransportErr ||
                     r.status == McpStatus::BadResponse))
                {
                    // Drop the server so the next call restarts it cleanly.
                    close_transport();
                    std::lock_guard<std::mutex> sk(state_mu_);
                    started_ = false;
                }
                if (!r.ok() && r.raw_json.empty())
                {
                    r.raw_json = make_jsonrpc_error(
                        upstream_id, -32099,
                        std::string("mcp transport ") + mcp_status_label(r.status) +
                            (r.error_message.empty() ? "" : ": " + r.error_message));
                }
                if (id_rewritten && !r.raw_json.empty())
                    r.raw_json = restore_jsonrpc_id(r.raw_json, caller_id);
                return r;
            }

        protected:
            // Transports that can safely run overlapping exchanges (HTTP: every
            // POST is its own libcurl handle, no shared connection state) return
            // true; call_raw() then only serialises the handshake. Stdio keeps the
            // default false.
            virtual bool concurrent_calls() const { return false; }

            // Stateful concurrent transports override this with the generation of
            // the session used by exchange(). It lets call_raw() collapse a race in
            // which several callers discover the same expired session.
            virtual std::uint64_t transport_generation() const { return 0; }
            virtual void after_start() {}

            // call_mu_ is held for all of these on the serialized (stdio) path.
            // Two exceptions: subclass `transport_live()` is called both with
            // call_mu_ held (start/shutdown path) and with state_mu_ held alone
            // (the fast accessor); and when `concurrent_calls()` is true,
            // exchange()/close_transport() run WITHOUT call_mu_ — a concurrent
            // subclass must make them independently thread-safe.
            virtual bool ensure_transport(std::string *err) = 0;
            virtual void close_transport() = 0;
            virtual bool transport_live() const = 0;
            virtual bool send_notification(const std::string &json_msg,
                                           std::string *err) = 0;
            virtual McpResponse exchange(
                const std::string &request_json,
                const std::string &expected_id,
                std::chrono::milliseconds timeout,
                const std::shared_ptr<std::atomic<bool>> &cancel,
                std::size_t max_response_bytes) = 0;

            McpServerConfig cfg_;
            // call_mu_ — serialises the in-flight RPC (start, exchange, shutdown)
            // for stdio, held for the full timeout of a single call. For concurrent
            // transports (HTTP) it guards only start/shutdown/handshake; exchanges
            // overlap freely.
            mutable std::mutex call_mu_;
            // state_mu_ — guards started_/tools_ for the const accessors so they
            // never block on an in-flight RPC.
            mutable std::mutex state_mu_;
            bool started_ = false;
            std::vector<ToolInfo> tools_;
            std::string server_name_;
            std::string server_version_;
            std::string server_instructions_;
            std::string protocol_version_{kMcpProtocolVersion};
            std::atomic<std::uint64_t> peer_request_counter_{0};

        private:
            // Caller must hold call_mu_. Mutates started_/tools_ under state_mu_ so
            // the const accessors see a consistent snapshot.
            bool start_locked(std::string *err)
            {
                {
                    std::lock_guard<std::mutex> sk(state_mu_);
                    if (started_ && transport_live())
                        return true;
                    started_ = false;
                }
                if (!ensure_transport(err))
                    return false;

                // 1. initialize
                json client_capabilities = json::object();
                if (cfg_.reverse_channel.enabled)
                    client_capabilities["sampling"] = json::object();
                json init = {
                    {"jsonrpc", "2.0"},
                    {"id", "recept-init"},
                    {"method", "initialize"},
                    {"params", {
                                   {"protocolVersion", kMcpProtocolVersion},
                                   {"capabilities", std::move(client_capabilities)},
                                   {"clientInfo", {{"name", kClientName}, {"version", kClientVersion}}},
                               }},
                };
                auto noop_cancel = std::shared_ptr<std::atomic<bool>>{};
                McpResponse r = exchange(compact(init), "\"recept-init\"",
                                         std::chrono::seconds(15), noop_cancel,
                                         kHandshakeMaxBytes);
                if (!r.ok())
                {
                    if (err)
                        *err = "initialize failed: " +
                               (r.error_message.empty()
                                    ? std::string(mcp_status_label(r.status))
                                    : r.error_message);
                    close_transport();
                    return false;
                }
                InitializeMetadata metadata;
                if (!parse_initialize_metadata(r.raw_json, &metadata))
                {
                    if (err)
                        *err = "initialize returned no result";
                    close_transport();
                    return false;
                }

                // 2. notifications/initialized (no response expected)
                json inited = {{"jsonrpc", "2.0"},
                               {"method", "notifications/initialized"}};
                std::string nerr;
                if (!send_notification(compact(inited), &nerr))
                {
                    if (err)
                        *err = "initialized notification failed: " + nerr;
                    close_transport();
                    return false;
                }

                // 3. tools/list (best-effort: a server with no tools still starts)
                json tl = {{"jsonrpc", "2.0"},
                           {"id", "recept-tools"},
                           {"method", "tools/list"}};
                McpResponse tr = exchange(compact(tl), "\"recept-tools\"",
                                          std::chrono::seconds(15), noop_cancel,
                                          kHandshakeMaxBytes);
                std::vector<ToolInfo> new_tools;
                if (tr.ok())
                    new_tools = parse_tools_list(tr.raw_json);

                {
                    std::lock_guard<std::mutex> sk(state_mu_);
                    if (tr.ok())
                        tools_ = std::move(new_tools);
                    server_name_ = metadata.server_name;
                    server_version_ = metadata.server_version;
                    server_instructions_ = metadata.instructions;
                    protocol_version_ = metadata.protocol_version;
                    started_ = true;
                }
                after_start();
                return true;
            }
        };

        // ---------------------------------------------------------------------------
        // McpStdioClient — child process, newline-delimited JSON-RPC over pipes.
        // ---------------------------------------------------------------------------
        class McpStdioClient final : public McpClientBase
        {
        public:
            explicit McpStdioClient(McpServerConfig cfg)
                : McpClientBase(std::move(cfg)) {}
            ~McpStdioClient() override { close_transport(); }

        protected:
            bool ensure_transport(std::string *err) override
            {
                if (child_.running())
                    return true;
                read_buf_.clear();
                // handler.json / config `command.env` overlays go to the child
                // only, so MCP children see FORECAST_BACKEND,
                // the replay switch, etc.
                return child_.start(cfg_.command, cfg_.env, err);
            }

            // Read by McpClientBase::started() while only holding state_mu_;
            // ChildProcess::is_open() is an atomic for that reason. Writes
            // happen under call_mu_ in close_transport/ensure_transport.
            // started() is best-effort: if it returns true and the transport
            // tears down a microsecond later, the next call_raw recovers
            // cleanly via the retry-on-TransportErr path.
            bool transport_live() const override { return child_.is_open(); }

            void close_transport() override
            {
                child_.stop();
                read_buf_.clear();
            }

            bool send_notification(const std::string &json_msg,
                                   std::string *err) override
            {
                auto noop_cancel = std::shared_ptr<std::atomic<bool>>{};
                McpStatus status = McpStatus::TransportErr;
                const auto timeout = std::chrono::seconds(15);
                const std::uint64_t deadline = now_ms() +
                                               static_cast<std::uint64_t>(std::chrono::duration_cast<
                                                                              std::chrono::milliseconds>(timeout)
                                                                              .count());
                return write_line(json_msg, deadline, true, noop_cancel,
                                  &status, err);
            }

            McpResponse exchange(
                const std::string &request_json,
                const std::string &expected_id,
                std::chrono::milliseconds timeout,
                const std::shared_ptr<std::atomic<bool>> &cancel,
                std::size_t max_response_bytes) override
            {
                McpResponse r;
                std::string werr;
                McpStatus write_status = McpStatus::TransportErr;
                const std::uint64_t deadline = now_ms() + static_cast<std::uint64_t>(
                                                              timeout.count() > 0 ? timeout.count()
                                                                                  : 0);
                const bool has_deadline = timeout.count() > 0;
                if (!write_line(request_json, deadline, has_deadline, cancel,
                                &write_status, &werr))
                {
                    r.status = write_status;
                    r.error_message = werr;
                    return r;
                }

                json want = json::parse(expected_id, nullptr, false);

                for (;;)
                {
                    // Drain any complete lines already buffered.
                    std::string line;
                    while (pop_line(line))
                    {
                        json msg = json::parse(line, nullptr, false);
                        if (msg.is_discarded() || !msg.is_object())
                            continue;
                        if (!msg.contains("id"))
                            continue; // notification/request: skip
                        if (msg["id"] == want)
                        {
                            r.status = McpStatus::Ok;
                            r.raw_json = line;
                            return r;
                        }
                        // Different id — likely a stale/interleaved response; skip.
                    }

                    if (cancel && cancel->load())
                    {
                        r.status = McpStatus::Cancelled;
                        return r;
                    }
                    const std::uint64_t t = now_ms();
                    if (has_deadline && t >= deadline)
                    {
                        r.status = McpStatus::Timeout;
                        return r;
                    }
                    int slice = 100;
                    if (has_deadline)
                    {
                        const std::uint64_t left = deadline - t;
                        if (left < static_cast<std::uint64_t>(slice))
                            slice = static_cast<int>(left);
                    }
                    if (slice <= 0)
                        slice = 1;

                    char buf[8192];
                    std::size_t n = 0;
                    std::string rerr;
                    switch (child_.read(buf, sizeof(buf), slice, &n, &rerr))
                    {
                    case ChildProcess::Io::Ok:
                        if (response_would_exceed(read_buf_.size(), n,
                                                  max_response_bytes))
                        {
                            r.status = McpStatus::BadResponse;
                            r.error_message = "mcp response exceeds max_result_bytes";
                            return r;
                        }
                        read_buf_.append(buf, n);
                        break;
                    case ChildProcess::Io::Timeout:
                        break; // slice elapsed; re-check cancel and deadline
                    case ChildProcess::Io::Eof:
                        r.status = McpStatus::TransportErr;
                        r.error_message = rerr.empty() ? "mcp server closed stdout" : rerr;
                        return r;
                    case ChildProcess::Io::Error:
                        r.status = McpStatus::TransportErr;
                        r.error_message = rerr;
                        return r;
                    }
                }
            }

        private:
            bool write_line(const std::string &msg,
                            std::uint64_t deadline,
                            bool has_deadline,
                            const std::shared_ptr<std::atomic<bool>> &cancel,
                            McpStatus *status,
                            std::string *err)
            {
                if (!child_.is_open())
                {
                    if (err)
                        *err = "child stdin not open";
                    if (status)
                        *status = McpStatus::TransportErr;
                    return false;
                }
                std::string framed = msg;
                framed.push_back('\n');
                std::size_t off = 0;
                while (off < framed.size())
                {
                    if (cancel && cancel->load())
                    {
                        if (status)
                            *status = McpStatus::Cancelled;
                        if (err)
                            *err = "cancelled while writing request";
                        return false;
                    }
                    const std::uint64_t t = now_ms();
                    if (has_deadline && t >= deadline)
                    {
                        if (status)
                            *status = McpStatus::Timeout;
                        if (err)
                            *err = "timeout while writing request";
                        return false;
                    }
                    int slice = 100;
                    if (has_deadline)
                    {
                        const std::uint64_t left = deadline - t;
                        if (left < static_cast<std::uint64_t>(slice))
                            slice = static_cast<int>(left);
                    }
                    if (slice <= 0)
                        slice = 1;
                    std::size_t n = 0;
                    std::string werr;
                    const ChildProcess::Io io = child_.write(
                        framed.data() + off, framed.size() - off, slice, &n, &werr);
                    off += n;
                    if (io == ChildProcess::Io::Error || io == ChildProcess::Io::Eof)
                    {
                        if (status)
                            *status = McpStatus::TransportErr;
                        if (err)
                            *err = werr;
                        return false;
                    }
                }
                return true;
            }

            bool pop_line(std::string &out)
            {
                const auto nl = read_buf_.find('\n');
                if (nl == std::string::npos)
                    return false;
                out = read_buf_.substr(0, nl);
                // A server printing CRLF (a Windows text-mode stdout) still
                // frames one message per line.
                if (!out.empty() && out.back() == '\r')
                    out.pop_back();
                read_buf_.erase(0, nl + 1);
                return true;
            }

            ChildProcess child_;   // only touched under call_mu_, except is_open()
            std::string read_buf_; // only touched under call_mu_
        };

        // ---------------------------------------------------------------------------
        // McpHttpClient — Streamable HTTP (POST JSON-RPC, parse JSON or SSE body).
        // ---------------------------------------------------------------------------
        struct CurlCancelCtx
        {
            const std::shared_ptr<std::atomic<bool>> *cancel = nullptr;
        };

        struct CurlWriteCtx
        {
            std::string *body = nullptr;
            std::size_t max_response_bytes = 0;
            bool too_large = false;
        };

        struct CurlHeaderCtx
        {
            std::string session_id;
        };

        int curl_xferinfo(void *p, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
        {
            auto *ctx = static_cast<CurlCancelCtx *>(p);
            if (ctx && ctx->cancel && *ctx->cancel && (*ctx->cancel)->load())
                return 1; // non-zero aborts the transfer
            return 0;
        }

        std::size_t curl_write(char *ptr, std::size_t size, std::size_t nmemb,
                               void *userdata)
        {
            auto *ctx = static_cast<CurlWriteCtx *>(userdata);
            const std::size_t n = size * nmemb;
            if (!ctx || !ctx->body)
                return 0;
            if (response_would_exceed(ctx->body->size(), n, ctx->max_response_bytes))
            {
                ctx->too_large = true;
                return 0;
            }
            ctx->body->append(ptr, n);
            return n;
        }

        std::size_t curl_header(char *ptr, std::size_t size, std::size_t nmemb,
                                void *userdata)
        {
            auto *ctx = static_cast<CurlHeaderCtx *>(userdata);
            const std::size_t n = size * nmemb;
            if (!ctx || n == 0)
                return n;

            std::string line(ptr, n);
            const auto colon = line.find(':');
            if (colon == std::string::npos)
                return n;
            std::string name = line.substr(0, colon);
            std::transform(name.begin(), name.end(), name.begin(),
                           [](unsigned char c)
                           {
                               return static_cast<char>(std::tolower(c));
                           });
            if (name != "mcp-session-id")
                return n;

            std::string value = line.substr(colon + 1);
            const auto first = value.find_first_not_of(" \t");
            const auto last = value.find_last_not_of(" \t\r\n");
            if (first != std::string::npos && last != std::string::npos)
                ctx->session_id = value.substr(first, last - first + 1);
            return n;
        }

        bool stale_session_response(long http_status, const std::string &body)
        {
            if (http_status == 404)
                return true;
            if (http_status != 400)
                return false;
            std::string lower = body;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c)
                           {
                               return static_cast<char>(std::tolower(c));
                           });
            return lower.find("missing session") != std::string::npos ||
                   lower.find("invalid session") != std::string::npos ||
                   lower.find("unknown session") != std::string::npos ||
                   lower.find("expired session") != std::string::npos;
        }

        class McpHttpClient final : public McpClientBase
        {
        public:
            McpHttpClient(McpServerConfig cfg,
                          std::shared_ptr<ReverseChannelHub> reverse_hub)
                : McpClientBase(std::move(cfg)),
                  reverse_hub_(std::move(reverse_hub))
            {
                ensure_curl_global();
            }
            ~McpHttpClient() override { close_transport(); }

        protected:
            // Every exchange is an independent one-shot curl handle with no shared
            // per-connection state, so overlapping calls are safe — opt in to the
            // base class's concurrent path (call_mu_ guards only the handshake).
            bool concurrent_calls() const override { return true; }

            void enable_reverse_channel() override
            {
                start_reverse_listener();
            }

            std::uint64_t transport_generation() const override
            {
                std::lock_guard<std::mutex> lk(session_mu_);
                return session_generation_;
            }

            // HTTP is connectionless from our side; "transport" is always available.
            bool ensure_transport(std::string *) override { return true; }
            bool transport_live() const override { return true; }
            void close_transport() override
            {
                stop_reverse_listener();
                SessionSnapshot old;
                {
                    std::lock_guard<std::mutex> lk(session_mu_);
                    old.session_id = std::move(session_id_);
                    old.protocol_version = protocol_version_;
                    old.generation = session_generation_;
                    ++session_generation_;
                }
                if (!old.session_id.empty())
                    delete_session(old);
            }

            void after_start() override
            {
                start_reverse_listener();
            }

            bool send_notification(const std::string &json_msg,
                                   std::string *err) override
            {
                std::string body;
                long http = 0;
                const auto noop = std::shared_ptr<std::atomic<bool>>{};
                bool too_large = false;
                std::string response_session_id;
                std::uint64_t request_generation = 0;
                const CURLcode rc = post(json_msg, std::chrono::seconds(15), noop,
                                         kHandshakeMaxBytes, body, http, err,
                                         too_large, response_session_id,
                                         request_generation);
                if (rc != CURLE_OK)
                    return false;
                if (http < 200 || http >= 300)
                {
                    if (err)
                        *err = "http status " + std::to_string(http);
                    return false;
                }
                return true;
            }

            McpResponse exchange(
                const std::string &request_json,
                const std::string &expected_id,
                std::chrono::milliseconds timeout,
                const std::shared_ptr<std::atomic<bool>> &cancel,
                std::size_t max_response_bytes) override
            {
                McpResponse r;
                std::string body;
                long http = 0;
                std::string err;
                bool too_large = false;
                std::string response_session_id;
                std::uint64_t request_generation = 0;
                const CURLcode rc = post(request_json, timeout, cancel,
                                         max_response_bytes, body, http, &err,
                                         too_large, response_session_id,
                                         request_generation);
                r.transport_generation = request_generation;
                if (too_large)
                {
                    r.status = McpStatus::BadResponse;
                    r.error_message = "mcp response exceeds max_result_bytes";
                    return r;
                }
                if (rc == CURLE_ABORTED_BY_CALLBACK)
                {
                    r.status = McpStatus::Cancelled;
                    return r;
                }
                if (rc == CURLE_OPERATION_TIMEDOUT)
                {
                    r.status = McpStatus::Timeout;
                    return r;
                }
                if (rc != CURLE_OK)
                {
                    r.status = McpStatus::TransportErr;
                    r.error_message = err.empty() ? curl_easy_strerror(rc) : err;
                    return r;
                }
                if (stale_session_response(http, body))
                {
                    r.status = McpStatus::StaleSession;
                    r.error_message = "streamable HTTP session is stale";
                    return r;
                }
                if (http < 200 || http >= 300)
                {
                    r.status = McpStatus::TransportErr;
                    r.error_message = "http status " + std::to_string(http);
                    return r;
                }
                const std::string jsonrpc = agent::plugin::util::extract_jsonrpc_body(body);
                json parsed = json::parse(jsonrpc, nullptr, false);
                if (parsed.is_discarded() || !parsed.is_object())
                {
                    r.status = McpStatus::BadResponse;
                    r.error_message = "server returned non-JSON-RPC body";
                    return r;
                }
                json want = json::parse(expected_id, nullptr, false);
                if (!parsed.contains("id") || parsed["id"] != want)
                {
                    r.status = McpStatus::BadResponse;
                    r.error_message = "server returned mismatched JSON-RPC id";
                    return r;
                }
                if (jsonrpc_method(request_json) == "initialize")
                {
                    std::string negotiated = kMcpProtocolVersion;
                    if (parsed.contains("result") && parsed["result"].is_object() &&
                        parsed["result"].contains("protocolVersion") &&
                        parsed["result"]["protocolVersion"].is_string())
                    {
                        negotiated =
                            parsed["result"]["protocolVersion"].get<std::string>();
                    }
                    std::lock_guard<std::mutex> lk(session_mu_);
                    session_id_ = std::move(response_session_id);
                    protocol_version_ = std::move(negotiated);
                    ++session_generation_;
                }
                r.status = McpStatus::Ok;
                r.raw_json = jsonrpc;
                return r;
            }

        private:
            struct SessionSnapshot
            {
                std::string session_id;
                std::string protocol_version;
                std::uint64_t generation = 0;
            };

            struct ReverseTask
            {
                std::string event;
                std::shared_ptr<std::atomic<bool>> cancel;
            };

            SessionSnapshot session_snapshot() const
            {
                std::lock_guard<std::mutex> lk(session_mu_);
                return {session_id_, protocol_version_, session_generation_};
            }

            CURLcode post(const std::string &payload,
                          std::chrono::milliseconds timeout,
                          const std::shared_ptr<std::atomic<bool>> &cancel,
                          std::size_t max_response_bytes,
                          std::string &body_out,
                          long &http_status,
                          std::string *err,
                          bool &too_large,
                          std::string &response_session_id,
                          std::uint64_t &request_generation)
            {
                CURL *curl = curl_easy_init();
                if (!curl)
                {
                    if (err)
                        *err = "curl_easy_init failed";
                    return CURLE_FAILED_INIT;
                }
                struct curl_slist *headers = nullptr;
                headers = curl_slist_append(headers, "Content-Type: application/json");
                headers = curl_slist_append(
                    headers, "Accept: application/json, text/event-stream");
                const bool is_initialize = jsonrpc_method(payload) == "initialize";
                const SessionSnapshot session = session_snapshot();
                request_generation = session.generation;
                if (!is_initialize && !session.session_id.empty())
                {
                    headers = curl_slist_append(
                        headers, ("Mcp-Session-Id: " + session.session_id).c_str());
                }
                if (!is_initialize && !session.protocol_version.empty())
                {
                    headers = curl_slist_append(
                        headers,
                        ("MCP-Protocol-Version: " + session.protocol_version).c_str());
                }

                CurlCancelCtx ctx;
                ctx.cancel = &cancel;
                CurlWriteCtx write_ctx;
                write_ctx.body = &body_out;
                write_ctx.max_response_bytes = max_response_bytes;
                CurlHeaderCtx header_ctx;

                curl_easy_setopt(curl, CURLOPT_URL, cfg_.url.c_str());
                curl_easy_setopt(curl, CURLOPT_POST, 1L);
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
                curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE,
                                 static_cast<long>(payload.size()));
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &write_ctx);
                curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, curl_header);
                curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header_ctx);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_xferinfo);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
                if (timeout.count() > 0)
                    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS,
                                     static_cast<long>(timeout.count()));
                // http/https only — never let a config typo reach file:// etc.
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                                 CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

                const CURLcode rc = curl_easy_perform(curl);
                too_large = write_ctx.too_large;
                if (too_large && err)
                {
                    *err = "mcp response exceeds max_result_bytes";
                }
                else if (rc == CURLE_OK)
                    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
                else if (err)
                    *err = curl_easy_strerror(rc);
                response_session_id = std::move(header_ctx.session_id);

                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
                return rc;
            }

            void delete_session(const SessionSnapshot &session) noexcept
            {
                CURL *curl = curl_easy_init();
                if (!curl)
                    return;
                struct curl_slist *headers = nullptr;
                headers = curl_slist_append(
                    headers, ("Mcp-Session-Id: " + session.session_id).c_str());
                if (!session.protocol_version.empty())
                {
                    headers = curl_slist_append(
                        headers,
                        ("MCP-Protocol-Version: " + session.protocol_version).c_str());
                }
                std::string ignored;
                CurlWriteCtx write_ctx;
                write_ctx.body = &ignored;
                curl_easy_setopt(curl, CURLOPT_URL, cfg_.url.c_str());
                curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &write_ctx);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2000L);
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                                 CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
                (void)curl_easy_perform(curl);
                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
            }

            void start_reverse_listener()
            {
                std::lock_guard<std::mutex> lifecycle_lock(reverse_lifecycle_mu_);
                if (!cfg_.reverse_channel.enabled || !reverse_hub_ ||
                    !reverse_hub_->ready())
                {
                    return;
                }
                bool expected = false;
                if (!reverse_running_.compare_exchange_strong(expected, true))
                    return;

                auto cancel = std::make_shared<std::atomic<bool>>(false);
                {
                    std::lock_guard<std::mutex> lock(reverse_dispatch_mu_);
                    reverse_cancel_ = cancel;
                    reverse_dispatch_accepting_ = true;
                    reverse_tasks_.clear();
                }
                reverse_workers_.reserve(kReverseWorkerCount);
                for (std::size_t i = 0; i < kReverseWorkerCount; ++i)
                {
                    reverse_workers_.emplace_back(
                        [this]
                        { reverse_worker_loop(); });
                }
                reverse_thread_ =
                    std::thread([this, cancel]
                                { reverse_loop(cancel); });
            }

            void stop_reverse_listener()
            {
                std::lock_guard<std::mutex> lifecycle_lock(reverse_lifecycle_mu_);
                if (!reverse_running_.exchange(false))
                    return;
                std::shared_ptr<std::atomic<bool>> cancel;
                {
                    std::lock_guard<std::mutex> lock(reverse_dispatch_mu_);
                    cancel = reverse_cancel_;
                    reverse_dispatch_accepting_ = false;
                }
                if (reverse_hub_)
                {
                    reverse_hub_->cancel_pending(
                        cancel, "reverse MCP session closing");
                }
                else if (cancel)
                {
                    cancel->store(true, std::memory_order_release);
                }
                reverse_cv_.notify_all();
                reverse_dispatch_cv_.notify_all();
                reverse_space_cv_.notify_all();
                if (reverse_thread_.joinable())
                    reverse_thread_.join();
                for (auto &worker : reverse_workers_)
                {
                    if (worker.joinable())
                        worker.join();
                }
                reverse_workers_.clear();
                {
                    std::lock_guard<std::mutex> lock(reverse_dispatch_mu_);
                    reverse_tasks_.clear();
                    reverse_cancel_.reset();
                }
            }

            void wait_reverse(std::chrono::milliseconds duration)
            {
                std::unique_lock<std::mutex> lock(reverse_wait_mu_);
                reverse_cv_.wait_for(
                    lock, duration,
                    [this]
                    { return !reverse_running_.load(); });
            }

            bool enqueue_reverse_event(
                std::string event,
                const std::shared_ptr<std::atomic<bool>> &cancel)
            {
                std::unique_lock<std::mutex> lock(reverse_dispatch_mu_);
                reverse_space_cv_.wait(lock, [&]
                                       { return !reverse_dispatch_accepting_ ||
                                                (cancel && cancel->load(std::memory_order_acquire)) ||
                                                reverse_tasks_.size() < kReverseQueueCapacity; });
                if (!reverse_dispatch_accepting_ ||
                    (cancel && cancel->load(std::memory_order_acquire)))
                {
                    return false;
                }
                reverse_tasks_.push_back({std::move(event), cancel});
                lock.unlock();
                reverse_dispatch_cv_.notify_one();
                return true;
            }

            void reverse_worker_loop()
            {
                for (;;)
                {
                    ReverseTask task;
                    {
                        std::unique_lock<std::mutex> lock(reverse_dispatch_mu_);
                        reverse_dispatch_cv_.wait(lock, [&]
                                                  { return !reverse_tasks_.empty() ||
                                                           !reverse_dispatch_accepting_; });
                        if (reverse_tasks_.empty())
                            return;
                        task = std::move(reverse_tasks_.front());
                        reverse_tasks_.pop_front();
                    }
                    reverse_space_cv_.notify_one();
                    handle_reverse_event(task.event, task.cancel);
                }
            }

            void handle_reverse_event(
                const std::string &event,
                const std::shared_ptr<std::atomic<bool>> &cancel)
            {
                const json request =
                    json::parse(event, nullptr, /*allow_exceptions=*/false);
                if (request.is_discarded() || !request.is_object() ||
                    !request.contains("id") || !request.contains("method") ||
                    !request["method"].is_string())
                {
                    return;
                }
                const std::string response =
                    reverse_hub_->forward(cfg_, event, cancel);

                std::string body;
                long http = 0;
                std::string error;
                bool too_large = false;
                std::string response_session_id;
                std::uint64_t request_generation = 0;
                const auto no_cancel = std::shared_ptr<std::atomic<bool>>{};
                const auto response_timeout =
                    cancel && cancel->load(std::memory_order_acquire)
                        ? std::chrono::seconds(2)
                        : std::chrono::seconds(15);
                const CURLcode rc = post(
                    response, response_timeout, no_cancel,
                    kHandshakeMaxBytes, body, http, &error, too_large,
                    response_session_id, request_generation);
                if (rc != CURLE_OK || http < 200 || http >= 300)
                {
                    std::cerr << "[receptacle/reverse] response POST failed: "
                              << (error.empty()
                                      ? "http status " + std::to_string(http)
                                      : error)
                              << "\n";
                }
            }

            bool open_reverse_stream(
                const SessionSnapshot &session,
                const std::shared_ptr<std::atomic<bool>> &cancel)
            {
                if (session.session_id.empty())
                    return false;
                CURL *curl = curl_easy_init();
                if (!curl)
                    return false;
                struct curl_slist *headers = nullptr;
                headers = curl_slist_append(headers, "Accept: text/event-stream");
                headers = curl_slist_append(
                    headers,
                    ("Mcp-Session-Id: " + session.session_id).c_str());
                if (!session.protocol_version.empty())
                {
                    headers = curl_slist_append(
                        headers,
                        ("MCP-Protocol-Version: " +
                         session.protocol_version)
                            .c_str());
                }

                std::string sse_buffer;
                struct WriteContext
                {
                    McpHttpClient *self;
                    std::string *buffer;
                    std::shared_ptr<std::atomic<bool>> cancel;
                } write_context{this, &sse_buffer, cancel};
                auto write_callback =
                    +[](char *data, std::size_t size, std::size_t count,
                        void *userdata) -> std::size_t
                {
                    auto *context =
                        static_cast<WriteContext *>(userdata);
                    const std::size_t bytes = size * count;
                    if (!context || !context->self ||
                        !context->buffer ||
                        !context->self->reverse_running_.load() ||
                        (context->cancel && context->cancel->load(
                                                std::memory_order_acquire)))
                    {
                        return 0;
                    }
                    auto events = agent::plugin::util::feed_sse(
                        context->buffer,
                        std::string_view(data, bytes));
                    for (auto &event : events)
                    {
                        if (!context->self->enqueue_reverse_event(
                                std::move(event), context->cancel))
                        {
                            return 0;
                        }
                    }
                    return bytes;
                };
                struct ProgressContext
                {
                    McpHttpClient *self;
                    std::uint64_t generation;
                    std::shared_ptr<std::atomic<bool>> cancel;
                } progress_context{this, session.generation, cancel};
                auto progress_callback =
                    +[](void *userdata, curl_off_t, curl_off_t, curl_off_t,
                        curl_off_t) -> int
                {
                    auto *context =
                        static_cast<ProgressContext *>(userdata);
                    if (!context || !context->self ||
                        !context->self->reverse_running_.load() ||
                        (context->cancel && context->cancel->load(
                                                std::memory_order_acquire)))
                    {
                        return 1;
                    }
                    return context->self->transport_generation() ==
                                   context->generation
                               ? 0
                               : 1;
                };

                curl_easy_setopt(curl, CURLOPT_URL, cfg_.url.c_str());
                curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
                curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
                curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
                curl_easy_setopt(curl, CURLOPT_WRITEDATA, &write_context);
                curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION,
                                 progress_callback);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA,
                                 &progress_context);
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
                curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
                curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
                curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 300L);
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
                curl_easy_setopt(curl, CURLOPT_PROTOCOLS,
                                 CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif
                const CURLcode rc = curl_easy_perform(curl);
                curl_slist_free_all(headers);
                curl_easy_cleanup(curl);
                return rc == CURLE_OK;
            }

            void reverse_loop(
                const std::shared_ptr<std::atomic<bool>> &cancel)
            {
                while (reverse_running_.load() &&
                       !cancel->load(std::memory_order_acquire))
                {
                    const SessionSnapshot session = session_snapshot();
                    if (session.session_id.empty())
                    {
                        wait_reverse(std::chrono::seconds(1));
                        continue;
                    }
                    (void)open_reverse_stream(session, cancel);
                    if (!reverse_running_.load())
                        break;
                    if (transport_generation() != session.generation)
                        continue;
                    wait_reverse(std::chrono::seconds(1));
                }
            }

            mutable std::mutex session_mu_;
            std::string session_id_;
            std::string protocol_version_{kMcpProtocolVersion};
            std::uint64_t session_generation_ = 0;
            std::shared_ptr<ReverseChannelHub> reverse_hub_;
            static constexpr std::size_t kReverseWorkerCount = 4;
            static constexpr std::size_t kReverseQueueCapacity = 4;
            std::mutex reverse_lifecycle_mu_;
            std::atomic<bool> reverse_running_{false};
            std::thread reverse_thread_;
            std::mutex reverse_wait_mu_;
            std::condition_variable reverse_cv_;
            std::mutex reverse_dispatch_mu_;
            std::condition_variable reverse_dispatch_cv_;
            std::condition_variable reverse_space_cv_;
            std::deque<ReverseTask> reverse_tasks_;
            std::vector<std::thread> reverse_workers_;
            std::shared_ptr<std::atomic<bool>> reverse_cancel_;
            bool reverse_dispatch_accepting_ = false;
        };

    } // namespace

    std::unique_ptr<McpClient> make_mcp_client(
        const McpServerConfig &cfg,
        std::shared_ptr<ReverseChannelHub> reverse_hub)
    {
        if (cfg.transport == "stdio")
            return std::make_unique<McpStdioClient>(cfg);
        if (cfg.transport == "http")
            return std::make_unique<McpHttpClient>(
                cfg, std::move(reverse_hub));
        return nullptr;
    }
} // namespace y_agent_receptacle
