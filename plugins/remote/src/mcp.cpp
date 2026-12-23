// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "mcp.h"

#include "ask_socket.h"
#include "asks.h"
#include "common.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

namespace yrun
{
    namespace
    {
        constexpr const char *kModernVersion = "2026-07-28";
        // Newest first; the first of the `initialize` ones answers an unknown version.
        constexpr const char *kVersions[] = {kModernVersion, "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
        constexpr const char *kMetaVersion = "io.modelcontextprotocol/protocolVersion";
        constexpr const char *kMetaCapabilities = "io.modelcontextprotocol/clientCapabilities";
        constexpr const char *kMetaServerInfo = "io.modelcontextprotocol/serverInfo";

        constexpr int kParseError = -32700;
        constexpr int kInvalidRequest = -32600;
        constexpr int kMethodNotFound = -32601;
        constexpr int kInvalidParams = -32602;
        constexpr int kInternalError = -32603;
        constexpr int kUnsupportedVersion = -32022;

        constexpr std::size_t kMaxTextBytes = 16000;
        constexpr std::size_t kMaxKeptQuestions = 64;
        constexpr int kProgressSeconds = 10;

        constexpr const char *kInstructions =
            "These tools reach the user on their phone through Y Communicator. Use ask_human when you need a "
            "decision or information and the user may be away from this computer, and notify_human for news that "
            "needs no answer. Only approved:true from ask_human is permission; no answer is not.";

        constexpr const char *kTools = R"JSON([
{"name":"ask_human","title":"Ask the user on their phone",
 "description":"Ask the user a question on their phone (Y Communicator) and wait for the answer. Returns JSON with \"status\": answered, pending, timeout, cancelled, or an error. If it is \"pending\", the question is still on the phone: call ask_human again with only the returned request_id to keep waiting; do not ask the question again. For an approval, go ahead only if \"approved\" is true; anything else, including no answer, is not permission. Never ask for passwords or other secrets.",
 "inputSchema":{"type":"object","properties":{
  "question":{"type":"string","description":"The question, with enough context to answer it on a phone without seeing your work. For an approval, say exactly what will be done. Required unless request_id is given."},
  "kind":{"type":"string","enum":["approval","choice","text","form"],"description":"approval: Approve or Deny. choice: pick from options. text: a free-text answer. form: fill in fields. Default: choice when options are given, form when only fields are given, else approval."},
  "options":{"type":"array","description":"For a choice.","items":{"type":"object","properties":{"key":{"type":"string","description":"Returned in \"selected\". Not \"other\": that is allow_other's."},"label":{"type":"string","description":"Shown on the phone."},"description":{"type":"string","description":"Optional line under the label."}},"required":["key","label"]}},
  "multi":{"type":"boolean","description":"Choice: allow more than one option."},
  "allow_other":{"type":"boolean","description":"Choice: also allow a free-text answer, returned in \"text\"."},
  "fields":{"type":"array","description":"Typed values to fill in, returned in \"fields\".","items":{"type":"object","properties":{"key":{"type":"string"},"label":{"type":"string"},"type":{"type":"string","enum":["string","integer","number","boolean","enum"]},"choices":{"type":"array","items":{"type":"string"},"description":"For type enum."},"required":{"type":"boolean"},"default":{"type":["string","number","boolean"]},"min":{"type":"number"},"max":{"type":"number"}},"required":["key"]}},
  "timeout_seconds":{"type":"integer","minimum":5,"maximum":7200,"description":"How long the question stays open. Default 7200 (2 hours)."},
  "priority":{"type":"string","enum":["high","normal","low"],"description":"low sends no push notification."},
  "request_id":{"type":"string","description":"Only to keep waiting for a pending question: the request_id it returned, and nothing else."}}},
 "annotations":{"readOnlyHint":false,"destructiveHint":false,"openWorldHint":true}},
{"name":"notify_human","title":"Notify the user on their phone",
 "description":"Send the user a short message on their phone (Y Communicator), for example when long work is finished or blocked. Does not wait for a reply; use ask_human for a question.",
 "inputSchema":{"type":"object","properties":{
  "text":{"type":"string","description":"The message."},
  "priority":{"type":"string","enum":["high","normal","low"],"description":"low sends no push notification."}},
  "required":["text"]},
 "annotations":{"readOnlyHint":false,"destructiveHint":false,"openWorldHint":true}}
])JSON";

