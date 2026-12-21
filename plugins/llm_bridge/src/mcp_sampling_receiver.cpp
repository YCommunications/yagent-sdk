// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpSamplingReceiver — see include/y_llm_bridge/mcp_sampling_receiver.h.
#include "y_llm_bridge/mcp_sampling_receiver.h"
#include "y_llm_bridge/log_line.h"

#include "agent/plugin_util.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        std::once_flag g_curl_once;
        void ensure_curl_global()
        {
            std::call_once(g_curl_once, []
                           { curl_global_init(CURL_GLOBAL_DEFAULT); });
        }

    } // namespace

    McpSamplingReceiver::McpSamplingReceiver(std::shared_ptr<McpClient> mcp,
                                             std::shared_ptr<LlmClient> llm,
                                             Config cfg)
        : mcp_(std::move(mcp)),
          llm_(std::move(llm)),
          cfg_(std::move(cfg))
    {
        if (cfg_.max_per_minute < 1)
            cfg_.max_per_minute = 1;
        if (cfg_.max_tokens < 16)
            cfg_.max_tokens = 16;
        if (cfg_.reconnect_backoff_seconds < 1)
            cfg_.reconnect_backoff_seconds = 1;
        if (cfg_.prime_timeout_seconds < 1)
            cfg_.prime_timeout_seconds = 1;
        SamplingCore::Config core_config;
        core_config.max_per_minute = cfg_.max_per_minute;
        core_config.max_queue_wait =
            std::chrono::seconds(std::max(0, cfg_.max_queue_wait_seconds));
        core_config.max_tokens = cfg_.max_tokens;
        core_config.model_name = cfg_.model_name;
        core_config.event_name = cfg_.event_name;
        core_ = std::make_shared<SamplingCore>(
            llm_, std::move(core_config));
    }

    McpSamplingReceiver::~McpSamplingReceiver() { stop(); }

    bool McpSamplingReceiver::start()
    {
        if (!mcp_ || !llm_)
            return false;
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true))
            return false;
        worker_ = std::thread([this]
                              { loop(); });
        return true;
    }

    void McpSamplingReceiver::stop()
    {
        running_.store(false);
        wake_cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }

    void McpSamplingReceiver::wait_or_stop(std::chrono::seconds backoff)
    {
        std::unique_lock<std::mutex> lk(wake_mu_);
        wake_cv_.wait_for(lk, backoff, [this]
                          { return !running_.load(); });
    }

    void McpSamplingReceiver::post_json(
        const json &body, const McpClient::SessionHeaders &session)
    {
        if (!mcp_)
            return;
        // Short timeout — this is a tiny JSON-RPC response, not a tool call.
        auto cr = mcp_->post_body_for_session(
            body.dump(), std::chrono::seconds(15), session);
        if (!cr.ok)
        {
            LogLine() << "[mcp_sampling] POST response failed: " << cr.error
                      << "\n";
        }
    }

    void McpSamplingReceiver::handle_jsonrpc(
        const std::string &payload,
        const McpClient::SessionHeaders &session)
    {
        if (!core_)
            return;
        const std::string server =
            !cfg_.event_name.empty()
                ? cfg_.event_name
                : (mcp_ ? mcp_->server_name() : std::string{});
        const std::string response =
            core_->handle(payload, server);
        const json parsed =
            json::parse(response, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_discarded() && parsed.is_object())
            post_json(parsed, session);
    }

    bool McpSamplingReceiver::open_get_stream()
    {
        if (!mcp_ || !mcp_->started())
            return false;
        ensure_curl_global();

        const auto hdrs = mcp_->session_headers();
        if (hdrs.session_id.empty())
        {
            LogLine() << "[mcp_sampling] no Mcp-Session-Id yet; cannot open GET\n";
            return false;
        }

        CURL *curl = curl_easy_init();
        if (!curl)
            return false;

        struct curl_slist *headers = nullptr;
        headers = curl_slist_append(headers, "Accept: text/event-stream");
        headers = curl_slist_append(
            headers, ("Mcp-Session-Id: " + hdrs.session_id).c_str());
        if (!hdrs.protocol_version.empty())
        {
            headers = curl_slist_append(
                headers,
                ("MCP-Protocol-Version: " + hdrs.protocol_version).c_str());
        }

        // The server registers the standalone stream before it starts the SSE
        // response, so a 200 status line means "registered" — which is exactly
        // what has to be true before anyone is invited to send us a request.
        auto on_header = +[](char *ptr, std::size_t size, std::size_t nmemb,
                             void *userdata) -> std::size_t
        {
            auto *self = static_cast<McpSamplingReceiver *>(userdata);
            const std::size_t n = size * nmemb;
            const std::string_view line(ptr, n);
            if (self && line.rfind("HTTP/", 0) == 0 &&
                line.find(" 200") != std::string_view::npos)
            {
                self->mark_stream_open(true);
            }
            return n;
        };

        std::string buffer;
        struct DispatchCtx
        {
            McpSamplingReceiver *self = nullptr;
            std::string *buffer = nullptr;
            McpClient::SessionHeaders session;
        } dispatch_ctx{this, &buffer, hdrs};

        // curl_easy_setopt is variadic, so it provides no target type that would
        // trigger a non-capturing lambda's implicit conversion to a function
        // pointer.  Force that conversion here; passing the closure object itself
        // leaves libcurl with a stack address and crashes when the callback fires.
        auto write_dispatch = +[](char *ptr, std::size_t size, std::size_t nmemb,
                                  void *userdata) -> std::size_t
        {
            auto *ctx = static_cast<DispatchCtx *>(userdata);
            const std::size_t n = size * nmemb;
            if (!ctx || !ctx->self || !ctx->buffer)
                return 0;
            if (!ctx->self->running_.load())
                return 0; // abort → stop() unblocks
            auto events = agent::plugin::util::feed_sse(
                ctx->buffer, std::string_view(ptr, n));
            for (const auto &ev : events)
                ctx->self->handle_jsonrpc(ev, ctx->session);
            return n;
        };
        struct ProgressCtx
        {
            McpSamplingReceiver *self = nullptr;
            std::uint64_t generation = 0;
        } progress_ctx{this, hdrs.generation};
        auto progress = +[](void *clientp, curl_off_t, curl_off_t, curl_off_t,
                            curl_off_t) -> int
        {
            auto *ctx = static_cast<ProgressCtx *>(clientp);
            if (!ctx || !ctx->self || !ctx->self->running_.load())
                return 1;
            return ctx->self->mcp_->session_headers().generation == ctx->generation
                       ? 0
                       : 1;
        };

        curl_easy_setopt(curl, CURLOPT_URL, mcp_->config().url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
        curl_easy_setopt(curl, CURLOPT_HEADERDATA, this);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_dispatch);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &dispatch_ctx);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress_ctx);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
        // Long-lived stream; stop() clears running_ so write/progress abort.
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 0L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 300L);
#if defined(LIBCURL_VERSION_NUM) && LIBCURL_VERSION_NUM >= 0x075500
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "http,https");
#else
        curl_easy_setopt(curl, CURLOPT_PROTOCOLS, CURLPROTO_HTTP | CURLPROTO_HTTPS);
