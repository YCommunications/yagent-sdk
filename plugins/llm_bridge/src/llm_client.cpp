// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// LlmClient — libcurl-easy POST to /v1/chat/completions.
//
// One transfer per call; no shared multi handle. The CURL easy handle
// is created inside chat_completion(), used, and destroyed before the
// function returns — which keeps cancellation simple (close → libcurl
// aborts) and avoids any shared mutable state across threads.
#include "y_llm_bridge/llm_client.h"

#include "y_llm_bridge/utf8.h"

#include <nlohmann/json.hpp>

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <utility>

namespace y_llm_bridge
{
    thread_local std::atomic<bool> *g_dispatch_cancel_token = nullptr;

    namespace
    {
        using json = nlohmann::json;

        // libcurl progress callback. Called periodically by libcurl from the
        // thread driving the easy handle — i.e. the lane thread for a synchronous
        // chat_completion call. Returns non-zero to abort the transfer with
        // CURLE_ABORTED_BY_CALLBACK; this surfaces as ChatCompletionStatus::Internal
        // from the caller's point of view, but the skill will see error_message
        // containing "aborted" so it can render an appropriate reply.
        int xferinfo_cancel_check(void * /*clientp*/,
                                  curl_off_t /*dltotal*/, curl_off_t /*dlnow*/,
                                  curl_off_t /*ultotal*/, curl_off_t /*ulnow*/)
        {
            auto *tok = g_dispatch_cancel_token;
            return (tok && tok->load(std::memory_order_relaxed)) ? 1 : 0;
        }

        // libcurl_global_init() must be called exactly once before any other
        // libcurl call from any thread. We can't rely on linker-time
        // initialisation (some libcurl builds skip it), so guard with once_flag.
        std::once_flag g_curl_init_once;

        void ensure_curl_init()
        {
            std::call_once(g_curl_init_once, []
                           { curl_global_init(CURL_GLOBAL_DEFAULT); });
        }

        // CURLOPT_WRITEFUNCTION callback — appends every received byte to the
        // std::string pointed to by `userdata`. Returns the number of bytes
        // consumed; returning anything else signals an error to libcurl.
        std::size_t write_to_string(char *ptr, std::size_t size, std::size_t nmemb,
                                    void *userdata)
        {
            const std::size_t total = size * nmemb;
            auto *body = static_cast<std::string *>(userdata);
            body->append(ptr, total);
            // Guard against pathological responses (e.g. a misconfigured proxy
            // streaming gigabytes). 16 MiB is well above any reasonable chat
            // completion (a 10 MiB reply already pushes the relay's ceiling).
            constexpr std::size_t kHardCap = 16u * 1024u * 1024u;
            if (body->size() > kHardCap)
                return 0; // signals error to libcurl
            return total;
        }

        // Serialise a single chat message into its OpenAI wire shape. Carries
        // role + content for everything; conditionally emits tool_call_id/name
        // (for role="tool" replies) and tool_calls[] (when echoing a prior
        // assistant turn that invoked tools).
        json message_to_json(const ChatMessage &m)
        {
            json out;
            out["role"] = m.role;
            // content is required for user/system/tool turns; for an assistant
            // turn that only emitted tool_calls, OpenAI accepts null. We send
            // an empty string instead because some servers' chat-template
            // renderers choke on null content.
            out["content"] = m.content;
            if (m.role == "tool")
            {
                // tool_call_id is required by the spec; name is required by a
                // handful of server builds. Emit both when present.
                if (!m.tool_call_id.empty())
                    out["tool_call_id"] = m.tool_call_id;
                if (!m.name.empty())
                    out["name"] = m.name;
            }
            if (!m.tool_calls.empty())
            {
                json arr = json::array();
                for (const auto &tc : m.tool_calls)
                {
                    // arguments is a JSON string in the OpenAI shape (NOT a
                    // parsed object). If the caller passed an empty string,
                    // emit "{}" to keep downstream parsers happy.
                    arr.push_back({
                        {"id", tc.id},
                        {"type", "function"},
                        {"function", {
                                         {"name", tc.name},
                                         {"arguments", tc.arguments_json.empty() ? std::string("{}") : tc.arguments_json},
                                     }},
                    });
                }
                out["tool_calls"] = std::move(arr);
            }
            return out;
        }

