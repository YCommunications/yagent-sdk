// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// llm_client — synchronous HTTP client for an LLM server that speaks the
// OpenAI-compatible REST dialect (/v1/chat/completions).
//
// Contract:
//   * One ChatCompletionRequest → one ChatCompletionResult.
//   * Non-streaming on the wire (`"stream": false`). The server emits a
//     single JSON object containing `choices[0].message.content`; the
//     client returns that content verbatim. Token-level streaming is a
//     future-step concern (the plugin protocol's collect-then-reply
//     contract means we never need it).
//   * Errors are bucketed (Status enum) so SkillChat can map them to
//     user-friendly text without parsing strings.
//   * Thread-safe: every call() pins its own CURL easy handle; the
//     class itself stores only the immutable Config plus a FIFO
//     admission gate sized to cfg.max_in_flight.
//   * Concurrent calls beyond max_in_flight block at the gate in
//     arrival order; the (max_in_flight + 1)th caller resumes only
//     after a previous call returns. Prevents the bridge from
//     overrunning the server's parallel slot scheduler.
//
// Implementation:
//   libcurl-easy (CURL*). We use a per-call handle rather than a
//   global multi handle because synchronous skills don't need
//   pipelining and per-call handles keep the lifetime story trivial
//   for cancellation (close the easy handle → CURL aborts the
//   in-flight transfer). libcurl_global_init() is called at first
//   use, guarded by std::once_flag.
#pragma once

#include "y_llm_bridge/config.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <shared_mutex>
#include <string>
#include <vector>

namespace y_llm_bridge
{
    // Per-thread cancellation token used by LlmClient::chat_completion to
    // abort curl_easy_perform when the daemon sends DeliverCancel.
    // PluginClient sets this just before calling Skill::handle on a session
    // lane and clears it on return. nullptr means "not running inside a
    // cancellable dispatch" — the curl xferinfo callback is a no-op then.
    //
    // The atomic itself is owned by the SessionLane; the bridge guarantees
    // the pointer outlives any chat_completion that reads it (chat_completion
    // returns before the lane thread clears the thread_local).
    extern thread_local std::atomic<bool> *g_dispatch_cancel_token;

    // One tool call emitted by the model in a single chat turn. Mirrors the
    // OpenAI `tool_calls[i]` shape exactly: every call has a server-assigned
    // id (which we echo back in the matching role="tool" reply), a function
    // name, and a JSON-encoded arguments string. Used only by SkillAgent —
    // /chat, /summarize, /translate, /code-review do not request tools and
    // will never see a non-empty ToolCall list.
    struct ToolCall
    {
        std::string id;             // server-assigned, echo in tool reply
        std::string name;           // function name
        std::string arguments_json; // raw JSON object string (may be empty)
    };

    // One conversation turn shipped to the model. The `role`/`content` pair
    // is the only required shape for the classic skills; the trailing
    // optional fields exist so the agent skill can speak the OpenAI
    // function-calling dialect without forcing the four other skills to
    // touch them.
    struct ChatMessage
    {
        std::string role;    // "system" | "user" | "assistant" | "tool"
        std::string content; // user-visible text; may be empty when assistant only emitted tool_calls

        // role="tool" only: the call this message is replying to + the
        // function name (the latter is required by some server builds
        // even though the spec marks it optional).
        std::string tool_call_id;
        std::string name;

        // role="assistant" only: when echoing a prior assistant turn back to
        // the model on the next iteration of the agent loop, carry the same
        // tool_calls the model emitted. Required so the model can match each
        // role="tool" reply to its originating call.
        std::vector<ToolCall> tool_calls;
    };

    // Function-style tool advertised to the model. The JSON Schema for
    // parameters is passed through verbatim — callers (agent_tool.h) build
    // it once at startup and we just forward it.
    struct ToolDef
    {
        std::string name;
        std::string description;
        std::string parameters_schema_json; // a JSON object string (NOT wrapped)
    };

    struct ChatCompletionRequest
    {
        std::vector<ChatMessage> messages;
        std::string model; // empty → use Config.default_model
        int max_tokens = kDefaultResponseMaxTokens;
        double temperature = 0.7;
        // Hard cap on the entire HTTP transfer. The Config carries a
        // per-class default; per-request override is for tests that need to
        // collapse the timeout to milliseconds.
        std::chrono::seconds timeout = std::chrono::seconds(0);

        // OpenAI-compatible tool advertisement. Empty = classic chat, no
        // tools, no tool_choice key emitted in the request. Non-empty =
        // bridge sends `"tools": [...]` and (optionally) tool_choice.
        std::vector<ToolDef> tools;

        // "" (omit), "auto", "none", "required", or a raw JSON object
        // string ({"type":"function","function":{"name":"..."}}). Empty
        // means "let the server decide", which is the same as "auto" in
        // OpenAI's dialect; we emit nothing in that case to keep the body
        // minimal for tests that snapshot it.
        std::string tool_choice;

        // Optional reasoning_effort hint for "thinking" models (gpt-oss,
        // DeepSeek-R1, QwQ, …). Conventional values: "low" | "medium" |
        // "high" | "minimal". Empty = omit the field entirely (server uses
        // its own default). Setting "low" / "minimal" clamps the analysis
        // turn so the model spends fewer tokens reasoning before answering
        // or calling a tool — the practical fix for reasoning stalls that
        // surface as `empty content + no tool calls`.
        std::string reasoning_effort;

