// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PluginClient implementation. Forked from y-llm-bridge's plugin_client.cpp
// — same threading model, same reconnect contract — but specialised for the
// receptacle: the dispatch path runs the CapabilityRouter instead of a
// Skill registry, and AuditRecords flow out as plugin Event frames.
#include "y_agent_receptacle/plugin_client.h"

#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/router.h"

#include "agent/plugin_ipc.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <utility>

namespace y_agent_receptacle
{
    namespace plug = agent::plugin;
    // Framing, socket location: shared SDK surface (agent/plugin_ipc.h).
    namespace ipc = agent::plugin::ipc;

    namespace
    {
        // A frame write that the daemon does not drain within this time
        // fails instead of blocking with write_mu_ held (stop() and
        // shutdown_connection need it too). The bridge uses the same.
        constexpr auto kSocketWriteTimeout = std::chrono::seconds(5);

        // Byte-truncating a y-agent/1 JSON/CBOR envelope yields an undecodable
        // body on the peer. When a reply (or proactive SendText) exceeds the
        // frame soft-cap, replace it with a small, well-formed error envelope
        // that preserves correlation fields when the oversized wire still
        // decodes.
        std::string make_reply_too_large_wire(const std::uint8_t *data,
                                              std::size_t len)
        {
            Envelope err;
            err.protocol = std::string(kProtocol);
            err.content_type = std::string(kContentTypeJson);
            err.capability = "error";
            err.message_id = "receptacle.reply_too_large";

            const WireFormat fmt = detect_wire_format(data, len);
            if (auto orig = decode(data, len))
            {
                if (!orig->reply_to.empty())
                {
                    err.reply_to = orig->reply_to;
                }
                else if (!orig->message_id.empty())
                {
                    err.reply_to = orig->message_id;
                }
                if (!orig->message_id.empty())
                {
                    err.message_id = orig->message_id;
                }
                if (!orig->capability.empty())
                {
                    std::string cap = orig->capability;
                    const auto dot = cap.rfind('.');
                    if (dot != std::string::npos)
                    {
                        const auto suffix = cap.substr(dot + 1);
                        if (suffix == "result" || suffix == "error" ||
                            suffix == "approval" || suffix == "pending_approval")
                        {
                            cap = cap.substr(0, dot) + ".error";
                        }
                        else
                        {
                            cap += ".error";
                        }
                    }
                    else
                    {
                        cap += ".error";
                    }
                    err.capability = std::move(cap);
                }
            }

            static constexpr char kBody[] =
                R"({"error":"reply_too_large","detail":"reply exceeded maximum message size"})";
            err.payload.assign(kBody, kBody + sizeof(kBody) - 1);

            if (fmt == WireFormat::Cbor)
            {
                auto wire = encode_cbor(err);
                return std::string(wire.begin(), wire.end());
            }
            return encode_json(err);
        }
    } // namespace

    // ---------------------------------------------------------------------------
    // default_socket: the SDK's resolution order, which is also the daemon's.
    // Kept as a member so callers (main.cpp, config) have one obvious entry point.
    // ---------------------------------------------------------------------------

    std::string PluginClient::default_socket()
    {
        return ipc::default_socket_path();
    }

    PluginClient::PluginClient(Config cfg, std::shared_ptr<CapabilityRouter> router)
        : cfg_(std::move(cfg)), router_(std::move(router))
    {
        if (cfg_.socket_path.empty())
            cfg_.socket_path = default_socket();
    }

    void PluginClient::set_pre_lane_deliver_hook(
        PreLaneDeliverHook hook)
    {
        pre_lane_deliver_hook_ = std::move(hook);
    }

    PluginClient::~PluginClient() { stop(); }

    bool PluginClient::start()
    {
        if (!router_)
            return false;
        if (started_.exchange(true))
            return false;
        running_.store(true);
        worker_ = std::thread([this]
                              { worker_loop(); });
        reaper_thread_ = std::thread([this]
                                     { reap_idle_lanes_loop(); });
        return true;
    }