        // Build the JSON request body for /v1/chat/completions. We deliberately
        // emit only the keys the OpenAI dialect requires + the temperature /
        // max_tokens knobs (plus tools/tool_choice when the agent skill sets
        // them); gpt-oss-style servers tolerate extras but we keep the body
        // small.
        //
        // `default_reasoning_effort` is the server-wide fallback from
        // LlmServerConfig.reasoning_effort, applied only when the per-request
        // req.reasoning_effort is empty. Passing both empty omits the field
        // entirely (preserves backward-compatible body shape).
        std::string build_request_body(const ChatCompletionRequest &req,
                                       const std::string &model_name,
                                       const std::string &default_reasoning_effort = "")
        {
            json msgs = json::array();
            for (const auto &m : req.messages)
            {
                msgs.push_back(message_to_json(m));
            }
            json body = {
                {"model", model_name},
                {"messages", std::move(msgs)},
                {"stream", false},
                // Note: max_tokens and temperature are deliberately omitted from the request body
                // because many models do not support it. So, it is done for compatibility reasons.
                // {"max_tokens", req.max_tokens},
                // {"temperature", req.temperature},
            };

            // Reasoning-model knob. Per-request override wins; otherwise the
            // server-config default. Empty after both = omit (back-compat with
            // request body snapshots in tests).
            const std::string &effort = !req.reasoning_effort.empty()
                                            ? req.reasoning_effort
                                            : default_reasoning_effort;
            if (!effort.empty())
            {
                body["reasoning_effort"] = effort;
            }

            if (!req.tools.empty())
            {
                // OpenAI wraps each function tool as {"type":"function",
                // "function":{name, description, parameters}}. The parameters
                // field is the JSON Schema object — callers pass it as a raw
                // string so we don't pay a re-parse here, but we DO need to
                // parse it once so the body is well-formed JSON (rather than a
                // string containing JSON). Fall back to {} on parse failure so
                // a malformed tool descriptor doesn't poison the whole request.
                json tools_arr = json::array();
                for (const auto &t : req.tools)
                {
                    json params = json::object();
                    if (!t.parameters_schema_json.empty())
                    {
                        try
                        {
                            params = json::parse(t.parameters_schema_json);
                        }
                        catch (...)
                        {
                            params = json::object();
                        }
                    }
                    tools_arr.push_back({
                        {"type", "function"},
                        {"function", {
                                         {"name", t.name},
                                         {"description", t.description},
                                         {"parameters", std::move(params)},
                                     }},
                    });
                }
                body["tools"] = std::move(tools_arr);

                // tool_choice: pass through known string values verbatim;
                // try to parse anything else as a JSON object (the spec's
                // forced-function form).
                if (!req.tool_choice.empty())
                {
                    if (req.tool_choice == "auto" || req.tool_choice == "none" ||
                        req.tool_choice == "required")
                    {
                        body["tool_choice"] = req.tool_choice;
                    }
                    else
                    {
                        try
                        {
                            body["tool_choice"] = json::parse(req.tool_choice);
                        }
                        catch (...)
                        {
                            body["tool_choice"] = req.tool_choice;
                        }
                    }
                }
            }

            // Replace, never throw, on invalid UTF-8. The messages carry tool
            // results and fetched pages; one stray byte in them used to throw
            // type_error.316 here and fail the whole turn. The cut sites clamp
            // with utf8_clamp; this is the backstop for any that do not.
            return body.dump(-1, ' ', false, json::error_handler_t::replace);
        }