        // Run this generation EXCLUSIVELY: wait for every other in-flight
        // generation to finish, then block any new one from starting until
        // this call returns. Ordinary calls run concurrently (up to
        // max_in_flight); an exclusive call is serialised against all of
        // them. Used by the proactive alert pump so a narration can never be
        // interrupted mid-stream by a user message landing on a chat skill
        // (which manifests as a half-written, malformed alert). Off by
        // default — interactive skills stay concurrent.
        bool exclusive = false;
    };

    // Outcome categories. Skills check `status` first, then either consume
    // `content` (Ok / Truncated) or render `error_message` to the peer.
    enum class ChatCompletionStatus : std::uint8_t
    {
        Ok = 0,                // model produced content, stopped naturally
        Truncated = 1,         // model hit max_tokens; content present
        ServerUnreachable = 2, // connection refused / ENOTCONN / no route /
                               // server 503 with "loading model"
        Timeout = 3,           // libcurl reported CURLE_OPERATION_TIMEDOUT
        HttpError = 4,         // 4xx/5xx — see http_status + error_message
        MalformedResponse = 5, // 2xx with body the client couldn't parse
        ServerBusy = 6,        // server 503 with "no slot available" /
                               // "slots are busy" / "task queue is full" —
                               // distinct from Unreachable so skills can offer
                               // a "try again shortly" hint rather than
                               // claiming the server is down.
        Internal = 99,         // bug — should not happen in production
    };

    struct ChatCompletionResult
    {
        ChatCompletionStatus status = ChatCompletionStatus::Internal;
        int http_status = 0;       // populated for HttpError
        std::string content;       // assistant message body
        std::string model_used;    // echoed from server
        std::string finish_reason; // "stop" | "length" | "tool_calls" | ...
        std::string error_message; // human-readable diagnostic

        // Populated when the model invoked one or more tools. Empty for
        // classic chat replies. Two sources are merged:
        //   1. choices[0].message.tool_calls — the official OpenAI surface,
        //      preferred when present.
        //   2. <tool_call>{"name":...,"arguments":...}</tool_call> blocks
        //      embedded in content text — a fallback for server builds
        //      whose chat-template renderer drops the structured field.
        // When fallback parsing fires, `content` is rewritten with the
        // tool_call blocks stripped out so SkillAgent can use it directly.
        std::vector<ToolCall> tool_calls;

        // gpt-oss / DeepSeek-R1 style "thinking" channel. A server that
        // splits out reasoning (DeepSeek-style) puts the analysis /
        // chain-of-thought turn into a separate field instead of inlining
        // it into `content`. Pulled here so SkillAgent can fall back on it
        // when a model spent all its tokens reasoning and never emitted a
        // final-channel content turn — better to show the reasoning to the
        // user than to return "(no response)".
        //
        // Field names checked, in priority order: "reasoning_content",
        // "reasoning", "thinking".
        std::string reasoning_content;

        // Token accounting from the server's `usage` block, when present
        // (most servers emit it). 0 when the server omits usage. Surfaced so
        // the bridge can log a generate_end EVT marker for the dashboard.
        //
        // prompt_tokens is the FULL prompt the model was fed — system prompt,
        // tool schemas and the whole conversation, so it dwarfs the completion
        // on an agent turn and is the number that actually drives context
        // pressure. It is not the same as a server's own prompt-eval token
        // count in its log, which may count only the *uncached* part of the
        // prompt; take the usage figure whenever it is there.
        int prompt_tokens = 0;
        int completion_tokens = 0;
    };

    class LlmClient
    {
    public:
        explicit LlmClient(LlmServerConfig cfg);
        virtual ~LlmClient();

        LlmClient(const LlmClient &) = delete;
        LlmClient &operator=(const LlmClient &) = delete;

        // POST /v1/chat/completions. Always returns a populated result;
        // never throws. Skills should branch on result.status.
        //
        // Virtual so tests can subclass with a canned-response mock without
        // having to stand up a live HTTP server for every assertion. The
        // class is otherwise final-shaped (no other virtuals) — this is the
        // single seam.
        //
        // Throttling: blocks FIFO on an internal admission gate so that no
        // more than cfg_.max_in_flight (clamped to >= 1) calls are inside
        // curl_easy_perform at once. Mock subclasses that don't call the
        // base implementation bypass this gate.
        virtual ChatCompletionResult chat_completion(const ChatCompletionRequest &req);

        const LlmServerConfig &config() const { return cfg_; }

    protected:
        // Exposed for tests that want to set cfg_ directly (e.g. swap
        // base_url to a fixture server's URL).
        LlmServerConfig cfg_;

    private:
        // FIFO admission gate sized at construction from cfg_.max_in_flight.
        // Opaque to keep <condition_variable>/<deque> out of this header.
        struct Throttle;
        std::unique_ptr<Throttle> throttle_;

        // Concurrency/exclusivity layer over the throttle: ordinary
        // generations take a shared lock (so up to max_in_flight still run
        // together), an `exclusive` generation takes the unique lock and is
        // thus serialised against every other generation. See
        // ChatCompletionRequest::exclusive.
        std::shared_mutex gen_mu_;
    };
} // namespace y_llm_bridge