        bool known_version(const std::string &v)
        {
            return std::any_of(std::begin(kVersions), std::end(kVersions), [&](const char *k) { return v == k; });
        }

        json::Value versions()
        {
            auto a = json::Value::array();
            for (const char *v : kVersions)
                a.push_back(v);
            return a;
        }

        json::Value server_info()
        {
            auto v = json::Value::object();
            v.set("name", "yagent");
            v.set("title", "Y Communicator");
            v.set("version", kVersion);
            return v;
        }

        json::Value capabilities()
        {
            auto v = json::Value::object();
            v.set("tools", json::Value::object());
            return v;
        }

        // A tool's own failure: the model reads it, so it says what to do.
        json::Value failure(const std::string &status, const std::string &error)
        {
            auto v = json::Value::object();
            v.set("status", status);
            v.set("error", error);
            return v;
        }

        bool is_failure(const json::Value &v)
        {
            const std::string s = v.get_string("status");
            return s != "answered" && s != "pending" && s != "timeout" && s != "cancelled" && s != "delivered";
        }

        std::string type_name(json::Value::Type t)
        {
            switch (t)
            {
            case json::Value::Type::Bool:
                return "true or false";
            case json::Value::Type::Number:
                return "a number";
            case json::Value::Type::String:
                return "a string";
            case json::Value::Type::Array:
                return "an array";
            default:
                return "an object";
            }
        }

        // `args` has only `allowed` arguments, each of its type (null counts
        // as absent). A misspelt or misplaced one must not be dropped quietly:
        // the question would not be the one the caller meant.
        std::string check_args(const json::Value &args,
                               const std::vector<std::pair<std::string, json::Value::Type>> &allowed)
        {
            for (const auto &[key, value] : args.members())
            {
                const auto it = std::find_if(allowed.begin(), allowed.end(),
                                             [&, k = key](const auto &a) { return a.first == k; });
                if (it == allowed.end())
                    return "unknown argument '" + key + "'";
                if (!value.is_null() && value.type() != it->second)
                    return key + " must be " + type_name(it->second);
            }
            return {};
        }

        bool given(const json::Value &args, const char *key)
        {
            const auto *v = args.find(key);
            return v && !v->is_null();
        }

        bool valid_priority(const std::string &p) { return p == "high" || p == "normal" || p == "low"; }