        // Pull the structured tool_calls field out of choices[0].message. Each
        // entry must have an id, a type=="function", and a function{name,
        // arguments}. Anything malformed is skipped silently — better to ship
        // the partial list than to error the whole turn.
        std::vector<ToolCall> parse_structured_tool_calls(const json &message)
        {
            std::vector<ToolCall> out;
            if (!message.is_object() || !message.contains("tool_calls") ||
                !message["tool_calls"].is_array())
            {
                return out;
            }
            for (const auto &tc : message["tool_calls"])
            {
                if (!tc.is_object())
                    continue;
                if (tc.contains("type") && tc["type"].is_string() &&
                    tc["type"].get<std::string>() != "function")
                {
                    continue;
                }
                if (!tc.contains("function") || !tc["function"].is_object())
                    continue;
                const auto &fn = tc["function"];
                if (!fn.contains("name") || !fn["name"].is_string())
                    continue;

                ToolCall call;
                // Many small/local OpenAI-compat servers omit tool_call id. Synthesize
                // one (same idea as the embedded <tool_call> recovery path) so we do
                // not silently drop the entire tool turn.
                if (tc.contains("id") && tc["id"].is_string() &&
                    !tc["id"].get<std::string>().empty())
                {
                    call.id = tc["id"].get<std::string>();
                }
                else
                {
                    call.id = "call_syn_" + std::to_string(out.size() + 1);
                }
                call.name = fn["name"].get<std::string>();

                // arguments is canonically a JSON-encoded *string*, but some
                // servers emit a parsed object. Handle both.
                if (fn.contains("arguments"))
                {
                    if (fn["arguments"].is_string())
                    {
                        call.arguments_json = fn["arguments"].get<std::string>();
                    }
                    else
                    {
                        call.arguments_json = fn["arguments"].dump();
                    }
                }
                else
                {
                    call.arguments_json = "{}";
                }
                out.push_back(std::move(call));
            }
            return out;
        }

        // Best-effort gpt-oss harmony recovery. When the server does not apply
        // the model's chat template, its raw harmony tokens (channel tags, message
        // delimiters) can leak into `content` verbatim. The visible final-
        // channel text is wrapped as:
        //   <|channel|>final<|message|>actual reply text<|return|>
        // or, less commonly:
        //   <|channel|>commentary<|message|>...<|end|>
        // We extract the last final-channel message (newest wins) and return
        // it; on no match, return the input unchanged. Pure transform — does
        // NOT mutate other channels' text in place, because the model may
        // have produced legitimate prose mixed with these tags and we'd rather
        // leave it slightly noisy than throw it away.
        std::string recover_harmony_final_channel(const std::string &in)
        {
            if (in.find("<|channel|>") == std::string::npos)
                return in;
            constexpr const char *kChan = "<|channel|>";
            constexpr const char *kMsg = "<|message|>";

            std::string best;
            std::size_t i = 0;
            while (true)
            {
                const std::size_t at = in.find(kChan, i);
                if (at == std::string::npos)
                    break;
                const std::size_t chan_start = at + std::strlen(kChan);
                const std::size_t msg_at = in.find(kMsg, chan_start);
                if (msg_at == std::string::npos)
                    break;

                // Extract the channel name (everything between <|channel|> and
                // <|message|>, trimmed). gpt-oss uses "final", "commentary",
                // "analysis"; we accept "final" only.
                std::string chan_name(in, chan_start, msg_at - chan_start);
                // Strip whitespace and any trailing constraint directive like
                // " to=tool_name<|constrain|>json".
                while (!chan_name.empty() &&
                       std::isspace(static_cast<unsigned char>(chan_name.front())))
                {
                    chan_name.erase(chan_name.begin());
                }
                const std::size_t space_at = chan_name.find_first_of(" \t<");
                if (space_at != std::string::npos)
                    chan_name.resize(space_at);

                const std::size_t body_start = msg_at + std::strlen(kMsg);
                // Body ends at the next harmony delimiter. Whichever comes first
                // wins.
                std::size_t body_end = in.size();
                for (const char *delim : {"<|return|>", "<|end|>", "<|channel|>",
                                          "<|call|>"})
                {
                    const std::size_t at2 = in.find(delim, body_start);
                    if (at2 != std::string::npos && at2 < body_end)
                        body_end = at2;
                }
                if (chan_name == "final")
                {
                    best.assign(in, body_start, body_end - body_start);
                }
                i = body_end;
            }
            if (best.empty())
                return in;
            // Trim outer whitespace.
            std::size_t s = 0;
            while (s < best.size() &&
                   std::isspace(static_cast<unsigned char>(best[s])))
                ++s;
            std::size_t e = best.size();
            while (e > s &&
                   std::isspace(static_cast<unsigned char>(best[e - 1])))
                --e;
            return best.substr(s, e - s);
        }