    void PluginClient::stop()
    {
        if (!running_.exchange(false))
        {
            if (worker_.joinable())
                worker_.join();
            if (reaper_thread_.joinable())
                reaper_thread_.join();
            stop_session_lanes();
            return;
        }
        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> lk(conn_mu_);
            conn = current_conn_;
        }
        if (conn && conn->alive.load())
        {
            plug::Frame f;
            f.kind = plug::Kind::Unregister;
            f.correlation_id = next_corr_id();
            plug::UnregisterRequest body;
            body.reason = "shutting_down";
            f.payload = std::move(body);
            (void)send_frame(conn, f);
            conn->alive.store(false);
            fail_all_pending_reply_acks("connection shutting down");
            fail_all_pending_send_acks("connection shutting down");
            shutdown_connection(conn);
        }
        {
            std::lock_guard<std::mutex> lk(shutdown_mu_);
            shutdown_cv_.notify_all();
        }
        if (worker_.joinable())
            worker_.join();
        if (reaper_thread_.joinable())
            reaper_thread_.join();
        stop_session_lanes();
    }

    void PluginClient::worker_loop()
    {
        std::size_t consecutive_failures = 0;
        while (running_.load())
        {
            const int fd = connect_and_register();
            if (fd < 0)
            {
                ++consecutive_failures;
                const auto delay = backoff_for(consecutive_failures);
                std::cerr << "[receptacle] connect/register failed; sleeping "
                          << delay.count() << " ms before retry\n";
                if (wait_or_shutdown(delay))
                    return;
                continue;
            }
            consecutive_failures = 0;
            auto conn = std::make_shared<ConnectionState>();
            conn->fd = fd;
            {
                std::lock_guard<std::mutex> lk(conn_mu_);
                current_conn_ = conn;
            }
            conn_fd_.store(fd);
            run_session(conn);
            conn->alive.store(false);
            cancel_work_for_connection(conn);
            fail_all_pending_reply_acks("connection closed before ReplyAck");
            fail_all_pending_send_acks("connection closed before SendTextAck");
            {
                std::lock_guard<std::mutex> lk(conn_mu_);
                if (current_conn_.get() == conn.get())
                    current_conn_.reset();
            }
            close_connection(conn);
            conn_fd_.store(-1);
            if (!running_.load())
                return;
            if (wait_or_shutdown(cfg_.reconnect_initial))
                return;
        }
    }

    int PluginClient::connect_and_register()
    {
        // The helper's message is "connect(<path>): <reason>", or names the
        // step that failed (a path too long for sun_path, for one).
        std::string connect_error;
        const int fd = ipc::connect_unix(cfg_.socket_path, &connect_error);
        if (fd < 0)
        {
            std::cerr << "[receptacle] " << connect_error << "\n";
            return -1;
        }
        ipc::disable_sigpipe(fd);

        plug::Frame reg;
        reg.kind = plug::Kind::Register;
        reg.correlation_id = next_corr_id();
        plug::RegisterRequest body;
        body.plugin_id = cfg_.plugin_id;
        body.plugin_token = cfg_.plugin_token;
        body.protocol_v = plug::kProtocolVersion;
        body.sdk_name = cfg_.sdk_name;
        body.sdk_version = cfg_.sdk_version;
        body.capabilities = cfg_.capabilities;
        body.skills = router_->skill_descriptors();
        reg.payload = std::move(body);

        if (!send_frame(fd, reg))
        {
            std::cerr << "[receptacle] failed to send Register\n";
            ipc::close_socket(fd);
            return -1;
        }
        (void)ipc::set_recv_timeout(fd, cfg_.register_timeout);
        std::vector<std::uint8_t> bytes;
        const int rc = ipc::read_frame(fd, bytes);
        if (rc <= 0)
        {
            std::cerr << "[receptacle] no RegisterAck (rc=" << rc << ")\n";
            ipc::close_socket(fd);
            return -1;
        }
        auto ack = plug::decode(bytes.data(), bytes.size());
        if (!ack)
        {
            std::cerr << "[receptacle] malformed RegisterAck\n";
            ipc::close_socket(fd);
            return -1;
        }
        if (ack->kind == plug::Kind::Error)
        {
            if (const auto *e = std::get_if<plug::ErrorResponse>(&ack->payload))
            {
                std::cerr << "[receptacle] Register rejected: code=" << e->code
                          << " message=" << e->message << "\n";
            }
            ipc::close_socket(fd);
            return -1;
        }
        if (ack->kind != plug::Kind::RegisterAck)
        {
            std::cerr << "[receptacle] expected RegisterAck, got kind="
                      << static_cast<int>(ack->kind) << "\n";
            ipc::close_socket(fd);
            return -1;
        }
        if (const auto *a = std::get_if<plug::RegisterAck>(&ack->payload))
        {
            std::cerr << "[receptacle] registered with daemon " << a->agent_version
                      << " (plugin_id=" << a->plugin_id << ", "
                      << a->bound_sessions.size() << " bound sessions)\n";
        }
        (void)ipc::set_recv_timeout(fd, std::chrono::milliseconds(0));
        registrations_.fetch_add(1);
        return fd;
    }

    void PluginClient::run_session(std::shared_ptr<ConnectionState> conn)
    {
        if (!conn || conn->fd < 0)
            return;
        const int fd = conn->fd;
        (void)ipc::set_recv_timeout(fd, cfg_.heartbeat_interval);

        ipc::FrameReader reader;
        while (running_.load())
        {
            std::vector<std::uint8_t> bytes;
            const int rc = reader.read(fd, bytes);
            if (rc == 0)
            {
                std::cerr << "[receptacle] daemon closed the connection\n";
                return;
            }
            if (rc < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    plug::Frame hb;
                    hb.kind = plug::Kind::Heartbeat;
                    hb.correlation_id = next_corr_id();
                    hb.payload = plug::HeartbeatRequest{};
                    if (!send_frame(conn, hb))
                    {
                        std::cerr << "[receptacle] heartbeat write failed\n";
                        return;
                    }
                    heartbeats_sent_.fetch_add(1);
                    continue;
                }
                std::cerr << "[receptacle] read error: " << std::strerror(errno) << "\n";
                return;
            }
            auto frame = plug::decode(bytes.data(), bytes.size());
            if (!frame)
            {
                std::cerr << "[receptacle] malformed frame from daemon\n";
                return;
            }
            switch (frame->kind)
            {
            case plug::Kind::HeartbeatAck:
                break;
            case plug::Kind::ReplyAck:
                (void)complete_reply_ack(frame->correlation_id, true);
                break;
            case plug::Kind::SendTextAck:
                if (const auto *a = std::get_if<plug::SendTextAck>(&frame->payload))
                {
                    (void)complete_send_ack(frame->correlation_id,
                                            a->delivered, a->error);
                }
                else
                {
                    (void)complete_send_ack(frame->correlation_id, false,
                                            "malformed_ack");
                }
                break;
            case plug::Kind::Deliver:
                if (const auto *d = std::get_if<plug::DeliverEvent>(&frame->payload))
                {
                    dispatch_deliver(conn, *d);
                }
                break;
            case plug::Kind::DeliverCancel:
                if (const auto *c = std::get_if<plug::DeliverCancelEvent>(&frame->payload))
                {
                    cancel_in_flight(c->session_id, c->message_id);
                }
                break;
            case plug::Kind::BindNotice:
            case plug::Kind::UnbindNotice:
                // Informational — the receptacle holds no per-binding state.
                break;
            case plug::Kind::Error:
            {
                std::string message;
                if (const auto *e = std::get_if<plug::ErrorResponse>(&frame->payload))
                {
                    message = e->message;
                }
                if (complete_reply_ack(frame->correlation_id, false, message))
                    break;
                if (complete_send_ack(frame->correlation_id, false, message))
                    break;
                std::cerr << "[receptacle] daemon Error: " << message << "\n";
                break;
            }
            case plug::Kind::UnregisterAck:
                break;
            default:
                // Unknown kinds are tolerated.
                break;
            }
        }
    }

    // ---------------------------------------------------------------------------
    // Dispatch path — per-session lanes mirror the llm_bridge implementation.
    // ---------------------------------------------------------------------------

    void PluginClient::dispatch_deliver(std::shared_ptr<ConnectionState> conn,
                                        plug::DeliverEvent d)
    {
        if (pre_lane_deliver_hook_ && pre_lane_deliver_hook_(d))
        {
            plug::ReplyTextRequest acknowledgement;
            acknowledgement.message_id = d.message_id;
            acknowledgement.session_id = d.session_id;
            acknowledgement.acknowledged = true;
            plug::Frame frame;
            frame.kind = plug::Kind::ReplyText;
            frame.correlation_id = next_corr_id();
            frame.payload = std::move(acknowledgement);
            (void)send_frame(conn, frame);
            return;
        }

        const std::string lane_id =
            d.session_id.empty() ? std::string{"(no-session)"} : d.session_id;
        std::shared_ptr<SessionLane> lane;
        std::shared_ptr<SessionLane> reaped;
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        bool overloaded = false;
        bool lane_stopping = false;
        bool lane_unavailable = false;
        {
            std::lock_guard<std::mutex> lk(session_lanes_mu_);
            auto it = session_lanes_.find(lane_id);
            if (it != session_lanes_.end() && it->second->self_reaped.load())
            {
                reaped = it->second;
                session_lanes_.erase(it);
                it = session_lanes_.end();
            }
            if (it == session_lanes_.end())
            {
                lane = std::make_shared<SessionLane>(lane_id);
                session_lanes_.emplace(lane_id, lane);
                const std::size_t workers = lane_worker_count();
                lane->threads.reserve(workers);
                try
                {
                    for (std::size_t i = 0; i < workers; ++i)
                    {
                        lane->threads.emplace_back(
                            [this, raw = lane.get()]
                            { session_lane_loop(raw); });
                    }
                }
                catch (...)
                {
                    // A spawn failed (std::system_error under thread/resource
                    // exhaustion, or bad_alloc). Stop the workers that DID start
                    // before dropping the lane, or their loops would dangle.
                    //
                    // Do NOT rethrow: dispatch_deliver runs on the protocol
                    // thread, whose std::thread body has no handler, so an
                    // escaping exception would call std::terminate and take the
                    // whole receptacle down over one session's lane. Degrade to
                    // a definite error reply instead (see below), which also
                    // releases the daemon's in-flight slot for this Deliver.
                    {
                        std::lock_guard<std::mutex> lane_lk(lane->mu);
                        lane->stopping = true;
                    }
                    lane->cv.notify_all();
                    join_lane_threads(*lane);
                    session_lanes_.erase(lane_id);
                    std::cerr << "[receptacle] session lane '" << lane_id
                              << "' could not start " << workers
                              << " worker(s); rejecting deliver id="
                              << d.message_id << "\n";
                    lane_unavailable = true;
                }
            }
            else
            {
                lane = it->second;
            }

            if (!lane_unavailable)
            {
                std::lock_guard<std::mutex> lane_lk(lane->mu);
                if (lane->stopping)
                {
                    lane_stopping = true;
                }
                else if (lane->queue.size() >= kMaxPendingPerSessionLane)
                {
                    overloaded = true;
                }
                else
                {
                    lane->cancel_by_msg_id[d.message_id] = cancel;
                    lane->queue.push_back(SessionLane::Item{conn, std::move(d), cancel});
                    lane->last_activity = std::chrono::steady_clock::now();
                }
            }
        }
        if (reaped)
            join_lane_threads(*reaped);
        if (lane_stopping)
            return;

        if (lane_unavailable)
        {
            plug::ReplyTextRequest body;
            body.message_id = d.message_id;
            body.session_id = d.session_id;
            body.text = "y-agent-receptacle: could not start a worker for "
                        "this session — the host is out of thread resources";
            plug::Frame f;
            f.kind = plug::Kind::ReplyText;
            f.correlation_id = next_corr_id();
            f.payload = std::move(body);
            (void)send_frame(conn, f);
            return;
        }

        if (overloaded)
        {
            plug::ReplyTextRequest body;
            body.message_id = d.message_id;
            body.session_id = d.session_id;
            body.text = "y-agent-receptacle: too many pending requests on this "
                        "session — please wait for the previous reply";
            plug::Frame f;
            f.kind = plug::Kind::ReplyText;
            f.correlation_id = next_corr_id();
            f.payload = std::move(body);
            (void)send_frame(conn, f);
            return;
        }
        lane->cv.notify_one();
    }

    void PluginClient::process_deliver(std::shared_ptr<ConnectionState> conn,
                                       const plug::DeliverEvent &d,
                                       const std::shared_ptr<std::atomic<bool>> &cancel)
    {
        CallContext ctx;
        ctx.session_id = d.session_id;
        ctx.peer_device_hash = d.peer_device_hash;
        // Unit conversion: the daemon's DeliverEvent carries `received_at` and
        // `expires_at` as Unix seconds, while CallContext / PolicyEngine work
        // in milliseconds (see capability_handler.h:37-40, the trailing `_ms`).
        // Assigning the seconds-valued fields directly made every message look
        // ~57 years expired — PolicyEngine immediately denied with
        // {"error":"expired","detail":"message_expired (now_ms=… > "
        // "expires_at_ms=…)"}. Multiply by 1000 to lift seconds → ms.
        ctx.received_at_ms = static_cast<std::uint64_t>(d.received_at) * 1000ull;
        ctx.expires_at_ms = static_cast<std::uint64_t>(d.expires_at) * 1000ull;
        ctx.cancel = cancel;

        // The envelope rides as the Deliver body. Two cases:
        //   1. Free-text (session bound to receptacle without --skill): text IS
        //      the envelope bytes.
        //   2. Slash-command (peer typed `/<cap> <envelope>`): command_args is
        //      the envelope bytes, command_name is the capability label
        //      (e.g. "echo"). The envelope's own capability field still
        //      decides dispatch — the daemon's router skill name is just a
        //      pre-filter so the right plugin gets the Deliver.
        std::string_view envelope_view = d.command_args.empty()
                                             ? std::string_view(d.text)
                                             : std::string_view(d.command_args);

        // Pre-filter: if the wire format isn't recognisable as JSON or CBOR
        // (e.g. the daemon's post-pair welcome "Y Agent X.Y paired.\n…",
        // accidental human chat, a stray protocol command), don't dispatch.
        // Two reasons:
        //   1. The router would log a WARN audit per such Deliver. Welcomes
        //      and stray text are NOT failed capability calls — they're
        //      not-for-us messages and shouldn't pollute the audit stream.
        //   2. The router would synthesise a reject envelope and ship it
        //      back. The peer (the Analyst's bridge) then receives a Deliver
        //      it can't match to a pending tool call, replies ack-only, and
        //      we're done — but it's noise that's avoidable here.
        // We still ack so the daemon's in-flight slot is released. We use
        // ReplyText{acknowledged=true, text=""} so NO peer message goes back
        // (mirrors the analyst-side ping-pong-breaker).
        const auto fmt = detect_wire_format(
            reinterpret_cast<const std::uint8_t *>(envelope_view.data()),
            envelope_view.size());
        if (fmt == WireFormat::Unknown)
        {
            std::cerr << "[receptacle] non-envelope text on session "
                      << d.session_id.substr(0, 8) << "... ("
                      << envelope_view.size()
                      << " bytes) — silently consumed\n";
            // Build an ack-only ReplyText directly: text empty,
            // acknowledged=true. The daemon's send_plugin_reply skips the
            // peer send for acknowledged=true (release-only) but still
            // releases the in-flight slot.
            if (conn && conn->alive.load())
            {
                plug::ReplyTextRequest body;
                body.message_id = d.message_id;
                body.session_id = d.session_id;
                body.acknowledged = true;
                plug::Frame frame;
                frame.kind = plug::Kind::ReplyText;
                frame.correlation_id = next_corr_id();
                frame.payload = std::move(body);
                (void)send_frame(conn, frame);
            }
            return;
        }

        auto outcome = router_->dispatch(envelope_view, ctx);

        (void)send_reply(conn, d.session_id, d.message_id, outcome.reply_wire,
                         envelope_relay_expiry());
    }

    void PluginClient::session_lane_loop(SessionLane *lane)
    {
        using namespace std::chrono;
        while (true)
        {
            SessionLane::Item item;
            bool have_item = false;
            {
                std::unique_lock<std::mutex> lk(lane->mu);
                lane->cv.wait_for(lk, kSessionLaneReapInterval, [lane]
                                  { return lane->stopping || !lane->queue.empty(); });
                if (lane->stopping && lane->queue.empty())
                    return;
                if (lane->queue.empty())
                {
                    // Idle self-reap. Only when NO sibling worker is mid-
                    // process_deliver (active set empty) — otherwise a long
                    // tool call on one worker would let another declare the
                    // lane dead under it. `stopping` makes the decision
                    // collective: every sibling wakes, sees stopping + empty
                    // queue, and exits, so the reaper can join all threads
                    // without blocking on a live worker.
                    if (lane->active_by_msg_id.empty() &&
                        steady_clock::now() - lane->last_activity >=
                            kSessionLaneIdleTimeout)
                    {
                        lane->stopping = true;
                        lane->self_reaped.store(true);
                        lk.unlock();
                        lane->cv.notify_all();
                        return;
                    }
                    continue;
                }
                item = std::move(lane->queue.front());
                lane->queue.pop_front();
                lane->last_activity = steady_clock::now();
                lane->active_by_msg_id[item.deliver.message_id] =
                    SessionLane::Active{item.conn, item.cancel};
                have_item = true;
            }
            if (!have_item)
                continue;

            process_deliver(item.conn, item.deliver, item.cancel);
            {
                std::lock_guard<std::mutex> lk(lane->mu);
                lane->cancel_by_msg_id.erase(item.deliver.message_id);
                lane->active_by_msg_id.erase(item.deliver.message_id);
                lane->last_activity = steady_clock::now();
            }
        }
    }

    std::size_t PluginClient::lane_worker_count() const
    {
        return std::clamp<std::size_t>(cfg_.lane_workers, 1,
                                       kMaxPendingPerSessionLane);
    }

    void PluginClient::join_lane_threads(SessionLane &lane)
    {
        for (auto &t : lane.threads)
        {
            if (t.joinable())
                t.join();
        }
    }

    void PluginClient::stop_session_lanes()
    {
        std::vector<std::shared_ptr<SessionLane>> lanes;
        {
            std::lock_guard<std::mutex> lk(session_lanes_mu_);
            lanes.reserve(session_lanes_.size());
            for (auto &[_, lane] : session_lanes_)
                lanes.push_back(lane);
            session_lanes_.clear();
        }
        for (auto &lane : lanes)
        {
            {
                std::lock_guard<std::mutex> lk(lane->mu);
                lane->stopping = true;
                for (auto &[_, tok] : lane->cancel_by_msg_id)
                {
                    if (tok)
                        tok->store(true, std::memory_order_relaxed);
                }
                lane->queue.clear();
            }
            lane->cv.notify_all();
        }
        for (auto &lane : lanes)
        {
            join_lane_threads(*lane);
        }
    }

    void PluginClient::cancel_work_for_connection(
        const std::shared_ptr<ConnectionState> &conn)
    {
        if (!conn)
            return;
        std::lock_guard<std::mutex> lanes_lk(session_lanes_mu_);
        for (auto &[_, lane] : session_lanes_)
        {
            std::lock_guard<std::mutex> lk(lane->mu);
            for (auto &[msg_id, active] : lane->active_by_msg_id)
            {
                auto active_conn = active.conn.lock();
                if (!active_conn || active_conn.get() != conn.get())
                    continue;
                if (active.cancel)
                {
                    active.cancel->store(true, std::memory_order_relaxed);
                }
                auto cit = lane->cancel_by_msg_id.find(msg_id);
                if (cit != lane->cancel_by_msg_id.end() && cit->second)
                {
                    cit->second->store(true, std::memory_order_relaxed);
                }
            }
            for (auto it = lane->queue.begin(); it != lane->queue.end();)
            {
                if (it->conn && it->conn.get() == conn.get())
                {
                    if (it->cancel)
                        it->cancel->store(true, std::memory_order_relaxed);
                    lane->cancel_by_msg_id.erase(it->deliver.message_id);
                    it = lane->queue.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            lane->last_activity = std::chrono::steady_clock::now();
        }
    }

    void PluginClient::cancel_in_flight(const std::string &session_id,
                                        const std::string &message_id)
    {
        if (message_id.empty())
            return;
        const std::string lane_id =
            session_id.empty() ? std::string{"(no-session)"} : session_id;
        std::shared_ptr<SessionLane> lane;
        {
            std::lock_guard<std::mutex> lk(session_lanes_mu_);
            auto it = session_lanes_.find(lane_id);
            if (it == session_lanes_.end())
                return;
            lane = it->second;
        }
        if (!lane || lane->self_reaped.load())
            return;
        std::lock_guard<std::mutex> lk(lane->mu);
        auto cit = lane->cancel_by_msg_id.find(message_id);
        if (cit != lane->cancel_by_msg_id.end() && cit->second)
        {
            cit->second->store(true, std::memory_order_relaxed);
        }
        lane->queue.erase(
            std::remove_if(lane->queue.begin(), lane->queue.end(),
                           [&](const SessionLane::Item &it)
                           {
                               return it.deliver.message_id == message_id;
                           }),
            lane->queue.end());
    }

    void PluginClient::reap_idle_lanes_loop()
    {
        using namespace std::chrono;
        while (running_.load())
        {
            if (wait_or_shutdown(duration_cast<milliseconds>(
                    kSessionLaneReapInterval)))
            {
                return;
            }
            std::vector<std::shared_ptr<SessionLane>> to_join;
            {
                std::lock_guard<std::mutex> lk(session_lanes_mu_);
                for (auto it = session_lanes_.begin(); it != session_lanes_.end();)
                {
                    if (it->second->self_reaped.load())
                    {
                        to_join.push_back(it->second);
                        it = session_lanes_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            for (auto &dead : to_join)
            {
                join_lane_threads(*dead);
            }
        }
    }

    bool PluginClient::send_frame(int fd, const plug::Frame &f)
    {
        auto bytes = plug::encode(f);
        if (bytes.size() > plug::kMaxFrameBytes)
        {
            std::cerr << "[receptacle] refusing to send oversize frame ("
                      << bytes.size() << " bytes)\n";
            return false;
        }
        std::lock_guard<std::mutex> lk(write_mu_);
        return ipc::write_frame_with_timeout(fd, bytes, kSocketWriteTimeout);
    }

    bool PluginClient::send_frame(const std::shared_ptr<ConnectionState> &conn,
                                  const plug::Frame &f)
    {
        auto bytes = plug::encode(f);
        if (bytes.size() > plug::kMaxFrameBytes)
        {
            std::cerr << "[receptacle] refusing to send oversize frame ("
                      << bytes.size() << " bytes)\n";
            return false;
        }
        std::lock_guard<std::mutex> lk(write_mu_);
        if (!conn || conn->fd < 0 || !conn->alive.load())
            return false;
        if (ipc::write_frame_with_timeout(conn->fd, bytes, kSocketWriteTimeout))
            return true;
        // A frame may be half written: nothing more can go on this stream.
        // The reader sees the shutdown and the connection is rebuilt.
        ipc::shutdown_socket(conn->fd);
        return false;
    }

    void PluginClient::shutdown_connection(
        const std::shared_ptr<ConnectionState> &conn)
    {
        if (!conn)
            return;
        std::lock_guard<std::mutex> lk(write_mu_);
        if (conn->fd >= 0)
            ipc::shutdown_socket(conn->fd);
    }

    void PluginClient::close_connection(
        const std::shared_ptr<ConnectionState> &conn)
    {
        if (!conn)
            return;
        std::lock_guard<std::mutex> lk(write_mu_);
        if (conn->fd >= 0)
        {
            ipc::close_socket(conn->fd);
            conn->fd = -1;
        }
    }

    bool PluginClient::send_reply(const std::shared_ptr<ConnectionState> &conn,
                                  const std::string &session_id,
                                  const std::string &message_id,
                                  const std::vector<std::uint8_t> &reply_wire,
                                  std::uint64_t expires_at)
    {
        if (!conn || !conn->alive.load())
            return false;

        plug::ReplyTextRequest body;
        body.message_id = message_id;
        body.session_id = session_id;
        body.expires_at = expires_at;
        // ReplyText.text is std::string but the wire carries bytes — both JSON
        // (UTF-8 text) and CBOR (binary) bytes can live in std::string. The
        // daemon's codec emits the field as a CBOR text string, which is
        // strictly UTF-8 by the spec; CBOR-format envelopes embedded here are
        // a spec-bend that works in practice because Y treats text as opaque
        // bytes. Senders that need formal correctness should base64-wrap CBOR
        // in JSON. JSON-format envelopes (the default) round-trip cleanly.
        body.text.assign(
            reinterpret_cast<const char *>(reply_wire.data()),
            reinterpret_cast<const char *>(reply_wire.data()) + reply_wire.size());

        if (body.text.size() > plug::kMaxMessageBytes)
        {
            // Do not byte-truncate JSON/CBOR — that produces an undecodable
            // envelope. Emit a small y-agent/1 error instead so the peer can
            // correlate and surface a clean failure.
            std::cerr << "[receptacle] reply exceeds kMaxMessageBytes (size="
                      << body.text.size()
                      << "); replacing with reply_too_large error envelope\n";
            body.text = make_reply_too_large_wire(reply_wire.data(),
                                                  reply_wire.size());
        }

        const std::uint64_t correlation_id = next_corr_id();
        {
            std::lock_guard<std::mutex> lk(reply_ack_mu_);
            pending_reply_acks_[correlation_id] = PendingReplyAck{};
        }
        plug::Frame f;
        f.kind = plug::Kind::ReplyText;
        f.correlation_id = correlation_id;
        f.payload = std::move(body);
        if (!send_frame(conn, f))
        {
            std::lock_guard<std::mutex> lk(reply_ack_mu_);
            pending_reply_acks_.erase(correlation_id);
            return false;
        }

        bool acknowledged = false;
        bool timed_out = false;
        std::string error_message;
        {
            std::unique_lock<std::mutex> lk(reply_ack_mu_);
            const bool completed = reply_ack_cv_.wait_for(
                lk,
                cfg_.reply_ack_timeout,
                [this, correlation_id, &conn]
                {
                    const auto it = pending_reply_acks_.find(correlation_id);
                    return it == pending_reply_acks_.end() ||
                           it->second.done ||
                           !running_.load() ||
                           !conn->alive.load();
                });
            const auto it = pending_reply_acks_.find(correlation_id);
            if (it != pending_reply_acks_.end())
            {
                acknowledged = completed && it->second.done && it->second.ok;
                error_message = it->second.error_message;
                pending_reply_acks_.erase(it);
            }
            timed_out = !completed;
        }
        if (!acknowledged)
        {
            if (timed_out)
            {
                std::cerr << "[receptacle] ReplyText timed out waiting for ReplyAck\n";
            }
            else if (!error_message.empty())
            {
                std::cerr << "[receptacle] ReplyText not acknowledged: "
                          << error_message << "\n";
            }
        }
        return acknowledged;
    }

    void PluginClient::emit_audit_event(const AuditRecord &rec)
    {
        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> lk(conn_mu_);
            conn = current_conn_;
        }
        if (!conn)
            return;
        (void)send_event(conn, rec);
    }

    std::size_t PluginClient::lane_inflight_for(const std::string &session_id)
    {
        const std::string lane_id =
            session_id.empty() ? std::string{"(no-session)"} : session_id;
        std::lock_guard<std::mutex> lanes_lk(session_lanes_mu_);
        auto it = session_lanes_.find(lane_id);
        if (it == session_lanes_.end())
            return 1;
        // session_lanes_mu_ → lane->mu is the established lock order (see
        // dispatch_deliver / cancel_work_for_connection); we never hold lane->mu
        // when taking session_lanes_mu_, so this cannot invert.
        std::lock_guard<std::mutex> lane_lk(it->second->mu);
        const std::size_t n = it->second->active_by_msg_id.size();
        return n == 0 ? 1 : n;
    }

    bool PluginClient::send_event(const std::shared_ptr<ConnectionState> &conn,
                                  const AuditRecord &rec)
    {
        if (!conn || !conn->alive.load())
            return false;
        plug::PluginEvent ev;
        // 0=info for accepted dispatches; warn/error for rejections so the
        // daemon's log filtering can surface them.
        switch (rec.status)
        {
        case DispatchStatus::Ok:
            ev.level = 0;
            break;
        case DispatchStatus::PendingApproval:
            ev.level = 0;
            break;
        case DispatchStatus::HandlerError:
            ev.level = 1;
            break;
        case DispatchStatus::PolicyDenied:
            ev.level = 1;
            break;
        case DispatchStatus::UnknownCapability:
            ev.level = 1;
            break;
        case DispatchStatus::Expired:
            ev.level = 0;
            break;
        case DispatchStatus::MalformedEnvelope:
            ev.level = 1;
            break;
        case DispatchStatus::Cancelled:
            ev.level = 0;
            break;
        }
        ev.message = std::string("dispatch ") + status_label(rec.status);
        ev.fields.emplace_back("session_id", rec.session_id);
        ev.fields.emplace_back("peer_device_hash", rec.peer_device_hash);
        ev.fields.emplace_back("capability", rec.capability);
        ev.fields.emplace_back("envelope_message", rec.message_id);
        ev.fields.emplace_back("request_bytes", std::to_string(rec.request_bytes));
        ev.fields.emplace_back("reply_bytes", std::to_string(rec.reply_bytes));
        // lane_inflight — how many Delivers were executing concurrently on this
        // session's lane when this one finished (1 = strictly serial). With
        // lane_workers > 1 this exposes the parallelism the Vault is actually
        // getting, on the one audit line both dashboards already parse. We are
        // on the lane worker thread here (the audit sink fires inside
        // process_deliver), and this item is still in active_by_msg_id, so its
        // size is the live concurrent depth including self. Kept before `detail`
        // so detail stays the trailing free-text field.
        ev.fields.emplace_back("lane_inflight",
                               std::to_string(lane_inflight_for(rec.session_id)));
        if (!rec.detail.empty())
        {
            ev.fields.emplace_back("detail", rec.detail);
        }

        plug::Frame f;
        f.kind = plug::Kind::Event;
        f.correlation_id = next_corr_id();
        f.payload = std::move(ev);
        return send_frame(conn, f);
    }

    bool PluginClient::complete_reply_ack(std::uint64_t correlation_id,
                                          bool ok,
                                          std::string error_message)
    {
        std::lock_guard<std::mutex> lk(reply_ack_mu_);
        auto it = pending_reply_acks_.find(correlation_id);
        if (it == pending_reply_acks_.end())
            return false;
        it->second.done = true;
        it->second.ok = ok;
        it->second.error_message = std::move(error_message);
        reply_ack_cv_.notify_all();
        return true;
    }

    void PluginClient::fail_all_pending_reply_acks(std::string error_message)
    {
        std::lock_guard<std::mutex> lk(reply_ack_mu_);
        for (auto &entry : pending_reply_acks_)
        {
            auto &waiter = entry.second;
            if (!waiter.done)
            {
                waiter.done = true;
                waiter.ok = false;
                waiter.error_message = error_message;
            }
        }
        reply_ack_cv_.notify_all();
    }

    bool PluginClient::complete_send_ack(std::uint64_t correlation_id,
                                         bool delivered,
                                         std::string error)
    {
        std::lock_guard<std::mutex> lk(send_ack_mu_);
        auto it = pending_send_acks_.find(correlation_id);
        if (it == pending_send_acks_.end())
            return false;
        it->second.done = true;
        it->second.delivered = delivered;
        it->second.error = std::move(error);
        send_ack_cv_.notify_all();
        return true;
    }

    void PluginClient::fail_all_pending_send_acks(std::string error)
    {
        std::lock_guard<std::mutex> lk(send_ack_mu_);
        for (auto &entry : pending_send_acks_)
        {
            auto &waiter = entry.second;
            if (!waiter.done)
            {
                waiter.done = true;
                waiter.delivered = false;
                waiter.error = error;
            }
        }
        send_ack_cv_.notify_all();
    }

    namespace
    {
        // 32-hex message_id minter — same shape as the llm-bridge's. Combines
        // ns-since-epoch with a monotonic counter so multiple sends in the same
        // tick still produce unique ids.
        std::string mint_send_message_id()
        {
            static std::atomic<std::uint64_t> counter{0};
            const auto ts = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
            const auto n = counter.fetch_add(1, std::memory_order_relaxed);
            char buf[33];
            std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                          static_cast<unsigned long long>(ts),
                          static_cast<unsigned long long>(n));
            return std::string(buf, 32);
        }
    } // namespace

    PluginClient::SendTextResult PluginClient::send_text(
        const std::string &session_id,
        const std::string &text,
        std::string message_id,
        std::chrono::milliseconds timeout,
        std::uint64_t expires_at)
    {

        SendTextResult result;
        if (message_id.empty())
            message_id = mint_send_message_id();
        result.message_id = message_id;

        if (session_id.empty())
        {
            result.error = "session_unknown";
            return result;
        }

        // Snapshot the current connection so we don't race the worker thread
        // tearing it down. send_frame() rechecks alive before writing.
        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> lk(conn_mu_);
            conn = current_conn_;
        }
        if (!conn || !conn->alive.load())
        {
            result.error = "connection_lost";
            return result;
        }

        plug::SendTextRequest body;
        body.message_id = message_id;
        body.session_id = session_id;
        body.text = text;
        body.expires_at = expires_at;
        if (body.text.size() > plug::kMaxMessageBytes)
        {
            // Same rule as send_reply: alerts / proactive envelopes are
            // y-agent/1 JSON/CBOR — truncating them is worse than a small
            // structured error the peer can decode.
            std::cerr << "[receptacle] send_text exceeds kMaxMessageBytes (size="
                      << body.text.size()
                      << "); replacing with reply_too_large error envelope\n";
            const auto replacement = make_reply_too_large_wire(
                reinterpret_cast<const std::uint8_t *>(body.text.data()),
                body.text.size());
            body.text = replacement;
        }

        const std::uint64_t corr = next_corr_id();
        {
            std::lock_guard<std::mutex> lk(send_ack_mu_);
            pending_send_acks_[corr] = PendingSendAck{};
        }

        plug::Frame f;
        f.kind = plug::Kind::SendText;
        f.correlation_id = corr;
        f.payload = std::move(body);
        if (!send_frame(conn, f))
        {
            std::lock_guard<std::mutex> lk(send_ack_mu_);
            pending_send_acks_.erase(corr);
            result.error = "send_failed";
            return result;
        }

        {
            std::unique_lock<std::mutex> lk(send_ack_mu_);
            const bool completed = send_ack_cv_.wait_for(
                lk, timeout,
                [this, corr, &conn]
                {
                    const auto it = pending_send_acks_.find(corr);
                    return it == pending_send_acks_.end() ||
                           it->second.done ||
                           !running_.load() ||
                           !conn->alive.load();
                });
            const auto it = pending_send_acks_.find(corr);
            if (it != pending_send_acks_.end())
            {
                if (completed && it->second.done)
                {
                    result.ok = it->second.delivered;
                    result.error = it->second.error;
                }
                else
                {
                    result.error = "ack_timeout";
                }
                pending_send_acks_.erase(it);
            }
        }
        return result;
    }

    bool PluginClient::wait_or_shutdown(std::chrono::milliseconds dur)
    {
        std::unique_lock<std::mutex> lk(shutdown_mu_);
        shutdown_cv_.wait_for(lk, dur, [this]
                              { return !running_.load(); });
        return !running_.load();
    }

    std::chrono::milliseconds PluginClient::backoff_for(std::size_t attempt) const
    {
        constexpr std::size_t kTableSize =
            sizeof(kReconnectBackoffs) / sizeof(kReconnectBackoffs[0]);
        if (attempt == 0)
            attempt = 1;
        if (attempt <= kTableSize)
        {
            const auto base_first = std::chrono::duration_cast<std::chrono::milliseconds>(
                kReconnectBackoffs[0]);
            if (cfg_.reconnect_initial != base_first && base_first.count() > 0)
            {
                const auto entry = std::chrono::duration_cast<std::chrono::milliseconds>(
                    kReconnectBackoffs[attempt - 1]);
                return std::chrono::milliseconds(
                    entry.count() * cfg_.reconnect_initial.count() / base_first.count());
            }
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                kReconnectBackoffs[attempt - 1]);
        }
        return std::chrono::duration_cast<std::chrono::milliseconds>(kReconnectBackoffMax);
    }

    std::uint64_t PluginClient::next_corr_id() { return next_corr_id_.fetch_add(1); }

} // namespace y_agent_receptacle
