// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpClient — the Analyst's built-in Model Context Protocol client.
//
// This is the bridge's LOCAL MCP transport: JSON-RPC 2.0 over a single
// Streamable-HTTP endpoint (POST <url>, e.g. http://127.0.0.1:8090/mcp),
// using the same libcurl stack the rest of the bridge already links
// (UrlFetcher / LlmClient share the global curl init). It is what a server
// configured with `transport: "http"` — an MCP server such as y-news running on the
// same host as the Analyst — connects through.
//
// It is also the BASE CLASS for the remote transport: YMcpClient (see
// y_mcp_client.h) overrides call_raw() to carry the same JSON-RPC over a
// paired Y session to an agent_receptacle on another machine
// (`transport: "y"`). Everything below the wire — the handshake sequence,
// tools/list caching, server metadata — is shared, which is why moving a
// server between local and remote is a config edit and nothing else.
//
// Surface (modelled on VaultClient's "call this, get the JSON-RPC result"):
//
//   start()      — POST `initialize`, then the `notifications/initialized`
//                  notification, then cache `tools/list`. Idempotent; safe to
//                  call again to re-handshake a server that restarted.
//   tools()      — the cached McpToolInfo list from the last tools/list. The
//                  bridge wraps each one in an McpTool (AgentTool adapter) and
//                  hands it to the /agent skill next to web_fetch.
//   call_tool()  — issue one `tools/call` and return the raw JSON-RPC response.
//
// Tool calls are request/response POSTs. If a server answers with a
// `text/event-stream` body anyway, the `data:` lines are concatenated back into
// the JSON-RPC object before parsing (mirrors the receptacle's McpHttpClient).
// Server-initiated requests (`sampling/createMessage`) arrive on a separate
// persistent GET SSE stream owned by McpSamplingReceiver — not by this class.
//
// Threading: call_tool()/call_raw() block the calling lane (AgentTool::invoke
// runs on the per-session worker lane). Calls from different sessions run
// CONCURRENTLY: each POST is an independent libcurl transfer, so call_raw()
// holds call_mu_ only to snapshot/update the shared session_id_ /
// protocol_version_ (and to bump the id counter), never across the blocking
// curl_easy_perform(). Serialising the network I/O would funnel every
// session's tool calls through one lock and let a single slow or long-polling
// call (e.g. net_wait_alert) starve every other session's Analyst turn — the
// client-side mirror of the server's own async request handling.
//
// The multi-step handshake (initialize → notifications/initialized → tools/list)
// is serialised behind handshake_mu_. Without it, two threads sharing one client
// (e.g. both hitting the call_tool re-handshake path after a server bounce)
// could interleave: one thread's session_id_ reset would land between the other
// thread's initialize and its follow-up requests, so those go out without an
// Mcp-Session-Id header and the server rejects them 400 "Missing session ID".
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace y_llm_bridge
{

    // One tool advertised by the server (from tools/list). `input_schema_json` is the
    // raw JSON-Schema string the server published under "inputSchema" — passed
    // through verbatim to the model so we never parse-then-reserialise.
    struct McpToolInfo
    {
        std::string name;
        std::string description;
        std::string input_schema_json; // "" if the server omitted inputSchema
    };

    // JSON token of a request's "id", or "null" when the body has none.
    std::string jsonrpc_request_id(const std::string &request_json);

    // JSON-RPC 2.0 error object. `id_json` is a JSON token (jsonrpc_request_id's
    // output), not a raw string.
    std::string synth_rpc_error(const std::string &id_json,
                                int code,
                                const std::string &message);

    class McpClient
    {
    public:
        struct Config
        {
            // Full Streamable-HTTP endpoint, e.g. "http://127.0.0.1:8090/mcp".
            std::string url;
            // Per-call deadline (also the handshake deadline floor). Seconds.
            int timeout_seconds = 30;
            // Hard cap on a single response body. net_chart returns a base64 PNG
            // (~110 KB) so the default is generous; oversize bodies fail the call
            // rather than balloon memory.
            std::size_t max_response_bytes = 8u * 1024u * 1024u;
            // Advertised in the MCP `initialize` clientInfo.
            std::string client_name = "y-llm-bridge";
            std::string client_version = "0.1.0";
            // When true, initialize advertises `capabilities.sampling = {}` so the
            // server (y-news) will send sampling/createMessage. Pair with
            // McpSamplingReceiver on the same session — advertising without a
            // receive loop leaves requests unanswered.
            bool sampling_enabled = false;
        };

        explicit McpClient(Config cfg);
        virtual ~McpClient();

        McpClient(const McpClient &) = delete;
        McpClient &operator=(const McpClient &) = delete;

        const std::string &url() const { return cfg_.url; }

        // Run (or re-run) the MCP handshake and refresh the cached tool list.
        // Returns true on success; on failure writes a human-readable reason to
        // *err (if non-null) and leaves any previously cached tools in place.
        virtual bool start(std::string *err = nullptr);

        // True once start() has succeeded at least once.
        virtual bool started() const;

        // Handshake lazily: a no-op when already started, otherwise one start()
        // attempt. Lets call_tool() connect on first use so it does NOT matter
        // whether the server or the bridge came up first. Returns started().
        bool ensure_started();

        // Cached tools from the last successful tools/list.
        virtual std::vector<McpToolInfo> tools() const;

        // Identity advertised by result.serverInfo during initialize. Empty until
        // the first successful handshake (or when the server omits the fields).
        virtual std::string server_name() const;
        virtual std::string server_version() const;

        // result.instructions from initialize — the server's own usage guidance
        // ("how to drive my tools"). The skill manager adopts it as the discovered
        // skill's system prompt unless the operator set an explicit
        // skills.<name>.system_prompt. Empty when the server omits it.
        virtual std::string server_instructions() const;

        // Send the MCP ping request over the current Streamable-HTTP session.
        // This deliberately does not re-handshake: callers use failure as a
        // heartbeat signal and decide when to transition/reconnect.
        virtual bool ping(std::string *err = nullptr);

        // Issue a single `tools/list` over the CURRENT session and return the freshly
        // advertised tools in *out, WITHOUT re-initializing (no new session, no touch
        // to the cached tools_/instructions/name). A cheap change-detection probe:
        // the skill manager polls it to notice a server that grew/dropped tools
        // under a live session (e.g. an optional module toggled on) and only then
        // pays for a full re-handshake. Returns false (leaving *out untouched) on a
        // transport failure or a stale session — never re-handshakes on its own.
        virtual bool list_tools_probe(std::vector<McpToolInfo> *out,
                                      std::string *err = nullptr);

        // Outcome of one tools/call (or raw RPC). `ok` is WIRE-level: the server
        // returned a parseable JSON-RPC response object (it may still carry a
        // JSON-RPC `error` member, or a result with isError=true — those are the
        // server's business and surface in `response_json`). On a transport/
        // timeout/parse failure `ok` is false and `error` carries a short tag:
        //
        //   "not_configured"  — empty url
        //   "transport"       — curl/socket failure
        //   "timeout"         — no response within the deadline
        //   "http_error"      — server returned HTTP >= 400
        //   "bad_response"    — non-JSON-RPC body / id mismatch / oversize
        //
        // `response_json` is the raw JSON-RPC body (verbatim on success; a
        // synthesised JSON-RPC error object on failure so callers always have
        // something to forward).
        struct CallResult
        {
            bool ok = false;
            std::string response_json;
            std::string error;
        };

        // Issue one `tools/call` for `tool_name` with `arguments_json` (the raw
        // JSON object string the model emitted; passed through verbatim, or
        // treated as "{}" when empty/blank). A zero `timeout` means no deadline.
        CallResult call_tool(const std::string &tool_name,
                             const std::string &arguments_json,
                             std::chrono::milliseconds timeout);

        // Forward a fully-formed JSON-RPC request string and return the raw
        // response. Used by call_tool() and the handshake; exposed for tests.
        virtual CallResult call_raw(const std::string &request_json,
                                    std::chrono::milliseconds timeout);

        // Snapshot of the Streamable-HTTP session headers established by
        // initialize. Empty strings until the first successful handshake. Used by
        // McpSamplingReceiver to open the GET SSE stream on the same session the
        // server captured via tool calls.
        struct SessionHeaders
        {
            std::string session_id;
            std::string protocol_version;
            // Changes whenever a handshake invalidates or replaces the session.
            // Long-lived receivers use this to abandon stale GET streams.
            std::uint64_t generation = 0;
        };
        SessionHeaders session_headers() const;

        // POST a JSON-RPC *response* to a server-initiated request, on the exact
        // session that delivered it. Unlike call_raw this never adopts response
        // headers into the client's current session. A lone response body gets
        // HTTP 202 from the Python MCP SDK.
        CallResult post_body_for_session(const std::string &body,
                                         std::chrono::milliseconds timeout,
                                         const SessionHeaders &session);

        const Config &config() const { return cfg_; }

    private:
        // Mint a fresh monotonically-increasing JSON-RPC id (string form).
        std::string next_id();

        // Run the initialize/initialized/tools-list handshake. Caller MUST hold
        // handshake_mu_ (start()/ensure_started() acquire it), which is what keeps a
        // second concurrent handshake from clearing session_id_ mid-sequence.
        bool start_locked(std::string *err);
        CallResult call_raw_impl(const std::string &request_json,
                                 std::chrono::milliseconds timeout,
                                 const SessionHeaders *fixed_session);

        Config cfg_;
        mutable std::mutex mu_; // guards started_/tools_/server info
        bool started_ = false;
        std::vector<McpToolInfo> tools_;
        std::string server_name_;
        std::string server_version_;
        std::string server_instructions_;
        mutable std::mutex handshake_mu_; // serialises the multi-step handshake
        mutable std::mutex call_mu_;      // serialises one in-flight RPC
        std::uint64_t id_counter_ = 0;
        // Streamable-HTTP session state, established by `initialize`. The stateful
        // MCP server (Python `mcp` SDK default) returns an `Mcp-Session-Id`
        // response header on initialize and REQUIRES it echoed on every later
        // request; newer servers also require the negotiated `MCP-Protocol-Version`
        // header. Both are written during start() and read on subsequent calls, all
        // under call_mu_ (including the reset at the top of a handshake, so the clear
        // can't tear against a concurrent reader on another lane).
        std::string session_id_;
        std::string protocol_version_;
        std::uint64_t session_generation_ = 0;
    };

} // namespace y_llm_bridge