        // Fallback: scan assistant content for <tool_call>{...}</tool_call>
        // blocks. Useful for servers whose chat template renders
        // gpt-oss harmony-format tool calls into the user-visible content
        // stream instead of structured tool_calls. The block payload must be a
        // JSON object containing at least "name"; "arguments" may be an object
        // or a JSON-encoded string. On match, the block is removed from
        // `content` so the agent doesn't see it twice.
        std::vector<ToolCall> parse_embedded_tool_calls(std::string &content)
        {
            std::vector<ToolCall> out;
            if (content.empty())
                return out;

            constexpr const char *kOpen = "<tool_call>";
            constexpr const char *kClose = "</tool_call>";
            const std::size_t open_len = std::strlen(kOpen);
            const std::size_t close_len = std::strlen(kClose);

            std::string rebuilt;
            rebuilt.reserve(content.size());
            std::size_t i = 0;
            int synthetic_id = 0;

            while (i < content.size())
            {
                const std::size_t open_at = content.find(kOpen, i);
                if (open_at == std::string::npos)
                {
                    rebuilt.append(content, i, std::string::npos);
                    break;
                }
                const std::size_t close_at = content.find(kClose, open_at + open_len);
                if (close_at == std::string::npos)
                {
                    // No matching close — leave the opener as text and stop.
                    rebuilt.append(content, i, std::string::npos);
                    break;
                }
                // Emit everything before the opener as preserved text.
                rebuilt.append(content, i, open_at - i);

                const std::string payload =
                    content.substr(open_at + open_len, close_at - (open_at + open_len));
                try
                {
                    const auto j = json::parse(payload);
                    if (j.is_object() && j.contains("name") && j["name"].is_string())
                    {
                        ToolCall call;
                        call.name = j["name"].get<std::string>();
                        if (j.contains("arguments"))
                        {
                            if (j["arguments"].is_string())
                            {
                                call.arguments_json = j["arguments"].get<std::string>();
                            }
                            else
                            {
                                call.arguments_json = j["arguments"].dump();
                            }
                        }
                        else
                        {
                            call.arguments_json = "{}";
                        }
                        // Synthesise an id — embedded calls don't carry one.
                        call.id = "call_emb_" + std::to_string(++synthetic_id);
                        out.push_back(std::move(call));
                    }
                }
                catch (...)
                {
                    // Malformed payload — keep the original block in content so
                    // a human reviewer can see what the model emitted.
                    rebuilt.append(content, open_at, (close_at + close_len) - open_at);
                }
                i = close_at + close_len;
            }

            // Trim accidental whitespace runs around the stripped blocks.
            if (!out.empty())
            {
                // Collapse the trailing whitespace we'd otherwise leave behind.
                std::string trimmed;
                trimmed.reserve(rebuilt.size());
                bool last_was_space = false;
                for (char c : rebuilt)
                {
                    if (c == ' ' || c == '\t')
                    {
                        if (last_was_space)
                            continue;
                        last_was_space = true;
                    }
                    else
                    {
                        last_was_space = false;
                    }
                    trimmed.push_back(c);
                }
                // Strip leading/trailing whitespace.
                std::size_t s = 0;
                while (s < trimmed.size() &&
                       std::isspace(static_cast<unsigned char>(trimmed[s])))
                    ++s;
                std::size_t e = trimmed.size();
                while (e > s &&
                       std::isspace(static_cast<unsigned char>(trimmed[e - 1])))
                    --e;
                content.assign(trimmed, s, e - s);
            }
            return out;
        }

        // Case-insensitive substring test. Used to fingerprint 503 bodies as
        // either "slots busy" (ServerBusy) or "model loading" (ServerUnreachable)
        // without paying a JSON parse round-trip — these errors arrive in many
        // schemas across server builds / forks.
        bool body_contains_ci(const std::string &haystack, const char *needle_lc)
        {
            const std::size_t n = std::strlen(needle_lc);
            if (n == 0 || haystack.size() < n)
                return false;
            for (std::size_t i = 0; i + n <= haystack.size(); ++i)
            {
                std::size_t k = 0;
                for (; k < n; ++k)
                {
                    const char h = static_cast<char>(std::tolower(
                        static_cast<unsigned char>(haystack[i + k])));
                    if (h != needle_lc[k])
                        break;
                }
                if (k == n)
                    return true;
            }
            return false;
        }

