// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// VaultClient — see include/y_llm_bridge/vault_client.h for contract.
#include "y_llm_bridge/vault_client.h"
#include "y_llm_bridge/log_line.h"
#include "y_llm_bridge/y_sampling_responder.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <system_error>
#include <utility>
#include <vector>

namespace y_llm_bridge
{
    namespace plug = agent::plugin;
    // base64: the shared SDK codec (agent/plugin_util.h), the same one the
    // receptacle's envelope encoder uses. There is no bridge-local copy.
    namespace util = agent::plugin::util;
    using json = nlohmann::json;

    namespace
    {
        // Hard ceiling on how long the relay may hold a Vault envelope. The daemon's
        // own default is 2h, sized for a phone that may be offline; agent-to-agent
        // envelopes are request/reply with a live waiter, so anything the caller has
        // already given up on is garbage. 10 minutes also bounds the unsolicited
        // pushes (alerts) that legitimately outlive a single call.
        constexpr std::uint64_t kMaxEnvelopeRelayTtlSeconds = 600;

        // A Vault watch lives at most 720h (receptacle cap); keep its route a
        // little longer so clock skew between the hosts never strands an alert.
        constexpr std::uint64_t kWatchRouteRetentionSeconds = 31ull * 24 * 3600;
        constexpr std::size_t kMaxWatchRoutes = 4096;

