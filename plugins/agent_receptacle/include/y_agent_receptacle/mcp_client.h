// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpClient — the receptacle's side of the Model Context Protocol.
//
// The `mcp.call` capability handler is an MCP *client* to one or more local
// servers. Two standard MCP transports are supported:
//
//   * stdio — the server is spawned as a child process; JSON-RPC messages
//     are newline-delimited over the child's stdin/stdout (McpStdioClient).
//   * Streamable HTTP — JSON-RPC requests are POSTed to a localhost endpoint
//     and the (possibly SSE-wrapped) response body is parsed back out
//     (McpHttpClient).
//
// Both clients expose the SAME small surface:
//
//   start()      — connect/spawn, run the MCP `initialize` handshake, then
//                  cache `tools/list`. Idempotent; safe to call again to
//                  re-establish a dead server.
//   call_raw()   — forward a JSON-RPC request to the server and return its
//                  response. Caller-visible ids are preserved, while the
//                  client namespaces them on its shared upstream session so
//                  independent remote clients cannot collide.
//   tools()      — the cached ToolInfo list from the last successful
//                  tools/list (used by the /tools wrapper + allowlist UX).
//
// Threading: stdio serialises requests internally (one in-flight JSON-RPC
// exchange per client) — a single pipe pair plus a shared read buffer cannot
// interleave two exchanges. HTTP does NOT: each POST is an independent
// libcurl transfer, so call_raw() only serialises the initialize handshake
// and otherwise lets concurrent callers overlap — holding the lock across
// the transfer would let one slow/long-poll call starve every other lane
// (the receptacle-side mirror of the llm_bridge McpClient fix). A separate
// McpClient instance per server keeps servers independent either way.
//
// Cancellation: call_raw() polls the supplied cancel flag while waiting on
// the transport so the daemon's DeliverCancel aborts an in-flight tools/call.
#pragma once

#include "y_agent_receptacle/config.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace y_agent_receptacle
{
    class ReverseChannelHub;

    // One tool advertised by an upstream server (from tools/list).
    struct ToolInfo
    {
        std::string name;
        std::string description;
        std::string input_schema_json; // raw JSON schema string ("" if absent)
    };

    enum class McpStatus : std::uint8_t
    {
        Ok = 0,
        NotStarted = 1,   // server never came up / handshake failed
        SpawnFailed = 2,  // could not fork/exec or connect
        Timeout = 3,      // no response within the deadline
        Cancelled = 4,    // cancel flag tripped while waiting
        TransportErr = 5, // pipe/socket broke mid-exchange
        BadResponse = 6,  // server returned non-JSON / unparseable framing
        Busy = 7,         // nowait==true and another RPC is in flight
        StaleSession = 8, // Streamable HTTP session expired; retry handshake
    };

    const char *mcp_status_label(McpStatus s);

    // Outcome of a single JSON-RPC exchange. `transport_ok` means we got a
    // well-formed JSON-RPC envelope back (it may still carry a JSON-RPC
    // `error` member — that is the server's business, returned verbatim to the
    // peer). On any non-Ok status, `raw_json` holds a synthesised JSON-RPC
    // error object so callers always have something to forward.
    struct McpResponse
    {
        McpStatus status = McpStatus::NotStarted;
        std::string raw_json;      // the JSON-RPC response (verbatim or synth)
        std::string error_message; // human diagnostic for non-Ok statuses
        // Internal transport epoch used to coordinate Streamable HTTP session
        // refreshes. Other transports leave this at zero.
        std::uint64_t transport_generation = 0;
        bool ok() const { return status == McpStatus::Ok; }
    };

    class McpClient
    {
    public:
        virtual ~McpClient() = default;

        // Config-supplied label, unique within the manager.
        virtual const std::string &name() const = 0;
        virtual const std::string &transport() const = 0;

        // Bring the server up and run initialize + tools/list. Returns true on
        // success; on failure, *err (if non-null) explains why. Safe to call
        // repeatedly — a started client is a no-op; a dead one is restarted.
        virtual bool start(std::string *err = nullptr) = 0;

        // Tear the server down (kill child / drop connection). Idempotent.
        virtual void shutdown() = 0;

        // Whether the last start() succeeded and the server is believed live.
        virtual bool started() const = 0;

        // Forward a raw JSON-RPC request and return the raw response. The
        // request's own `id` is preserved to the caller; an internal transport id
        // prevents collisions between peers sharing this upstream MCP session.
        // `max_response_bytes` is enforced while reading from the transport; 0
        // means unlimited (callers should normally pass the configured cap).
        // When `nowait` is true and another RPC is already in flight on this
        // client, returns immediately with status==Busy instead of queueing
        // behind it. Background pollers (e.g. the alerts evaluator) pass true
        // so a long user-driven call cannot delay them; user-facing handlers
        // pass false (the default) and queue normally.
        virtual McpResponse call_raw(const std::string &request_json,
                                     std::chrono::milliseconds timeout,
                                     const std::shared_ptr<std::atomic<bool>> &cancel,
                                     std::size_t max_response_bytes,
                                     bool nowait = false) = 0;

        // Cached tool list from the last successful tools/list.
        virtual std::vector<ToolInfo> tools() const = 0;

        // Cached initialize metadata. These describe the upstream MCP server,
        // not the receptacle config entry, and remain stable for the lifetime of
        // the current successful handshake.
        virtual std::string server_name() const = 0;
        virtual std::string server_version() const = 0;
        virtual std::string server_instructions() const = 0;
        virtual std::string protocol_version() const = 0;

        // Starts the optional HTTP GET SSE listener after the plugin-side Y
        // transport has been wired. Non-HTTP clients are no-ops.
        virtual void enable_reverse_channel() {}
    };

    // Factory — builds the right client for a server config entry. Returns
    // nullptr only for an unknown transport (config validation already rejects
    // those, so this is defence-in-depth).
    std::unique_ptr<McpClient> make_mcp_client(
        const McpServerConfig &cfg,
        std::shared_ptr<ReverseChannelHub> reverse_hub = {});

    // ---------------------------------------------------------------------------
    // Helpers shared by handler + tests. Exposed so the handler can build the
    // passthrough errors and the wrappers can synthesise tools/call requests
    // without re-deriving the JSON-RPC framing.
    // ---------------------------------------------------------------------------

    // Build a JSON-RPC 2.0 error response object as a string. `id_json` is the
    // verbatim JSON of the request's id (e.g. "1", "\"abc\"", or "null").
    std::string make_jsonrpc_error(const std::string &id_json,
                                   int code,
                                   const std::string &message);

    // Extract the verbatim `id` token from a JSON-RPC request string. Returns
    // "null" when absent/notification. Best-effort; used only for error replies.
    std::string extract_jsonrpc_id(const std::string &request_json);

    // If `request_json` is a tools/call request, return the tool name; otherwise
    // std::nullopt. Used by the allowlist gate so denied tools never reach the
    // server.
    std::optional<std::string> tools_call_name(const std::string &request_json);

    // Returns the JSON-RPC `method` of a request, or "" if not present.
    std::string jsonrpc_method(const std::string &request_json);

} // namespace y_agent_receptacle