        // Map an HTTP status code (+ body, for 503 disambiguation) to a status
        // bucket. Body inspection is needed because a server can return 503 for
        // both "still loading the model" (ServerUnreachable — wait, then maybe
        // start the server) AND "all --parallel slots busy" (ServerBusy — wait
        // briefly and the same server will serve you).
        ChatCompletionStatus http_status_to_bucket(long http_code,
                                                   const std::string &body)
        {
            if (http_code >= 200 && http_code < 300)
            {
                return ChatCompletionStatus::Ok; // caller will refine to Truncated
            }
            if (http_code == 503)
            {
                // Servers with parallel slots put the word "slot" in the
                // error body when --parallel slots are exhausted, e.g.
                //   {"error":{"code":503,"message":"no slot available","type":...}}
                //   {"error":{"message":"slots are busy"}}
                // Likewise "task queue is full" is the upstream error when
                // server-side queueing is on and the queue is saturated. Anything
                // else at 503 falls back to ServerUnreachable (typically the
                // "loading model" case during warmup).
                if (body_contains_ci(body, "slot") ||
                    body_contains_ci(body, "queue is full") ||
                    body_contains_ci(body, "busy"))
                {
                    return ChatCompletionStatus::ServerBusy;
                }
                return ChatCompletionStatus::ServerUnreachable;
            }
            if (http_code == 502 || http_code == 504)
            {
                return ChatCompletionStatus::ServerUnreachable;
            }
            return ChatCompletionStatus::HttpError;
        }

        std::string extract_error_message(const std::string &raw_body)
        {
            if (raw_body.empty())
                return {};
            try
            {
                const auto j = json::parse(raw_body);
                if (j.is_object())
                {
                    if (j.contains("error") && j["error"].is_object() &&
                        j["error"].contains("message") &&
                        j["error"]["message"].is_string())
                    {
                        return j["error"]["message"].get<std::string>();
                    }
                    if (j.contains("message") && j["message"].is_string())
                    {
                        return j["message"].get<std::string>();
                    }
                }
            }
            catch (...)
            {
                // Fall through to raw body.
            }
            // Trim absurdly long raw bodies — these go into logs and user-facing
            // replies; a 200 KiB HTML 502 page is not what we want.
            // Sanitized too: a proxy's error page can be in any charset, and
            // this text reaches JSON (the sampling error response) as well.
            constexpr std::size_t kCap = 512;
            return utf8_clamp(utf8_sanitize(raw_body), kCap, "...");
        }

    } // namespace

    // FIFO admission gate. Allows up to `permits` concurrent acquire() holders;
    // additional callers block until release(), and are woken in strict arrival
    // order. Each waiter owns its own condition_variable so release() never has
    // to notify_all (no thundering herd).
    //
    // Lifetime: a Waiter is a stack-allocated local inside acquire(); its
    // pointer is parked in waiters_ under mu_ and removed (also under mu_) by
    // release() before the waiter thread is woken. The pointer is therefore
    // never dereferenced after the owning frame returns.
    struct LlmClient::Throttle
    {
        explicit Throttle(int permits)
            : avail_(permits > 0 ? permits : 1) {}

        bool acquire()
        {
            std::unique_lock<std::mutex> lk(mu_);
            // Fast path: no one queued ahead, slot free.
            if (waiters_.empty() && avail_ > 0)
            {
                --avail_;
                return true;
            }
            Waiter w;
            waiters_.push_back(&w);
            while (!w.granted)
            {
                auto *tok = g_dispatch_cancel_token;
                if (tok && tok->load(std::memory_order_relaxed))
                {
                    auto it = std::find(waiters_.begin(), waiters_.end(), &w);
                    if (it != waiters_.end())
                    {
                        waiters_.erase(it);
                        return false;
                    }
                }
                w.cv.wait_for(lk, std::chrono::milliseconds(100));
            }
            // On wake, release() already decremented avail_ on our behalf
            // (i.e. handed us its slot rather than incrementing).
            return true;
        }