        // ask_human's arguments → an ask/1 request; "" or what is wrong.
        std::string ask_request(const json::Value &args, json::Value &req)
        {
            using T = json::Value::Type;
            if (auto why = check_args(args, {{"question", T::String}, {"kind", T::String}, {"options", T::Array},
                                             {"multi", T::Bool}, {"allow_other", T::Bool}, {"fields", T::Array},
                                             {"timeout_seconds", T::Number}, {"priority", T::String},
                                             {"request_id", T::String}});
                !why.empty())
                return why;
            const std::string question = trim(args.get_string("question"));
            if (question.empty())
                return "question is required";
            if (question.size() > kMaxTextBytes)
                return "question is too long (at most " + std::to_string(kMaxTextBytes) + " bytes)";

            auto options = json::Value::array();
            std::set<std::string> keys;
            if (const auto *list = args.find("options"); list && list->is_array())
            {
                for (const auto &o : list->items())
                {
                    if (!o.is_object() || trim(o.get_string("key")).empty())
                        return "every option is an object with a \"key\" and a \"label\"";
                    if (reserved_option_key(trim(o.get_string("key")), args.get_bool("allow_other")))
                        return kReservedOptionKey;
                    if (!keys.insert(o.get_string("key")).second)
                        return "option '" + o.get_string("key") + "' appears twice";
                    options.push_back(o);
                }
            }
            auto fields = json::Value::array();
            if (const auto *list = args.find("fields"); list && list->is_array())
            {
                for (const auto &f : list->items())
                {
                    std::string why;
                    if (!parse_field(f, &why))
                        return why;
                    fields.push_back(f);
                }
            }
            const bool has_options = !options.items().empty(), has_fields = !fields.items().empty();
            std::string kind = args.get_string("kind");
            if (kind.empty())
                kind = has_options ? "choice" : has_fields ? "form" : "approval";
            if (kind != "approval" && kind != "choice" && kind != "text" && kind != "form")
                return "kind must be approval, choice, text or form";
            // An approval is always Approve / Deny, so that `approved` has one meaning.
            if (has_options && kind != "choice")
                return "options are only for kind \"choice\"";
            if (kind == "choice" && !has_options)
                return "a choice needs options";
            if (kind == "form" && !has_fields)
                return "a form needs fields";
            if (kind != "choice" && (args.get_bool("multi") || args.get_bool("allow_other")))
                return "multi and allow_other are only for kind \"choice\"";

            const std::string priority = args.get_string("priority", "normal");
            if (!valid_priority(priority))
                return "priority must be high, normal or low";
            const long long timeout = args.get_int("timeout_seconds", static_cast<long long>(kMaxAskSeconds));
            if (timeout < 5 || timeout > static_cast<long long>(kMaxAskSeconds))
                return "timeout_seconds must be from 5 to " + std::to_string(kMaxAskSeconds);

            req.set("v", kAskProtocol);
            req.set("op", "ask");
            req.set("question", question);
            req.set("kind", kind);
            if (has_options)
                req.set("options", options);
            if (has_fields)
                req.set("fields", fields);
            req.set("multi", args.get_bool("multi"));
            req.set("other", args.get_bool("allow_other"));
            req.set("timeout", timeout);
            req.set("priority", priority);
            return {};
        }
    } // namespace

    // ---------------------------------------------------------------------
    // CancelToken
    // ---------------------------------------------------------------------

    void CancelToken::cancel()
    {
        std::function<void()> hook;
        {
            std::lock_guard<std::mutex> lk(mu_);
            flag_ = true;
            hook = std::exchange(hook_, nullptr);
        }
        if (hook)
            hook();
    }

    void CancelToken::on_cancel(std::function<void()> hook)
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!flag_)
            {
                hook_ = std::move(hook);
                return;
            }
        }
        if (hook)
            hook();
    }

    // ---------------------------------------------------------------------
    // McpServer
    // ---------------------------------------------------------------------

    McpServer::McpServer(McpCall call, std::function<void(const std::string &)> write, int wait_seconds)
        : call_(std::move(call)), write_(std::move(write)), wait_seconds_(wait_seconds)
    {
    }

    McpServer::~McpServer()
    {
        while (!shutdown(1000))
        {
        }
    }

    bool McpServer::shutdown(int wait_ms)
    {
        std::vector<std::shared_ptr<Question>> open;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopping_ = true;
            for (const auto &q : questions_)
                if (!q->done)
                    open.push_back(q);
            for (auto &[id, c] : calls_)
                c->cancelled = true;
        }
        cv_.notify_all();
        for (const auto &q : open)
            q->cancel.cancel();
        std::unique_lock<std::mutex> lk(mu_);
        return cv_.wait_for(lk, std::chrono::milliseconds(wait_ms), [&] { return threads_ == 0; });
    }

    void McpServer::send(const json::Value &message)
    {
        const std::string line = message.dump();
        std::lock_guard<std::mutex> lk(write_mu_);
        write_(line);
    }

    void McpServer::reply(const json::Value &id, json::Value result, bool modern)
    {
        if (modern)
        {
            result.set("resultType", "complete");
            auto meta = json::Value::object();
            meta.set(kMetaServerInfo, server_info());
            result.set("_meta", meta);
        }
        auto v = json::Value::object();
        v.set("jsonrpc", "2.0");
        v.set("id", id);
        v.set("result", std::move(result));
        send(v);
    }

    void McpServer::reply_error(const json::Value &id, int code, const std::string &message, json::Value data)
    {
        auto e = json::Value::object();
        e.set("code", code);
        e.set("message", message);
        if (!data.is_null())
            e.set("data", std::move(data));
        auto v = json::Value::object();
        v.set("jsonrpc", "2.0");
        v.set("id", id);
        v.set("error", e);
        send(v);
    }

    void McpServer::run_thread(std::function<void()> fn)
    {
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++threads_;
        }
        auto ended = [this]
        {
            // Notified under the lock: once threads_ is 0 the destructor may run.
            std::lock_guard<std::mutex> lk(mu_);
            --threads_;
            cv_.notify_all();
        };
        try
        {
            std::thread([fn = std::move(fn), ended]
                        {
                            fn();
                            ended(); })
                .detach();
        }
        catch (const std::system_error &)
        {
            ended();
            throw;
        }
    }

    void McpServer::handle_line(const std::string &line)
    {
        if (trim(line).empty())
            return;
        std::string err;
        const auto msg = json::Value::parse(line, &err);
        if (!msg)
            return reply_error(json::Value(), kParseError, "Parse error: " + err);
        const auto *idp = msg->find("id");
        const json::Value id = idp && (idp->is_string() || idp->is_number()) ? *idp : json::Value();
        if (!msg->is_object() || msg->get_string("jsonrpc") != "2.0")
            return reply_error(id, kInvalidRequest, "Invalid request");
        if (!msg->contains("method"))
            return; // a response: this server asks the client nothing
        const std::string method = msg->get_string("method");
        const auto *pp = msg->find("params");
        const json::Value params = pp && pp->is_object() ? *pp : json::Value::object();

        if (!idp)
        {
            if (method != "notifications/cancelled")
                return;
            const auto *rid = params.find("requestId");
            std::shared_ptr<Question> question;
            {
                std::lock_guard<std::mutex> lk(mu_);
                const auto it = rid ? calls_.find(rid->dump()) : calls_.end();
                if (it == calls_.end())
                    return;
                it->second->cancelled = true;
                question = it->second->question;
            }
            cv_.notify_all();
            if (question)
                question->cancel.cancel();
            return;
        }
        if (id.is_null())
            return reply_error(id, kInvalidRequest, "Invalid request: id must be a string or a number");

        // 2026-07-28: no handshake, every request names its version.
        const auto *meta = params.find("_meta");
        const auto *version = meta ? meta->find(kMetaVersion) : nullptr;
        const bool modern = version != nullptr || method == "server/discover";
        if (modern)
        {
            if (!version || !version->is_string())
                return reply_error(id, kInvalidParams, std::string("Invalid params: _meta needs ") + kMetaVersion);
            if (!known_version(version->as_string()))
            {
                auto data = json::Value::object();
                data.set("supported", versions());
                data.set("requested", *version);
                return reply_error(id, kUnsupportedVersion, "Unsupported protocol version", data);
            }
            if (const auto *c = meta->find(kMetaCapabilities); !c || !c->is_object())
                return reply_error(id, kInvalidParams, std::string("Invalid params: _meta needs ") + kMetaCapabilities);
        }

        auto result = json::Value::object();
        if (method == "initialize")
        {
            const std::string asked = params.get_string("protocolVersion");
            result.set("protocolVersion", known_version(asked) && asked != kModernVersion ? asked : kVersions[1]);
            result.set("capabilities", capabilities());
            result.set("serverInfo", server_info());
            result.set("instructions", kInstructions);
            return reply(id, result, false);
        }
        if (method == "server/discover" || method == "tools/list")
        {
            if (method == "tools/list")
                result.set("tools", json::Value::parse(kTools).value_or(json::Value::array()));
            else
            {
                result.set("supportedVersions", versions());
                result.set("capabilities", capabilities());
                result.set("instructions", kInstructions);
            }
            if (modern)
            {
                result.set("ttlMs", 3600000);
                result.set("cacheScope", "public");
            }
            return reply(id, result, modern);
        }
        if (method == "ping")
            return reply(id, result, modern);
        if (method == "tools/call")
            return tools_call(id, params, modern);
        reply_error(id, kMethodNotFound, "Method not found: " + method);
    }

    void McpServer::tools_call(const json::Value &id, const json::Value &params, bool modern)
    {
        const std::string name = params.get_string("name");
        if (name != "ask_human" && name != "notify_human")
            return reply_error(id, kInvalidParams, "Unknown tool: " + name);
        const auto *a = params.find("arguments");
        if (a && !a->is_object() && !a->is_null())
            return reply_error(id, kInvalidParams, "Invalid params: arguments must be an object");
        const json::Value args = a && a->is_object() ? *a : json::Value::object();

        auto call = std::make_shared<Call>();
        call->id = id;
        call->modern = modern;
        if (const auto *meta = params.find("_meta"))
            if (const auto *t = meta->find("progressToken"); t && (t->is_string() || t->is_number()))
                call->progress_token = *t;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopping_)
                return;
            calls_[id.dump()] = call;
        }
        auto finish = [this, call](const json::Value &out)
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (const auto it = calls_.find(call->id.dump()); it != calls_.end() && it->second == call)
                    calls_.erase(it);
                if (call->cancelled)
                    return; // nothing more is sent for a cancelled request
            }
            auto text = json::Value::object();
            text.set("type", "text");
            text.set("text", out.dump());
            auto content = json::Value::array();
            content.push_back(text);
            auto result = json::Value::object();
            result.set("content", content);
            result.set("isError", is_failure(out));
            reply(call->id, result, call->modern);
        };
        try
        {
            run_thread([this, call, args, finish, asking = name == "ask_human"]
                       { finish(asking ? ask(call, args) : notify(call, args)); });
        }
        catch (const std::system_error &)
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                calls_.erase(id.dump());
            }
            reply_error(id, kInternalError, "cannot start a thread");
        }
    }

    json::Value McpServer::notify(const std::shared_ptr<Call> & /*call*/, const json::Value &args)
    {
        using T = json::Value::Type;
        if (auto why = check_args(args, {{"text", T::String}, {"priority", T::String}}); !why.empty())
            return failure("error", why);
        const std::string text = trim(args.get_string("text"));
        const std::string priority = args.get_string("priority", "normal");
        if (text.empty())
            return failure("error", "text is required");
        if (text.size() > kMaxTextBytes)
            return failure("error", "text is too long (at most " + std::to_string(kMaxTextBytes) + " bytes)");
        if (!valid_priority(priority))
            return failure("error", "priority must be high, normal or low");
        auto req = json::Value::object();
        req.set("v", kAskProtocol);
        req.set("op", "notify");
        req.set("text", text);
        req.set("priority", priority);
        req.set("keep_asks", true); // a pending ask_human goes on
        CancelToken never; // a message on its way can't be taken back
        return call_(req, never);
    }

    json::Value McpServer::ask(const std::shared_ptr<Call> &call, const json::Value &args)
    {
        std::shared_ptr<Question> q;
        if (given(args, "request_id"))
        {
            const std::string rid = args.get_string("request_id");
            // Anything beside it is meant for a new question, which this
            // one's answer (an approval, say) is not for.
            for (const auto &[key, value] : args.members())
                if (key != "request_id" && !value.is_null())
                    return failure("error", "give request_id alone to keep waiting, or leave it out to ask a new "
                                            "question ('" + key + "' was given too)");
            bool cancelled = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                for (const auto &k : questions_)
                    if (k->id == rid)
                        q = k;
                if (!q)
                    return failure("error", "no question with request_id '" + rid + "'; it was not answered here");
                call->question = q;
                cancelled = call->cancelled;
            }
            // Cancelled before it had the question: withdrawing it fell to us.
            if (cancelled)
                q->cancel.cancel();
        }
        else
        {
            auto req = json::Value::object();
            if (auto why = ask_request(args, req); !why.empty())
                return failure("error", why);
            q = std::make_shared<Question>();
            q->id = random_code(8);
            q->approval = req.get_string("kind") == "approval";
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (stopping_ || call->cancelled)
                    return failure("cancelled", "the call was cancelled");
                const auto open = std::count_if(questions_.begin(), questions_.end(),
                                                [](const auto &k) { return !k->done; });
                if (static_cast<std::size_t>(open) >= kMaxOpen)
                    return failure("error", "too many open questions (" + std::to_string(kMaxOpen) +
                                                "); wait for an answer with request_id first");
                for (auto it = questions_.begin(); questions_.size() >= kMaxKeptQuestions && it != questions_.end();)
                    it = (*it)->done ? questions_.erase(it) : std::next(it);
                questions_.push_back(q);
                call->question = q;
            }
            auto settle = [this, q](json::Value response)
            {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    q->response = std::move(response);
                    q->done = true;
                }
                cv_.notify_all();
            };
            try
            {
                run_thread([this, q, req, settle] { settle(call_(req, q->cancel)); });
            }
            catch (const std::system_error &)
            {
                settle(failure("unavailable", "cannot start a thread"));
            }
        }

        const auto started = std::chrono::steady_clock::now();
        const auto deadline = started + std::chrono::seconds(wait_seconds_);
        auto out = json::Value::object();
        std::unique_lock<std::mutex> lk(mu_);
        while (!q->done && !call->cancelled)
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                out.set("status", "pending");
                out.set("request_id", q->id);
                if (q->approval)
                    out.set("approved", false);
                out.set("message", "No answer yet; the question is still on the phone. Call ask_human with only this "
                                   "request_id to keep waiting.");
                return out;
            }
            cv_.wait_until(lk, std::min(deadline, now + std::chrono::seconds(kProgressSeconds)));
            if (q->done || call->cancelled || call->progress_token.is_null() ||
                std::chrono::steady_clock::now() < now + std::chrono::seconds(kProgressSeconds))
                continue;
            // Keeps clients that reset their timeout on progress waiting.
            auto p = json::Value::object();
            p.set("progressToken", call->progress_token);
            p.set("progress", static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(
                                                         std::chrono::steady_clock::now() - started)
                                                         .count()));
            p.set("message", "Waiting for an answer from the phone");
            auto n = json::Value::object();
            n.set("jsonrpc", "2.0");
            n.set("method", "notifications/progress");
            n.set("params", p);
            lk.unlock();
            send(n);
            lk.lock();
        }
        if (!q->done)
            return failure("cancelled", "the call was cancelled");

        const json::Value &r = q->response;
        const std::string status = r.get_string("status", "error");
        out.set("status", status);
        out.set("request_id", q->id);
        if (q->approval)
        {
            const auto *sel = r.find("selected");
            const bool approved = status == "answered" && sel && sel->items().size() == 1 &&
                                  sel->items().front().as_string() == "approve";
            out.set("approved", approved);
        }
        for (const char *key : {"selected", "text", "fields", "error"})
            if (const auto *v = r.find(key))
                out.set(key, *v);
        if (status == "timeout")
            out.set("message", "The user did not answer. Do not treat this as permission.");
        else if (status == "cancelled")
            out.set("message", "The question was withdrawn without an answer. Do not treat this as permission.");
        return out;
    }

} // namespace yrun