#endif

        LogLine() << "[mcp_sampling] GET SSE open url=" << mcp_->config().url
                  << " session=" << hdrs.session_id.substr(0, 8) << "...\n";

        const auto opened_at = std::chrono::steady_clock::now();
        const CURLcode rc = curl_easy_perform(curl);
        last_stream_seconds_ = static_cast<long>(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::steady_clock::now() - opened_at)
                .count());

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        const bool was_open = stream_open_.load();
        mark_stream_open(false);

        if (running_.load())
        {
            LogLine() << "[mcp_sampling] GET SSE closed after "
                      << last_stream_seconds_ << "s: "
                      << curl_easy_strerror(rc) << "\n";
        }
        return was_open;
    }

    void McpSamplingReceiver::mark_stream_open(bool open)
    {
        {
            std::lock_guard<std::mutex> lk(stream_mu_);
            stream_open_.store(open);
            if (open)
                stream_open_generation_.fetch_add(1);
        }
        stream_cv_.notify_all();
    }

    void McpSamplingReceiver::prime_session()
    {
        if (!mcp_ || cfg_.prime_tool.empty() || !stream_open_.load())
            return;
        const auto result = mcp_->call_tool(
            cfg_.prime_tool, "{}",
            std::chrono::seconds(cfg_.prime_timeout_seconds));
        const json response = json::parse(
            result.response_json, nullptr, /*allow_exceptions=*/false);
        if (!result.ok || response.is_discarded() || !response.is_object() ||
            response.contains("error"))
        {
            LogLine() << "[mcp_sampling] session prime failed: tool="
                      << cfg_.prime_tool << " error=" << result.error << "\n";
        }
    }

    void McpSamplingReceiver::loop()
    {
        while (running_.load())
        {
            if (!mcp_->started())
            {
                std::string err;
                if (!mcp_->start(&err))
                {
                    LogLine() << "[mcp_sampling] handshake failed: " << err
                              << "\n";
                    wait_or_stop(
                        std::chrono::seconds(cfg_.reconnect_backoff_seconds));
                    continue;
                }
            }
            const auto generation = mcp_->session_headers().generation;
            const auto open_generation = stream_open_generation_.load();
            bool was_open = false;
            std::atomic<bool> stream_done{false};
            std::thread stream([this, &was_open, &stream_done]
                               {
                                   was_open = open_get_stream();
                                   {
                                       // Publish stream_done UNDER stream_mu_.
                                       // The loop below tests it inside a
                                       // condition_variable predicate and its
                                       // wait is untimed, so an unlocked store
                                       // + notify could land between that test
                                       // and the block and be lost — leaving
                                       // the loop parked forever with nothing
                                       // able to wake it (stop() notifies only
                                       // wake_cv_, and mark_stream_open has
                                       // already fired by the time we get
                                       // here). That hung the sampling thread
                                       // and then hung stop()/the destructor on
                                       // worker_.join(). Taking the lock makes
                                       // the store impossible to miss: a waiter
                                       // mid-predicate still holds stream_mu_,
                                       // so we block until it is genuinely
                                       // waiting. Same discipline as
                                       // NetAlertPump::stop's analysis_cv_.
                                       std::lock_guard<std::mutex> lk(stream_mu_);
                                       stream_done.store(true);
                                   }
                                   stream_cv_.notify_all();
                               });
            {
                std::unique_lock<std::mutex> lk(stream_mu_);
                stream_cv_.wait(lk, [this, open_generation, &stream_done]
                                {
                                    return !running_.load() || stream_done.load() ||
                                           stream_open_generation_.load() >
                                               open_generation;
                                });
            }
            if (running_.load() && stream_open_.load() &&
                stream_open_generation_.load() > open_generation)
                prime_session();
            stream.join();
            if (!running_.load())
                break;
            if (mcp_->session_headers().generation != generation)
                continue;
            // A stream that WAS established and then closed is the idle
            // teardown (CURLOPT_LOW_SPEED_TIME) or a dropped connection, not a
            // broken server. Every second spent backing off is a second in which
            // a sampling request addressed to this stream is dropped on the
            // floor and costs the peer its whole deadline — so reconnect at
            // once. The backoff still applies when the GET itself failed, and
            // the `>= 5s` guard keeps an accept-then-close server from spinning.
            if (was_open && last_stream_seconds_ >= 5)
                continue;
            wait_or_stop(std::chrono::seconds(cfg_.reconnect_backoff_seconds));
        }
    }

} // namespace y_llm_bridge