        void release()
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!waiters_.empty())
            {
                Waiter *head = waiters_.front();
                waiters_.pop_front();
                head->granted = true;
                head->cv.notify_one();
                // Slot count unchanged: we hand the slot to the next waiter.
            }
            else
            {
                ++avail_;
            }
        }

    private:
        struct Waiter
        {
            std::condition_variable cv;
            bool granted = false;
        };
        std::mutex mu_;
        std::deque<Waiter *> waiters_;
        int avail_;
    };

    LlmClient::LlmClient(LlmServerConfig cfg)
        : cfg_(std::move(cfg)),
          throttle_(std::make_unique<Throttle>(cfg_.max_in_flight))
    {
        ensure_curl_init();
    }

    LlmClient::~LlmClient() = default;

    ChatCompletionResult LlmClient::chat_completion(
        const ChatCompletionRequest &req)
    {
        ChatCompletionResult out;

        // Exclusivity layer (outermost, before the throttle): an `exclusive`
        // generation takes the unique lock — it waits for every in-flight
        // generation to drain and blocks new ones until it returns, so an
        // alert narration is never interleaved with (interrupted by) a
        // concurrent user-chat generation. Ordinary calls take the shared
        // lock and stay concurrent up to max_in_flight. Held for the full
        // call via the variant guard below. Acquired before the throttle so
        // the two locks are always taken in the same order (no deadlock).
        std::shared_lock<std::shared_mutex> shared_gate;
        std::unique_lock<std::shared_mutex> exclusive_gate;
        if (req.exclusive)
        {
            exclusive_gate = std::unique_lock<std::shared_mutex>(gen_mu_);
        }
        else
        {
            shared_gate = std::shared_lock<std::shared_mutex>(gen_mu_);
        }

        // Acquire BEFORE curl_easy_init so a thundering herd of waiters
        // doesn't briefly own one CURL handle each. ReleaseGuard fires on
        // every return path, including the early-return below.
        if (!throttle_->acquire())
        {
            out.status = ChatCompletionStatus::Internal;
            out.error_message = "request cancelled";
            return out;
        }
        struct ReleaseGuard
        {
            Throttle *t;
            ~ReleaseGuard()
            {
                if (t)
                    t->release();
            }
        } _release_guard{throttle_.get()};

        CURL *curl = curl_easy_init();
        if (!curl)
        {
            out.status = ChatCompletionStatus::Internal;
            out.error_message = "curl_easy_init() failed";
            return out;
        }

        const std::string model_name = !req.model.empty() ? req.model
                                                          : cfg_.default_model;
        const std::string body = build_request_body(req, model_name,
                                                    cfg_.reasoning_effort);
        const std::string url = cfg_.base_url + "/v1/chat/completions";

        // The timeout is the upper bound on the entire transfer (DNS +
        // connect + send + receive). For chat completions this is the
        // model-generation wallclock, which can run minutes for large
        // models — hence the 600 s default in LlmServerConfig.
        const long timeout_seconds =
            req.timeout.count() > 0
                ? static_cast<long>(req.timeout.count())
                : static_cast<long>(cfg_.request_timeout_seconds);

        std::string response_body;
        long http_code = 0;
        char err_buf[CURL_ERROR_SIZE] = {0};

        struct curl_slist *headers = nullptr;
        headers = curl_slist_append(headers, "Content-Type: application/json");
        headers = curl_slist_append(headers, "Accept: application/json");
        std::string auth_header;
        if (!cfg_.api_key.empty())
        {
            auth_header = "Authorization: Bearer " + cfg_.api_key;
            headers = curl_slist_append(headers, auth_header.c_str());
        }

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_to_string);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 30L);
        curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L); // signal-safe inside our worker thread
        curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, err_buf);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
        // Cancellation hook: libcurl polls this periodically during connect/
        // transfer. Returns non-zero when the lane's cancel atomic is set,
        // which makes curl_easy_perform return CURLE_ABORTED_BY_CALLBACK.
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_cancel_check);
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);

        const CURLcode rc = curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);

        out.http_status = static_cast<int>(http_code);

        if (rc != CURLE_OK)
        {
            const char *msg = err_buf[0] ? err_buf : curl_easy_strerror(rc);
            switch (rc)
            {
            case CURLE_OPERATION_TIMEDOUT:
                out.status = ChatCompletionStatus::Timeout;
                out.error_message = std::string("LLM server timeout: ") + msg;
                return out;
            case CURLE_COULDNT_CONNECT:
            case CURLE_COULDNT_RESOLVE_HOST:
            case CURLE_COULDNT_RESOLVE_PROXY:
                out.status = ChatCompletionStatus::ServerUnreachable;
                out.error_message = std::string("LLM server unreachable: ") + msg;
                return out;
            case CURLE_ABORTED_BY_CALLBACK:
                // Our xferinfo callback returned non-zero — the lane's
                // cancel atomic was set by a DeliverCancel from the daemon.
                // Distinct error_message so the skill can render a brief
                // "request cancelled" reply rather than logging it as an
                // unexpected internal failure.
                out.status = ChatCompletionStatus::Internal;
                out.error_message = "request cancelled";
                return out;
            default:
                out.status = ChatCompletionStatus::Internal;
                out.error_message = std::string("libcurl error: ") + msg;
                return out;
            }
        }

        if (http_code < 200 || http_code >= 300)
        {
            out.status = http_status_to_bucket(http_code, response_body);
            out.error_message = extract_error_message(response_body);
            return out;
        }

        // 2xx — parse the OpenAI-shaped response.
        json j;
        try
        {
            j = json::parse(response_body);
        }
        catch (const std::exception &e)
        {
            out.status = ChatCompletionStatus::MalformedResponse;
            out.error_message = std::string("response was not JSON: ") + e.what();
            return out;
        }

        if (!j.is_object() || !j.contains("choices") || !j["choices"].is_array() ||
            j["choices"].empty())
        {
            out.status = ChatCompletionStatus::MalformedResponse;
            out.error_message = "response missing choices[]";
            return out;
        }
        const auto &choice = j["choices"][0];
        if (!choice.is_object() || !choice.contains("message") ||
            !choice["message"].is_object())
        {
            out.status = ChatCompletionStatus::MalformedResponse;
            out.error_message = "choice missing message{}";
            return out;
        }
        const auto &msg = choice["message"];
        // content may be a string, null, or (in tool-only assistant turns)
        // missing entirely. Treat null/missing as empty rather than
        // MalformedResponse so the agent skill can act on tool_calls alone.
        if (msg.contains("content"))
        {
            if (msg["content"].is_string())
            {
                out.content = msg["content"].get<std::string>();
            }
            else if (msg["content"].is_null())
            {
                out.content.clear();
            }
            else
            {
                out.status = ChatCompletionStatus::MalformedResponse;
                out.error_message = "message.content is neither string nor null";
                return out;
            }
        }
        if (choice.contains("finish_reason") && choice["finish_reason"].is_string())
        {
            out.finish_reason = choice["finish_reason"].get<std::string>();
        }
        if (j.contains("model") && j["model"].is_string())
        {
            out.model_used = j["model"].get<std::string>();
        }

        // Reasoning channel (gpt-oss / DeepSeek-R1). A server that splits
        // out reasoning writes the analysis turn here
        // instead of inlining it. SkillAgent uses this as a fallback when
        // content is empty.
        for (const char *field : {"reasoning_content", "reasoning", "thinking"})
        {
            if (msg.contains(field) && msg[field].is_string())
            {
                out.reasoning_content = msg[field].get<std::string>();
                if (!out.reasoning_content.empty())
                    break;
            }
        }

        // Tool calls: structured field wins. If none, scan content for the
        // <tool_call>...</tool_call> fallback (which mutates content to
        // strip the matched blocks). Only the agent skill consumes this.
        out.tool_calls = parse_structured_tool_calls(msg);
        if (out.tool_calls.empty())
        {
            out.tool_calls = parse_embedded_tool_calls(out.content);
        }

        // Harmony recovery: if content still contains raw `<|channel|>...`
        // tokens (a server not applying the chat template), extract the most
        // recent final-channel message. This is destructive but only fires
        // when harmony tokens are actually present, so non-gpt-oss models
        // never see their content rewritten.
        if (out.content.find("<|channel|>") != std::string::npos)
        {
            out.content = recover_harmony_final_channel(out.content);
        }

        // Optional usage block (most servers emit it; some proxies don't).
        // Best-effort: the dashboard uses this for a token-throughput readout.
        if (j.contains("usage") && j["usage"].is_object())
        {
            const auto &u = j["usage"];
            if (u.contains("prompt_tokens") &&
                u["prompt_tokens"].is_number_integer())
            {
                out.prompt_tokens = u["prompt_tokens"].get<int>();
            }
            if (u.contains("completion_tokens") &&
                u["completion_tokens"].is_number_integer())
            {
                out.completion_tokens = u["completion_tokens"].get<int>();
            }
        }

        // "length" means the model hit max_tokens before emitting a stop
        // token; surface that so the skill can append "[output truncated]".
        // A "tool_calls" finish reason — common when the model only emits
        // tool calls — is treated as Ok; the agent skill will see the
        // tool_calls vector and loop.
        out.status = (out.finish_reason == "length")
                         ? ChatCompletionStatus::Truncated
                         : ChatCompletionStatus::Ok;
        return out;
    }
} // namespace y_llm_bridge
