// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// agent_tool — the smallest contract a SkillAgent tool implements.
//
// Shape is deliberately MCP-compatible: every tool advertises a name,
// a one-line description, and a JSON Schema for its arguments. When
// the agent skill later grows an MCP client (stdio or HTTP+SSE), each
// remote tool will be wrapped behind a thin McpTool adapter without
// the agent loop itself changing.
//
// What a tool guarantees:
//   * invoke() does not throw — every failure is reported as
//     ToolResult{ok=false, error_message=...}. The agent skill puts
//     the error into the next role="tool" message and lets the model
//     decide whether to retry or to apologise to the user.
//   * invoke() may take seconds (HTTP fetches). The agent skill
//     dispatches each call from the per-session lane thread, so a slow
//     tool blocks only that one conversation.
//   * invoke() is reentrant — multiple sessions may call the same
//     AgentTool instance concurrently. Tools backed by network handles
//     (UrlFetcher, etc.) must therefore be internally thread-safe.
//
// Tools live inside the bridge process (not the daemon). main.cpp owns
// the shared_ptrs and outlives every SkillAgent that holds copies.
#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    class UrlFetcher;        // for WebFetchTool
    class WebSearchProvider; // for WebSearchTool

    // Outcome of a single tool invocation. The agent skill copies `content`
    // (or `error_message`) into the next role="tool" message verbatim, so
    // keep both human-readable but compact — a 200 KB blob blows the
    // model's context window for no benefit.
    struct ToolResult
    {
        bool ok = false;
        std::string content;       // shown to the model on success
        std::string error_message; // shown to the model on failure

        // Optional out-of-band image attachment. A tool that renders a chart
        // (e.g. a `net_chart` tool) sets these so the skill can ride
        // the PNG back to the phone on its ReplyText.image_b64 WITHOUT feeding
        // the ~100 KB base64 blob to the model (which would blow the context
        // window). `content` for such a tool stays a compact textual caption.
        // Empty `image_b64` means "no attachment" — the common case.
        std::string image_b64;  // base64-encoded PNG (no data: prefix)
        std::string image_type; // e.g. "png"; "" defaults to png downstream
    };

    class AgentTool
    {
    public:
        virtual ~AgentTool() = default;

        // Wire name. Must match the function name the model emits in
        // tool_calls[].function.name. Convention: snake_case ASCII.
        virtual std::string name() const = 0;

        // One-line capability description for the tools[] array sent to
        // the model. The model reads this to decide when to call you.
        // Keep it short and concrete — "Search the open web for a query
        // and return up to N results" beats "Performs web searches".
        virtual std::string description() const = 0;

        // JSON Schema (Draft-07-ish; OpenAI's subset) describing the
        // accepted arguments object. Wrapped under {"type":"object",
        // "properties":{...}, "required":[...]} by convention. Returned
        // as a raw JSON string so we don't parse-then-reserialise on every
        // request — LlmClient parses once and embeds.
        virtual std::string parameters_schema_json() const = 0;

        // Execute one call. `arguments_json` is the raw string the model
        // emitted in tool_calls[].function.arguments (canonically a JSON
        // object string; may be empty for nullary tools).
        virtual ToolResult invoke(const std::string &arguments_json) = 0;

        // Same call, with the originating Y session id supplied by the
        // SkillAgent lane. Most tools do not care, so the default preserves
        // the historic invoke() contract. Vault-backed tools use this to
        // route future asynchronous watch alerts back to the user session
        // that created the watch.
        virtual ToolResult invoke_for_session(const std::string &session_id,
                                              const std::string &arguments_json)
        {
            (void)session_id;
            return invoke(arguments_json);
        }

        // True for a tool that needs a matching user approval. The model
        // loop cannot dispatch it. The /approve handler invokes a recorded
        // watch directly after claiming its pending approval.
        virtual bool requires_user_approval() const { return false; }
    };

    // ----- WebSearchTool ------------------------------------------------
    //
    // Wraps a WebSearchProvider so the agent can issue keyword queries.
    // Arguments:
    //   { "query": "<text>", "max_results": <int, optional> }
    // Returns a numbered text list of {title, url, snippet} so the model
    // can decide which URL (if any) to fetch with web_fetch.
    class WebSearchTool final : public AgentTool
    {
    public:
        WebSearchTool(std::shared_ptr<WebSearchProvider> provider,
                      int default_max_results,
                      std::size_t max_chars_per_call);

        std::string name() const override { return "web_search"; }
        std::string description() const override
        {
            return "Search the open web for a text query. Use for current "
                   "events, prices, schedules, scores, or anything that "
                   "may have changed since your training cutoff.";
        }
        std::string parameters_schema_json() const override;
        ToolResult invoke(const std::string &arguments_json) override;

    private:
        std::shared_ptr<WebSearchProvider> provider_;
        int default_max_results_;
        std::size_t max_chars_per_call_;
    };

    // ----- CurrentTimeTool ----------------------------------------------
    //
    // Returns the current wall-clock time. Stateless, no network, no
    // arguments — the agent calls it whenever a question mentions
    // "today", "tomorrow", "next week", "this year", etc., so it can
    // anchor relative phrases to real dates before issuing a web_search.
    //
    // Output format (plain text, one fact per line — same shape rationale
    // as the other tools):
    //   Current time (UTC):   2026-05-25T14:32:18Z
    //   Current time (local): 2026-05-25 09:32:18 EDT
    //   Day of week:          Monday
    //   ISO week:             2026-W22
    //   Unix timestamp:       1779366738
    //
    // The `now()` source is injected (NowFn) so tests can pin the clock
    // without touching the system time. Production binds it to
    // std::chrono::system_clock::now.
    class CurrentTimeTool final : public AgentTool
    {
    public:
        using NowFn = std::function<std::chrono::system_clock::time_point()>;

        // nullptr now_fn → use std::chrono::system_clock::now (production).
        explicit CurrentTimeTool(NowFn now_fn = nullptr);

        std::string name() const override { return "current_time"; }
        std::string description() const override
        {
            return "Return the current wall-clock date and time (UTC and local). "
                   "Call before answering any question that mentions today, "
                   "tomorrow, yesterday, this week, last year, or any other "
                   "relative time reference.";
        }
        std::string parameters_schema_json() const override;
        ToolResult invoke(const std::string &arguments_json) override;

    private:
        NowFn now_fn_;
    };

    // ----- WebFetchTool -------------------------------------------------
    //
    // Downloads one HTTP(S) page through UrlFetcher (SSRF-guarded, HTML
    // stripped to text). Arguments:
    //   { "url": "https://..." }
    // Returns the page body (text), capped at max_chars_per_call.
    class WebFetchTool final : public AgentTool
    {
    public:
        WebFetchTool(std::shared_ptr<UrlFetcher> fetcher,
                     std::size_t max_chars_per_call);

        std::string name() const override { return "web_fetch"; }
        std::string description() const override
        {
            return "Download one web page (http or https) and return its "
                   "text contents. Use after web_search to read a specific "
                   "URL when the snippet is not enough.";
        }
        std::string parameters_schema_json() const override;
        ToolResult invoke(const std::string &arguments_json) override;

    private:
        std::shared_ptr<UrlFetcher> fetcher_;
        std::size_t max_chars_per_call_;
    };

} // namespace y_llm_bridge
