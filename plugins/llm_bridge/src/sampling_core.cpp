// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_llm_bridge/sampling_core.h"
#include "y_llm_bridge/log_line.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <thread>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        std::string content_text(const json &content)
        {
            if (content.is_string())
                return content.get<std::string>();
            if (content.is_object() && content.contains("text") &&
                content["text"].is_string())
            {
                return content["text"].get<std::string>();
            }
            if (!content.is_array())
                return {};
            std::string output;
            for (const auto &part : content)
            {
                if (part.is_string())
                {
                    output += part.get<std::string>();
                }
                else if (part.is_object() && part.contains("text") &&
                         part["text"].is_string())
                {
                    output += part["text"].get<std::string>();
                }
            }
            return output;
        }

        // handle() runs inside libcurl's write callback (McpSamplingReceiver),
        // where an exception would unwind through C frames — so never throw on
        // invalid UTF-8 in an error message or a completion.
        std::string dump_replacing(const json &value)
        {
            return value.dump(-1, ' ', false, json::error_handler_t::replace);
        }

        std::string error_response(const json &id, int code,
                                   const std::string &message)
        {
            return dump_replacing(
                json{{"jsonrpc", "2.0"},
                     {"id", id},
                     {"error", {{"code", code}, {"message", message}}}});
        }

    } // namespace

    SamplingCore::SamplingCore(std::shared_ptr<LlmClient> llm,
                               Config config)
        : llm_(std::move(llm)), config_(std::move(config))
    {
        config_.max_per_minute = std::max(1, config_.max_per_minute);
        config_.max_queue_wait = std::max(std::chrono::milliseconds(0),
                                          config_.max_queue_wait);
        config_.rate_window = std::max(std::chrono::milliseconds(1),
                                       config_.rate_window);
        config_.max_tokens = std::clamp(config_.max_tokens, 16, 4096);
    }

    bool SamplingCore::map_params(const json &params, int max_tokens_cap,
                                  ChatCompletionRequest *out,
                                  std::string *error)
    {
        if (!out)
        {
            if (error)
                *error = "null out";
            return false;
        }
        if (!params.is_object())
        {
            if (error)
                *error = "params must be an object";
            return false;
        }
        out->messages.clear();
        out->exclusive = true;
        out->reasoning_effort = "low";
        out->temperature = 0.2;

        std::string system;
        if (params.contains("systemPrompt") &&
            params["systemPrompt"].is_string())
        {
            system = params["systemPrompt"].get<std::string>();
        }
        else if (params.contains("system_prompt") &&
                 params["system_prompt"].is_string())
        {
            system = params["system_prompt"].get<std::string>();
        }
        if (!system.empty())
        {
            ChatMessage message;
            message.role = "system";
            message.content = std::move(system);
            out->messages.push_back(std::move(message));
        }

        if (!params.contains("messages") || !params["messages"].is_array() ||
            params["messages"].empty())
        {
            if (error)
                *error = "params.messages missing or empty";
            return false;
        }
        for (const auto &value : params["messages"])
        {
            if (!value.is_object())
                continue;
            ChatMessage message;
            message.role =
                value.contains("role") && value["role"].is_string()
                    ? value["role"].get<std::string>()
                    : "user";
            if (value.contains("content"))
                message.content = content_text(value["content"]);
            if (message.content.empty() && message.role != "assistant")
                continue;
            out->messages.push_back(std::move(message));
        }
        const bool has_non_system = std::any_of(
            out->messages.begin(), out->messages.end(),
            [](const ChatMessage &message)
            {
                return message.role != "system";
            });
        if (!has_non_system)
        {
            if (error)
                *error = "no user/assistant messages after parse";
            return false;
        }

        int max_tokens = max_tokens_cap;
        if (params.contains("maxTokens") &&
            params["maxTokens"].is_number_integer())
        {
            max_tokens = params["maxTokens"].get<int>();
        }
        else if (params.contains("max_tokens") &&
                 params["max_tokens"].is_number_integer())
        {
            max_tokens = params["max_tokens"].get<int>();
        }
        out->max_tokens = std::clamp(max_tokens, 1, max_tokens_cap);
        if (params.contains("temperature") &&
            params["temperature"].is_number())
        {
            out->temperature = params["temperature"].get<double>();
        }
        return true;
    }

    bool SamplingCore::allow_request()
    {
        // Over the limit a request queues for the next free slot instead of
        // being refused outright — a burst of summaries after an outage is
        // exactly when refusing costs the most, since every refusal puts the
        // server into its own back-off. The wait is bounded, and computed
        // rather than polled: when the oldest call in the window will not age
        // out within max_queue_wait, the request is refused at once.
        const auto deadline = std::chrono::steady_clock::now() + config_.max_queue_wait;
        std::unique_lock<std::mutex> lock(rate_mu_);
        for (;;)
        {
            const auto now = std::chrono::steady_clock::now();
            while (!recent_.empty() &&
                   now - recent_.front() >= config_.rate_window)
            {
                recent_.pop_front();
            }
            if (static_cast<int>(recent_.size()) < config_.max_per_minute)
            {
                recent_.push_back(now);
                return true;
            }
            const auto free_at = recent_.front() + config_.rate_window;
            if (free_at > deadline)
                return false;
            lock.unlock();
            std::this_thread::sleep_until(free_at);
            lock.lock();
        }
    }

    std::string SamplingCore::handle(
        const std::string &request_json,
        const std::string &server_name)
    {
        const json request =
            json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (request.is_discarded() || !request.is_object())
            return error_response(nullptr, -32700, "invalid JSON-RPC request");
        const json id = request.value("id", json(nullptr));
        if (!request.contains("method") || !request["method"].is_string())
            return error_response(id, -32600, "JSON-RPC method is missing");
        const std::string method = request["method"].get<std::string>();
        if (method == "ping")
        {
            return json{{"jsonrpc", "2.0"},
                        {"id", id},
                        {"result", json::object()}}
                .dump();
        }
        if (method != "sampling/createMessage")
        {
            return error_response(
                id, -32601, "method not supported: " + method);
        }
        if (!llm_)
            return error_response(id, -32000,
                                  "no language model client configured");
        if (!allow_request())
            return error_response(id, -32000, "sampling rate limited");

        const json params =
            request.contains("params") && request["params"].is_object()
                ? request["params"]
                : json::object();
        ChatCompletionRequest completion_request;
        std::string mapping_error;
        if (!map_params(params, config_.max_tokens, &completion_request,
                        &mapping_error))
        {
            return error_response(
                id, -32602,
                mapping_error.empty() ? "invalid sampling params"
                                      : mapping_error);
        }

        const std::string event_name =
            !server_name.empty() ? server_name
                                 : (!config_.event_name.empty() ? config_.event_name : "mcp");
        LogLine() << "[bridge] EVT sample_start server=" << event_name
                  << " max_tokens=" << completion_request.max_tokens << "\n";
        const auto started = std::chrono::steady_clock::now();
        const ChatCompletionResult completion =
            llm_->chat_completion(completion_request);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started)
                .count();
        LogLine() << "[bridge] EVT sample_end server=" << event_name
                  << " tokens=" << completion.completion_tokens
                  << " ms=" << elapsed << "\n";

        if (completion.status != ChatCompletionStatus::Ok &&
            completion.status != ChatCompletionStatus::Truncated)
        {
            // A 4xx refusal from the LLM server is about THIS request — most
            // often a prompt past the model's context — and the model itself
            // is fine: the same request fails the same way every time. Say so
            // with -32602 (invalid params), like map_params does, so y-news can
            // stop retrying it without backing off its whole channel. Anything
            // else (-32000) reads as an outage: retried, and it waits.
            const bool rejected =
                completion.status == ChatCompletionStatus::HttpError &&
                (completion.http_status == 400 ||
                 completion.http_status == 413 ||
                 completion.http_status == 422);
            return error_response(
                id, rejected ? -32602 : -32000,
                completion.error_message.empty()
                    ? "model completion failed"
                    : completion.error_message);
        }
        std::string model = completion.model_used;
        if (model.empty())
            model = config_.model_name;
        if (model.empty())
            model = "local";
        return dump_replacing(json{
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result",
             {{"role", "assistant"},
              {"content", {{"type", "text"}, {"text", completion.content}}},
              {"model", model},
              {"stopReason",
               completion.status == ChatCompletionStatus::Truncated
                   ? "maxTokens"
                   : "endTurn"}}},
        });
    }

} // namespace y_llm_bridge