        std::uint64_t now_unix_seconds()
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
        }

    } // namespace

    VaultClient::VaultClient(std::shared_ptr<PluginClient> client, Config cfg)
        : client_(std::move(client)),
          cfg_(std::move(cfg)),
          send_text_(cfg_.send_text)
    {
        if (!cfg_.vault_session_id.empty())
            bound_session_ids_.insert(cfg_.vault_session_id);
        for (const auto &session_id : cfg_.bound_session_ids)
        {
            if (!session_id.empty())
                bound_session_ids_.insert(session_id);
        }
        load_routes();
    }

    VaultClient::~VaultClient() = default;

    void VaultClient::wire_into(PluginClient &client)
    {
        client.set_deliver_hook(
            [this](const plug::DeliverEvent &d)
                -> PluginClient::DeliverHookResult
            {
                return on_vault_deliver(d);
            });
    }

    void VaultClient::set_sampling_responder(
        std::shared_ptr<YSamplingResponder> responder)
    {
        sampling_responder_ = std::move(responder);
    }

    void VaultClient::set_peer_down_handler(
        std::function<void(const std::string &)> handler)
    {
        peer_down_handler_ = std::move(handler);
    }

    std::string VaultClient::mint_message_id()
    {
        const std::uint64_t n = ++counter_;
        const std::uint64_t ts = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        char buf[33];
        std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                      static_cast<unsigned long long>(ts),
                      static_cast<unsigned long long>(n));
        return std::string(buf);
    }

    std::string VaultClient::build_envelope(
        const std::string &message_id,
        const std::string &capability,
        const std::string &payload_json,
        std::uint32_t ttl_seconds,
        bool requires_user_approval,
        const std::vector<std::string> &allowed_tools,
        const std::string &reply_to)
    {

        json env;
        env["protocol"] = "y-agent/1";
        env["message_id"] = message_id;
        env["capability"] = capability;
        env["content_type"] = "application/json";
        env["payload"] = util::base64_encode(
            reinterpret_cast<const std::uint8_t *>(payload_json.data()),
            payload_json.size());
        env["ttl"] = ttl_seconds;
        // The second pass of the approval round-trip quotes the
        // receptacle-minted confirm_token here. The PolicyEngine matches it
        // against its `pending_` map (consuming the single-use token) and the
        // watch handler additionally checks payload.confirm_token == reply_to.
        if (!reply_to.empty())
            env["reply_to"] = reply_to;

        json policy = json::object();
        if (requires_user_approval)
            policy["requires_user_approval"] = true;
        if (!allowed_tools.empty())
            policy["allowed_tools"] = allowed_tools;
        if (!policy.empty())
            env["policy"] = std::move(policy);

        return env.dump();
    }

    VaultClient::CallResult VaultClient::call_mcp(
        const std::string &mcp_server,
        const std::string &mcp_tool,
        const std::string &arguments_json,
        std::chrono::milliseconds timeout)
    {

        // Build the JSON-RPC tools/call request that rides inside the envelope.
        // `_server` is the analyst-private extension the receptacle reads to
        // pick the MCP server, then strips before forwarding.
        json args;
        if (!arguments_json.empty())
        {
            try
            {
                args = json::parse(arguments_json);
            }
            catch (const std::exception &e)
            {
                CallResult cr;
                cr.error = std::string("bad_arguments_json: ") + e.what();
                return cr;
            }
        }
        else
        {
            args = json::object();
        }

        json rpc;
        rpc["jsonrpc"] = "2.0";
        rpc["id"] = mint_message_id(); // JSON-RPC id; envelope id is separate
        rpc["method"] = "tools/call";
        rpc["params"] = json{
            {"_server", mcp_server},
            {"name", mcp_tool},
            {"arguments", std::move(args)},
        };
        const std::string payload_json = rpc.dump();

        const auto ttl_s = static_cast<std::uint32_t>(
            std::max<std::int64_t>(1, timeout.count() / 1000));
        return dispatch("mcp.call", payload_json, /*requires_user_approval=*/false,
                        /*allowed_tools=*/{mcp_tool}, timeout, ttl_s);
    }

    VaultClient::CallResult VaultClient::call_raw_over_y(
        const std::string &session_id,
        const std::string &mcp_server,
        const std::string &request_json,
        std::chrono::milliseconds timeout,
        std::uint32_t ttl_seconds)
    {
        CallResult invalid;
        json request =
            json::parse(request_json, nullptr, /*allow_exceptions=*/false);
        if (request.is_discarded() || !request.is_object())
        {
            invalid.error = "bad_request_json";
            return invalid;
        }
        request["_server"] = mcp_server;

        std::vector<std::string> allowed_tools;
        if (request.value("method", std::string{}) == "tools/call" &&
            request.contains("params") && request["params"].is_object() &&
            request["params"].contains("name") &&
            request["params"]["name"].is_string())
        {
            allowed_tools.push_back(
                request["params"]["name"].get<std::string>());
        }
        return dispatch("mcp.call", request.dump(),
                        /*requires_user_approval=*/false, allowed_tools, timeout,
                        ttl_seconds, session_id);
    }

    VaultClient::CallResult VaultClient::call_custom(
        const std::string &capability,
        const std::string &arguments_json,
        bool requires_user_approval,
        std::chrono::milliseconds timeout)
    {

        // Native capability — the envelope payload IS the handler's argument
        // object. Validate it's parseable JSON so we don't surprise the
        // Vault with malformed bytes.
        if (!arguments_json.empty())
        {
            try
            {
                const json parsed_arguments = json::parse(arguments_json);
                (void)parsed_arguments;
            }
            catch (const std::exception &e)
            {
                CallResult cr;
                cr.error = std::string("bad_arguments_json: ") + e.what();
                return cr;
            }
        }
        const auto ttl_s = static_cast<std::uint32_t>(
            std::max<std::int64_t>(1, timeout.count() / 1000));
        return dispatch(capability, arguments_json, requires_user_approval,
                        /*allowed_tools=*/{}, timeout, ttl_s);
    }

    void VaultClient::remember_watch_route(const std::string &watch_id,
                                           const std::string &origin_session_id)
    {
        if (watch_id.empty() || origin_session_id.empty())
            return;
        std::lock_guard<std::mutex> lk(route_mu_);
        watch_routes_[watch_id] = WatchRoute{origin_session_id, now_unix_seconds()};
        save_routes_locked();
    }

    void VaultClient::load_routes()
    {
        if (cfg_.routes_path.empty())
            return;
        std::ifstream in(cfg_.routes_path);
        if (!in.is_open())
            return; // first run: nothing persisted yet
        const json doc = json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (!doc.is_object() || !doc.contains("routes") ||
            !doc["routes"].is_object())
        {
            LogLine() << "[analyst] ignoring unreadable watch route file "
                      << cfg_.routes_path << "\n";
            return;
        }
        const std::uint64_t now = now_unix_seconds();
        std::lock_guard<std::mutex> lk(route_mu_);
        for (const auto &[watch_id, entry] : doc["routes"].items())
        {
            // Typed reads: value() throws on a key of the wrong type, and this
            // runs in the constructor, where that stopped the bridge starting.
            if (!entry.is_object())
                continue;
            const auto sid = entry.find("session_id");
            const auto at = entry.find("saved_at");
            if (sid == entry.end() || !sid->is_string() || at == entry.end() ||
                !at->is_number_unsigned())
            {
                continue;
            }
            const std::string session = sid->get<std::string>();
            const std::uint64_t saved_at = at->get<std::uint64_t>();
            if (watch_id.empty() || session.empty() ||
                saved_at + kWatchRouteRetentionSeconds < now)
            {
                continue;
            }
            watch_routes_[watch_id] = WatchRoute{session, saved_at};
        }
        if (!watch_routes_.empty())
        {
            LogLine() << "[analyst] restored " << watch_routes_.size()
                      << " Vault watch route(s) from " << cfg_.routes_path << "\n";
        }
    }

    void VaultClient::save_routes_locked()
    {
        const std::uint64_t now = now_unix_seconds();
        for (auto it = watch_routes_.begin(); it != watch_routes_.end();)
        {
            if (it->second.saved_at + kWatchRouteRetentionSeconds < now)
                it = watch_routes_.erase(it);
            else
                ++it;
        }
        if (watch_routes_.size() > kMaxWatchRoutes)
        {
            std::vector<std::pair<std::uint64_t, std::string>> by_age;
            by_age.reserve(watch_routes_.size());
            for (const auto &[wid, route] : watch_routes_)
                by_age.emplace_back(route.saved_at, wid);
            std::sort(by_age.begin(), by_age.end());
            for (std::size_t i = 0; i < by_age.size() - kMaxWatchRoutes; ++i)
                watch_routes_.erase(by_age[i].second);
        }
        if (cfg_.routes_path.empty())
            return;

        json routes = json::object();
        for (const auto &[wid, route] : watch_routes_)
            routes[wid] = {{"session_id", route.session_id},
                           {"saved_at", route.saved_at}};
        const std::string body = json{{"version", 1}, {"routes", routes}}.dump();

        // Write-then-rename (the SDK's atomic writer: 0600, and on Windows
        // retried while a reader holds the file) so a crash mid-write never
        // truncates the table.
        namespace fs = std::filesystem;
        const fs::path target(cfg_.routes_path);
        std::error_code ec;
        if (target.has_parent_path())
            fs::create_directories(target.parent_path(), ec);
        std::string error;
        if (!agent::plugin::util::atomic_write_file(cfg_.routes_path, body, {},
                                                    &error))
        {
            LogLine() << "[analyst] cannot write watch route file "
                      << cfg_.routes_path << ": " << error
                      << "; Vault alert routes will not survive a restart\n";
        }
    }

    namespace
    {

        // If `response_json` is the receptacle's pending-approval challenge
        // ({"status":"pending_approval","confirm_token":"<hex>",...}), return the
        // minted confirm_token. Otherwise return "". This is the signal that we
        // must complete the approval round-trip: resubmit the same envelope with
        // reply_to set to this token so the PolicyEngine consumes it and the
        // handler actually executes.
        std::string pending_approval_token(const std::string &response_json)
        {
            auto body = json::parse(response_json, nullptr, /*allow_exceptions=*/false);
            if (body.is_discarded() || !body.is_object())
                return {};
            if (body.value("status", "") != "pending_approval")
                return {};
            if (!body.contains("confirm_token") || !body["confirm_token"].is_string())
            {
                return {};
            }
            return body["confirm_token"].get<std::string>();
        }

        // Rewrite the payload's `confirm_token` field to the receptacle-minted
        // token so the watch handler's (payload.confirm_token == envelope.reply_to)
        // defence-in-depth check passes on resubmit. If the payload is not a JSON
        // object, it is returned unchanged (the resubmit will then fail the
        // handler check, which is the correct, visible outcome).
        std::string patch_confirm_token(const std::string &payload_json,
                                        const std::string &token)
        {
            auto body = json::parse(payload_json, nullptr, /*allow_exceptions=*/false);
            if (body.is_discarded() || !body.is_object())
                return payload_json;
            body["confirm_token"] = token;
            return body.dump();
        }

    } // namespace

    VaultClient::CallResult VaultClient::dispatch(
        const std::string &capability,
        const std::string &payload_json,
        bool requires_user_approval,
        const std::vector<std::string> &allowed_tools,
        std::chrono::milliseconds timeout,
        std::uint32_t envelope_ttl_seconds,
        const std::string &session_id)
    {
        const std::string target_session =
            session_id.empty() ? cfg_.vault_session_id : session_id;

        // Bounded in-flight gate: at most cfg_.max_inflight Vault calls run at
        // once (see the rationale in the header; max_inflight=1 reproduces the
        // old strict one-by-one driving). Queues concurrent callers here —
        // before their reply deadline starts — so the Vault's per-session lane
        // queue can never over-fill and calls can't trip each other's
        // reply_timeout. For the common single-session case the lane already
        // serialises turns, so this is uncontended.
        const std::uint32_t max_inflight = std::max<std::uint32_t>(
            1u, cfg_.max_inflight);
        std::uint32_t inflight_now = 1;
        {
            std::unique_lock<std::mutex> lk(inflight_mu_);
            inflight_cv_.wait(lk, [&]
                              { return inflight_by_session_[target_session] < max_inflight; });
            inflight_now = ++inflight_by_session_[target_session];
        }
        // Release the slot on every exit path (early rejects included).
        struct SlotRelease
        {
            VaultClient *self;
            std::string session_id;
            ~SlotRelease()
            {
                {
                    std::lock_guard<std::mutex> lk(self->inflight_mu_);
                    auto it =
                        self->inflight_by_session_.find(session_id);
                    if (it != self->inflight_by_session_.end() &&
                        --it->second == 0)
                    {
                        self->inflight_by_session_.erase(it);
                    }
                }
                self->inflight_cv_.notify_all();
            }
        } slot_release{this, target_session};

        CallResult result;

        if (payload_json.size() > cfg_.max_request_bytes)
        {
            result.error = "request_too_large";
            LogLine() << "[vault_client] dispatch REJECT: capability=" << capability
                      << " reason=request_too_large bytes=" << payload_json.size()
                      << " max=" << cfg_.max_request_bytes << "\n";
            return result;
        }
        if (target_session.empty() ||
            !bound_session_ids_.contains(target_session))
        {
            result.error = "not_bound"; // we don't know which session to send on
            LogLine() << "[vault_client] dispatch REJECT: capability=" << capability
                      << " reason=not_bound session="
                      << (target_session.empty()
                              ? std::string{"<empty>"}
                              : target_session.substr(0, 8) + "...")
                      << "\n";
            return result;
        }

        const std::uint32_t ttl_s = envelope_ttl_seconds == 0
                                        ? cfg_.default_ttl_seconds
                                        : envelope_ttl_seconds;

        // Diagnostic: log entry. Lets operators see envelope construction
        // succeed even if the downstream wait_for hangs.
        LogLine() << "[vault_client] dispatch: capability=" << capability
                  << " payload_bytes=" << payload_json.size()
                  << " ttl_s=" << ttl_s
                  << " approval=" << (requires_user_approval ? "yes" : "no")
                  // inflight=<now>/<max> — concurrent Vault calls this Analyst has
                  // outstanding (now>1 means overlapping turns, which the bounded
                  // gate now permits when the Vault runs lane_workers > 1).
                  << " inflight=" << inflight_now << "/" << max_inflight
                  << " session=" << target_session.substr(0, 8) << "...\n";

        // Ship one envelope and block on its reply. `reply_to`, when non-empty,
        // is the receptacle-minted confirm_token quoted on the approval
        // round-trip's second pass.
        auto send_once = [&](const std::string &pj,
                             const std::string &reply_to) -> CallResult
        {
            CallResult r;
            const std::string mid = mint_message_id();
            const std::string envelope_json = build_envelope(
                mid, capability, pj,
                ttl_s, requires_user_approval, allowed_tools,
                reply_to);
            // base64 makes the envelope ~4/3 of the payload: past the message
            // limit the send path would cut it into JSON the Vault cannot
            // read, and the call would only time out.
            if (envelope_json.size() > agent::plugin::kMaxMessageBytes)
            {
                r.error = "request_too_large";
                LogLine() << "[vault_client] dispatch REJECT: capability=" << capability
                          << " reason=request_too_large envelope_bytes="
                          << envelope_json.size() << " max="
                          << agent::plugin::kMaxMessageBytes << "\n";
                return r;
            }

            // Park the pending entry BEFORE sending so a fast Vault can't reply
            // before we're ready to match it.
            auto pending = std::make_shared<Pending>();
            pending->session_id = target_session;
            {
                std::lock_guard<std::mutex> lk(mu_);
                pending_[mid] = pending;
            }

            PluginClient::SendTextResult send_outcome;
            if (send_text_)
            {
                send_outcome = send_text_(
                    target_session, envelope_json, mid,
                    std::chrono::seconds(15));
            }
            else if (client_)
            {
                // Relay hold time for THIS envelope. The daemon's default is 2h,
                // which is right for a phone that may be offline but wrong for a
                // request whose caller stops waiting after `ttl`: a reply that
                // arrives later has no waiter left and is pure relay garbage.
                // Expire it with the call instead (plus the same relay slack the
                // envelope ttl carries), capped so a bug can't ask for 2h.
                const std::uint64_t relay_hold_s = std::min<std::uint64_t>(
                    kMaxEnvelopeRelayTtlSeconds,
                    (envelope_ttl_seconds ? envelope_ttl_seconds
                                          : cfg_.default_ttl_seconds) +
                        15u);
                send_outcome = client_->send_text(
                    target_session, envelope_json, mid,
                    std::chrono::seconds(15), /*suppress_push=*/false,
                    /*image_b64=*/{}, /*image_type=*/{},
                    /*expires_at=*/now_unix_seconds() + relay_hold_s);
            }
            else
            {
                send_outcome.error = "connection_lost";
            }

            if (!send_outcome.ok)
            {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    pending_.erase(mid);
                }
                r.error = send_outcome.error.empty() ? "send_failed"
                                                     : send_outcome.error;
                return r;
            }

            // Wait for the Vault's reply Deliver, which the deliver_hook routes
            // back to this Pending via on_vault_deliver.
            {
                std::unique_lock<std::mutex> lk(mu_);
                const bool done = cv_.wait_for(lk, timeout, [&]
                                               { return pending->done; });
                pending_.erase(mid);
                if (!done)
                {
                    r.error = "reply_timeout";
                    return r;
                }
            }
            return pending->result;
        };

        CallResult first = send_once(payload_json, /*reply_to=*/"");

        // Approval round-trip. When the request is approval-gated, the
        // receptacle's first reply is NOT the handler result — it is a
        // pending-approval challenge minting a single-use confirm_token and
        // instructing us to "resubmit the same envelope with reply_to set to
        // this confirm_token to execute the request". User consent is already
        // established one layer up (the Analyst only invokes vault_watch after
        // the phone taps Approve), so the bridge completes the handshake here:
        // we resubmit with reply_to = minted token and patch the payload's
        // confirm_token to match, which is what the handler's defence-in-depth
        // check requires. Note the challenge reply has capability "approval"
        // (not "<cap>.error"), so first.ok is true — we must detect the
        // pending_approval body explicitly, not rely on first.ok.
        if (requires_user_approval && first.ok)
        {
            const std::string token = pending_approval_token(first.response_json);
            if (!token.empty())
            {
                LogLine() << "[vault_client] approval round-trip: capability="
                          << capability << " resubmitting with minted confirm_token\n";
                const std::string resubmit = patch_confirm_token(payload_json, token);
                return send_once(resubmit, /*reply_to=*/token);
            }
        }

        return first;
    }

    void VaultClient::fail_pending_on_session(const std::string &session_id,
                                              const std::string &error)
    {
        std::size_t failed = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (auto &[message_id, pending] : pending_)
            {
                (void)message_id;
                if (!pending || pending->done)
                    continue;
                if (pending->session_id != session_id)
                    continue;
                pending->result.ok = false;
                pending->result.error = error;
                pending->done = true;
                ++failed;
            }
        }
        if (failed > 0)
        {
            cv_.notify_all();
            LogLine() << "[analyst] failed " << failed
                      << " in-flight call(s) on session "
                      << session_id.substr(0, 8) << "... reason=" << error << "\n";
        }
    }

    PluginClient::DeliverHookResult VaultClient::on_vault_deliver(
        const plug::DeliverEvent &d)
    {
        // Only intercept Delivers on an explicitly configured envelope session.
        // Correlation remains global because message ids are process-unique.
        if (!bound_session_ids_.contains(d.session_id))
        {
            return PluginClient::DeliverHookResult::pass();
        }

        // Parse the envelope. JSON-only in MVP — the receptacle defaults to
        // JSON for replies (envelope.h: encode_json is the default).
        if (d.text.empty())
        {
            // Empty Delivers can appear if the daemon ever ships an ack-only.
            // Nothing to match; consume so the slot is released.
            LogLine() << "[analyst] empty Vault Deliver ignored\n";
            return PluginClient::DeliverHookResult::ack();
        }

        json env;
        try
        {
            env = json::parse(d.text);
        }
        catch (const std::exception &)
        {
            // Not an envelope. On a bound envelope session no human is typing, so
            // the only other writer is the peer's DAEMON reporting out of band —
            // e.g. "Plugin '<id>' is bound to this session but not currently
            // running" while the receptacle restarts, or its queue-full notice.
            // Those never carry a reply_to, so every call parked on this session
            // would otherwise wait out its full timeout for a reply that is never
            // coming. Fail them now, and log the text (not the parser's
            // complaint about byte 1) so the cause is readable.
            fail_pending_on_session(d.session_id, "peer_daemon_notice");
            if (peer_down_handler_)
                peer_down_handler_(d.session_id);
            std::string snippet = d.text.substr(0, 200);
            for (char &c : snippet)
            {
                if (c == '\n' || c == '\r')
                    c = ' ';
            }
            LogLine() << "[analyst] non-envelope text on envelope session "
                      << d.session_id.substr(0, 8) << "...: " << snippet
                      << (d.text.size() > 200 ? "…" : "") << "\n";
            return PluginClient::DeliverHookResult::ack();
        }

        if (d.session_id == cfg_.vault_session_id &&
            handle_unsolicited_alert(env))
        {
            return PluginClient::DeliverHookResult::ack();
        }

        if (env.is_object() && !env.contains("reply_to") &&
            env.value("capability", std::string{}) ==
                "mcp.server_request")
        {
            std::string payload_json;
            if (env.contains("payload") && env["payload"].is_string())
            {
                if (auto raw = util::base64_decode(env["payload"].get<std::string>()))
                    payload_json.assign(raw->begin(), raw->end());
            }
            std::string response;
            if (sampling_responder_)
            {
                response = sampling_responder_->respond(d.session_id,
                                                        payload_json);
            }
            else
            {
                response =
                    R"({"jsonrpc":"2.0","id":null,"error":{"code":-32000,"message":"Y sampling responder is not configured"}})";
            }
            const std::string reply_id = mint_message_id();
            const std::string reply_to =
                env.value("message_id", std::string{});
            if (reply_to.empty())
                return PluginClient::DeliverHookResult::ack();
            const std::string wire = build_envelope(
                reply_id, "mcp.server_request", response,
                cfg_.default_ttl_seconds,
                /*requires_user_approval=*/false,
                /*allowed_tools=*/{}, reply_to);
            return PluginClient::DeliverHookResult::reply(wire);
        }

        if (!env.is_object() || !env.contains("reply_to") ||
            !env["reply_to"].is_string())
        {
            // Consume: this Deliver landed on a bound envelope session, so it is
            // never a user turn. Passing it through would hand a raw envelope to
            // the skill router as if the operator had typed it.
            LogLine() << "[analyst] Vault reply missing reply_to\n";
            return PluginClient::DeliverHookResult::ack();
        }
        const std::string reply_to = env["reply_to"].get<std::string>();

        std::shared_ptr<Pending> p;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = pending_.find(reply_to);
            if (it == pending_.end())
            {
                LogLine() << "[analyst] no waiter for Vault reply_to=" << reply_to << "\n";
                return PluginClient::DeliverHookResult::ack();
            }
            p = it->second;
        }
        if (p->session_id != d.session_id)
        {
            LogLine() << "[analyst] Vault reply arrived on the wrong session"
                      << " reply_to=" << reply_to << "\n";
            return PluginClient::DeliverHookResult::ack();
        }

        // Decode the payload. JSON-RPC response (for mcp.call) or the native
        // handler's return body (for custom.*). Either way, we surface it as
        // a JSON string to the LLM.
        std::string response_json;
        if (env.contains("payload") && env["payload"].is_string())
        {
            const auto raw = util::base64_decode(env["payload"].get<std::string>());
            if (!raw)
            {
                std::lock_guard<std::mutex> lk(mu_);
                p->result.error = "envelope_invalid";
                p->done = true;
                cv_.notify_all();
                return PluginClient::DeliverHookResult::ack();
            }
            response_json.assign(raw->begin(), raw->end());
        }
        else
        {
            // No payload at all — treat as an empty success body.
            response_json = "{}";
        }

        // Distinguish receptacle-side rejection from happy path: the receptacle
        // sets capability="<cap>.error" on rejects.
        const std::string cap = env.value("capability", "");
        bool is_error = cap.size() >= 6 &&
                        cap.compare(cap.size() - 6, 6, ".error") == 0;

        {
            std::lock_guard<std::mutex> lk(mu_);
            p->result.ok = !is_error;
            p->result.response_json = std::move(response_json);
            if (is_error)
                p->result.error = "vault_rejected";
            p->done = true;
            cv_.notify_all();
        }
        return PluginClient::DeliverHookResult::ack();
    }

    namespace
    {

        // The alert body out of a `custom.alert` envelope.
        //
        // Canonical y-agent/1 JSON puts `payload` in as BASE64 of the body bytes, so
        // that is what we read first. Older watch_eval_mcp builds inlined the body as
        // a nested JSON object instead; that form is still accepted so a Vault and an
        // Analyst can be upgraded independently. (Same shape of compatibility branch
        // the mobile clients keep for v2-binary vs legacy base64 attachments.)
        json alert_body(const json &env)
        {
            if (!env.is_object() || !env.contains("payload"))
                return json::object();
            const json &p = env["payload"];
            if (p.is_string())
            {
                const auto raw = util::base64_decode(p.get<std::string>());
                if (!raw)
                    return json::object();
                const json body = json::parse(raw->begin(), raw->end(), nullptr,
                                              /*allow_exceptions=*/false);
                return body.is_object() ? body : json::object();
            }
            if (p.is_object())
                return p; // legacy inline form
            return json::object();
        }

    } // namespace

    bool VaultClient::handle_unsolicited_alert(const json &env)
    {
        if (!env.is_object() || env.value("capability", "") != "custom.alert")
        {
            return false;
        }
        const json payload = alert_body(env);
        const std::string watch_id = payload.value("watch_id", std::string{});
        std::string target_session = payload.value("notify_session_id", std::string{});

        if (target_session.empty() || target_session == cfg_.vault_session_id)
        {
            std::lock_guard<std::mutex> lk(route_mu_);
            auto it = watch_routes_.find(watch_id);
            if (it != watch_routes_.end())
                target_session = it->second.session_id;
        }

        if (target_session.empty() || target_session == cfg_.vault_session_id)
        {
            LogLine() << "[analyst] custom.alert has no user-session route"
                      << (watch_id.empty() ? "" : (" watch_id=" + watch_id))
                      << "\n";
            return true;
        }

        // Push policy (two-daemon Analyst↔Vault topology):
        //   Vault evaluator SendText lands on the Analyst↔Vault session. That
        //   peer is the Analyst bridge (desktop) — typically no push token — so
        //   the Vault send does not wake the phone. This forward is the message
        //   the phone actually sees, so we leave suppress_push=false to fire the
        //   phone wake-up. (suppress_push=true would silently drop the only push.)
        PluginClient::SendTextResult r;
        if (send_text_)
        {
            r = send_text_(target_session, render_alert_text(env), /*message_id=*/{},
                           std::chrono::seconds(30));
        }
        else if (client_)
        {
            r = client_->send_text(target_session,
                                   render_alert_text(env),
                                   /*message_id=*/{},
                                   /*timeout=*/std::chrono::seconds(30),
                                   /*suppress_push=*/false);
        }
        else
        {
            r.error = "no_plugin_client";
        }
        if (!r.ok)
        {
            LogLine() << "[analyst] custom.alert forward failed: "
                      << (r.error.empty() ? "<no-error>" : r.error)
                      << " (watch_id=" << (watch_id.empty() ? "<none>" : watch_id)
                      << ", session=" << target_session.substr(0, 8) << "...)\n";
        }
        else
        {
            LogLine() << "[analyst] custom.alert forwarded"
                      << " watch_id=" << (watch_id.empty() ? "<none>" : watch_id)
                      << " session=" << target_session.substr(0, 8) << "...\n";
        }
        return true;
    }

    namespace
    {
        // Audit H24: alert payloads originate from external MCP servers (vault.*
        // tools running market_mcp / watch_eval_mcp under the receptacle). A
        // compromised or attacker-influenced upstream can return a payload whose
        // `symbol`, `direction`, or `triggered_at` field embeds newlines, `[[`,
        // or a leading `>` — any of which the iOS renderer interprets specially
        // (priority chip, approval button, blockquote). Render this BEFORE
        // interpolating into the "> PRIORITY: high\n..." template.
        //
        // Cap to 24 chars to keep alerts short and to bound damage from a payload
        // that smuggles huge strings. Symbols are real-world tickers ("BTC",
        // "GOOGL", "BRK.B"); directions are "above"/"below"; triggered_at is an
        // ISO-8601 timestamp — none legitimately exceed 24 chars.
        std::string sanitize_label(const std::string &in)
        {
            std::string out;
            out.reserve(in.size());
            bool prev_open_bracket = false;
            for (char c : in)
            {
                if (out.size() >= 24)
                    break;
                // Drop any control char (including \n / \r / \t) — these would
                // both reflow the message and let an attacker start a new line
                // that begins with `>` or `[[`.
                if (static_cast<unsigned char>(c) < 0x20)
                    continue;
                // Drop `>` so a label can't smuggle a fresh `> PRIORITY:` line.
                if (c == '>')
                    continue;
                // Collapse `[[` to a single `[` so `[[approve:...]]` markers
                // can't be reconstructed inside a sanitized label.
                if (c == '[' && prev_open_bracket)
                    continue;
                prev_open_bracket = (c == '[');
                out.push_back(c);
            }
            return out;
        }
    } // namespace

    std::string VaultClient::render_alert_text(const json &env) const
    {
        const json payload = alert_body(env);
        const json condition = (payload.contains("condition") &&
                                payload["condition"].is_object())
                                   ? payload["condition"]
                                   : json::object();
        const json snapshot = (payload.contains("snapshot_ref") &&
                               payload["snapshot_ref"].is_object())
                                  ? payload["snapshot_ref"]
                                  : json::object();

        // Audit H24: every string sourced from `payload` is sanitized before
        // being interpolated into the alert template — see sanitize_label.
        const std::string symbol = sanitize_label(
            payload.value("symbol", std::string{"Market"}));
        const std::string triggered_at = sanitize_label(
            payload.value("triggered_at", std::string{}));
        const std::string kind = condition.value("kind", std::string{});

        // Magnitude-aware precision: fixed 2 decimals truncates sub-dollar
        // coins (e.g. DOGE 0.000834 → "0.00"). Widen precision for small values
        // so they remain legible without exploding precision on BTC-class prices.
        auto money = [](double value)
        {
            const double abs_val = std::fabs(value);
            int precision;
            if (abs_val == 0.0 || abs_val >= 1.0)
                precision = 2;
            else if (abs_val >= 0.01)
                precision = 4;
            else if (abs_val >= 0.0001)
                precision = 6;
            else
                precision = 8;
            std::ostringstream os;
            os << std::fixed << std::setprecision(precision) << value;
            return os.str();
        };
        auto signed_money = [&](double value)
        {
            std::ostringstream os;
            os << (value >= 0 ? "+" : "-") << "$" << money(std::abs(value));
            return os.str();
        };

        std::ostringstream out;
        out << "> PRIORITY: high\n\n";
        out << symbol << " watch triggered";
        if (!triggered_at.empty())
            out << " at " << triggered_at;
        out << ".";

        if (kind == "price_delta")
        {
            const double price = snapshot.value("price", 0.0);
            const double anchor = snapshot.value("anchor", 0.0);
            const double delta = snapshot.value("delta", 0.0);
            const double magnitude = snapshot.value("magnitude", 0.0);
            out << "\nPrice: $" << money(price)
                << " (move " << signed_money(delta)
                << " from $" << money(anchor)
                << "; threshold $" << money(magnitude) << ").";
        }
        else if (kind == "price_breaks")
        {
            const double price = snapshot.value("price", 0.0);
            const double threshold = snapshot.value("threshold", 0.0);
            // Audit H24: direction is interpolated into the visible alert text;
            // a malicious upstream could otherwise inject a marker here.
            const std::string direction = sanitize_label(
                snapshot.value("direction", std::string{}));
            out << "\nPrice: $" << money(price)
                << " (" << direction << " $" << money(threshold) << ").";
        }
        else if (kind == "volatility_spike")
        {
            const double price = snapshot.value("last_price", 0.0);
            const double z = snapshot.value("z_score", 0.0);
            const double sigma = snapshot.value("sigma_threshold", 0.0);
            out << "\nPrice: $" << money(price)
                << " (z-score " << std::fixed << std::setprecision(2) << z
                << "; threshold " << sigma << " sigma).";
        }

        return out.str();
    }
} // namespace y_llm_bridge
