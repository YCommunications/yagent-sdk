// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PluginClient — see include/y_llm_bridge/plugin_client.h for the
// contract. This file implements the connect / register / heartbeat /
// dispatch / reconnect loop.
#include "y_llm_bridge/plugin_client.h"

#include "y_llm_bridge/llm_client.h" // g_dispatch_cancel_token
#include "y_llm_bridge/log_line.h"
#include "y_llm_bridge/utf8.h"

#include "agent/plugin_ipc.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <iostream>
#include <optional>
#include <utility>

namespace y_llm_bridge
{
    namespace plug = agent::plugin;
    // Framing, socket location: shared SDK surface (agent/plugin_ipc.h).
    namespace ipc = agent::plugin::ipc;

    namespace
    {
        constexpr auto kSocketWriteTimeout = std::chrono::seconds(5);

        // How long a turn may run while emitting NO output to the peer before we
        // send a one-time "still working" interstitial. A slow tool call (e.g. a
        // forecast whose Vault round-trip is waiting on a relay poll) otherwise
        // leaves the user staring at silence behind the serial per-session lane.
        // Kept below the longest interactive tool TTL (vault_forecast = 60 s) so the
        // nudge lands before the turn can time out.
        constexpr auto kStillWorkingDelay = std::chrono::seconds(45);
        constexpr const char *kStillWorkingText =
            "Still working on your request, please wait…";
        constexpr const char *kQueuedBehindTurnText =
            "Still working on the previous request; I queued this one.";
    } // namespace

    struct PluginClient::ConnectionState
    {
        std::atomic<int> fd{-1};
        std::atomic<bool> alive{true};
    };

    struct PluginClient::SessionLane
    {
        struct Item
        {
            std::shared_ptr<ConnectionState> conn;
            plug::DeliverEvent deliver;
            bool detached_reply = false;
            // Set to true by cancel_in_flight when the daemon sends a
            // DeliverCancel for this message_id. The lane thread parks the
            // atomic's address in g_dispatch_cancel_token just before calling
            // Skill::handle so LlmClient can abort the libcurl transfer.
            std::shared_ptr<std::atomic<bool>> cancel;
        };

        explicit SessionLane(std::string id) : session_id(std::move(id)) {}

        std::string session_id;
        std::mutex mu;
        std::condition_variable cv;
        std::deque<Item> queue;
        // Cancel atoms keyed by message_id so DeliverCancel can find the right
        // flag whether the item is currently executing or still queued.
        // Entries are removed by the lane loop after the item completes, or
        // by cancel_in_flight when removing a queued (not-yet-started) item.
        std::unordered_map<std::string,
                           std::shared_ptr<std::atomic<bool>>>
            cancel_by_msg_id;
        std::weak_ptr<ConnectionState> active_conn;
        std::string active_message_id;
        std::shared_ptr<std::atomic<bool>> active_cancel;
        bool active_detached_reply = false;
        bool stopping = false;
        // Set by the lane loop when it exits due to the idle timeout. The
        // reaper thread polls this and joins; dispatch_deliver also checks it
        // when a Deliver arrives for a freshly-reaped lane.
        std::atomic<bool> self_reaped{false};
        std::chrono::steady_clock::time_point last_activity =
            std::chrono::steady_clock::now();
        std::thread thread;
    };

    // ---------------------------------------------------------------------------
    // default_socket() — the SDK's resolution order, which is also the daemon's,
    // so the two agree on where to meet by construction rather than by comment.
    // The daemon creates the macOS cache directory; the bridge never does.
    // ---------------------------------------------------------------------------

    std::string PluginClient::default_socket()
    {
        return ipc::default_socket_path();
    }

    // ---------------------------------------------------------------------------
    // Lifecycle
    // ---------------------------------------------------------------------------

    PluginClient::PluginClient(Config cfg) : cfg_(std::move(cfg))
    {
        if (cfg_.socket_path.empty())
            cfg_.socket_path = default_socket();
    }

    PluginClient::~PluginClient()
    {
        stop();
    }

    void PluginClient::add_skill(std::shared_ptr<Skill> skill)
    {
        if (!skill)
            return;
        if (started_.load())
        {
            LogLine() << "[bridge] add_skill called after start(); ignored\n";
            return;
        }
        std::lock_guard<std::mutex> lk(skills_mu_);
        const std::string name = skill->name();
        if (skills_by_name_.count(name))
        {
            LogLine() << "[bridge] duplicate skill '" << name << "' ignored\n";
            return;
        }
        skills_by_name_.emplace(name, skill);
        skills_.push_back(std::move(skill));
        ++skills_generation_;
    }

    bool PluginClient::add_skill_live(std::shared_ptr<Skill> skill)
    {
        if (!skill || !started_.load())
            return false;

        std::lock_guard<std::mutex> update_lk(skill_update_mu_);
        {
            std::lock_guard<std::mutex> skills_lk(skills_mu_);
            const std::string name = skill->name();
            if (skills_by_name_.count(name))
                return false;
            skills_by_name_.emplace(name, skill);
            skills_.push_back(std::move(skill));
            ++skills_generation_;
        }

        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> conn_lk(conn_mu_);
            conn = current_conn_;
        }
        if (conn && !send_skill_update(conn))
        {
            LogLine() << "[bridge] live skill add saved locally; SkillUpdate "
                         "will retry on reconnect\n";
        }
        return true;
    }

    bool PluginClient::remove_skill_live(const std::string &name)
    {
        if (!started_.load())
            return false;

        std::lock_guard<std::mutex> update_lk(skill_update_mu_);
        {
            std::lock_guard<std::mutex> skills_lk(skills_mu_);
            const auto found = skills_by_name_.find(name);
            if (found == skills_by_name_.end())
                return false;
            const auto removed = found->second;
            skills_by_name_.erase(found);
            skills_.erase(
                std::remove(skills_.begin(), skills_.end(), removed), skills_.end());
            ++skills_generation_;
        }

        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> conn_lk(conn_mu_);
            conn = current_conn_;
        }
        if (conn && !send_skill_update(conn))
        {
            LogLine() << "[bridge] live skill removal saved locally; SkillUpdate "
                         "will retry on reconnect\n";
        }
        return true;
    }

    void PluginClient::set_deliver_hook(DeliverHook hook)
    {
        // Intentionally not locking — start() must run after wire-up of the
        // hook (parallel to the add_skill contract). Calling this after start()
        // races with the worker thread and is unsupported.
        deliver_hook_ = std::move(hook);
    }

    bool PluginClient::start()
    {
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
        // Send a polite Unregister if we're currently connected. The worker
        // thread will also notice running_=false on its next iteration and
        // exit; sending Unregister here gets the daemon to clear our skills
        // promptly rather than waiting for the heartbeat watchdog.
        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> lk(conn_mu_);
            conn = current_conn_;
        }
        if (conn && conn->fd >= 0)
        {
            plug::Frame f;
            f.kind = plug::Kind::Unregister;
            f.correlation_id = next_corr_id();
            plug::UnregisterRequest body;
            body.reason = "shutting_down";
            f.payload = std::move(body);
            const auto bytes = plug::encode(f);
            {
                std::lock_guard<std::mutex> lk(write_mu_);
                if (conn->fd >= 0 && conn->alive.load() &&
                    bytes.size() <= plug::kMaxFrameBytes)
                {
                    (void)ipc::write_frame_with_timeout(
                        conn->fd, bytes, kSocketWriteTimeout);
                }
                conn->alive.store(false);
                // Wakes the worker blocked reading this socket on every
                // platform (plain shutdown(2) does not on Windows).
                ipc::shutdown_socket(conn->fd);
            }
            fail_all_pending_reply_acks("connection shutting down");
            fail_all_pending_send_acks("connection shutting down");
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

    // ---------------------------------------------------------------------------
    // Worker loop
    // ---------------------------------------------------------------------------

    void PluginClient::worker_loop()
    {
        std::size_t consecutive_failures = 0;
        while (running_.load())
        {
            std::uint64_t registered_skills_generation = 0;
            const int fd = connect_and_register(&registered_skills_generation);
            if (fd < 0)
            {
                ++consecutive_failures;
                const auto delay = backoff_for(consecutive_failures);
                LogLine() << "[bridge] connect/register failed; sleeping "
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
            {
                // A live mutation can land after Register snapshots the skills but
                // before current_conn_ is published. Close that handshake window
                // by sending the latest full set when its generation changed.
                std::lock_guard<std::mutex> update_lk(skill_update_mu_);
                bool changed = false;
                {
                    std::lock_guard<std::mutex> skills_lk(skills_mu_);
                    changed = skills_generation_ != registered_skills_generation;
                }
                if (changed)
                {
                    (void)send_skill_update(conn);
                }
            }
            run_session(conn);
            // run_session returns when the socket has been torn down. Reset
            // the conn_fd_ slot under our control before reconnecting.
            {
                std::lock_guard<std::mutex> lk(write_mu_);
                conn->alive.store(false);
            }
            cancel_work_for_connection(conn);
            fail_all_pending_reply_acks("connection closed before ReplyAck");
            fail_all_pending_send_acks("connection closed before SendTextAck");
            {
                std::lock_guard<std::mutex> lk(conn_mu_);
                if (current_conn_.get() == conn.get())
                    current_conn_.reset();
            }
            {
                std::lock_guard<std::mutex> lk(write_mu_);
                if (conn->fd >= 0)
                {
                    ipc::close_socket(conn->fd);
                    conn->fd = -1;
                }
            }
            conn_fd_.store(-1);
            if (!running_.load())
                return;
            // Brief pause before reconnect so we don't busy-loop if the daemon
            // is restarting. Same backoff schedule as the connect-failure path,
            // but starting from attempt #1 since the last connection actually
            // succeeded.
            if (wait_or_shutdown(cfg_.reconnect_initial))
                return;
        }
    }

    // ---------------------------------------------------------------------------
    // connect_and_register: open socket → Register → wait for RegisterAck
    // ---------------------------------------------------------------------------

    int PluginClient::connect_and_register(
        std::uint64_t *registered_skills_generation)
    {
        std::string connect_error;
        const int fd = ipc::connect_unix(cfg_.socket_path, &connect_error);
        if (fd < 0)
        {
            // ENOENT (socket doesn't exist) and ECONNREFUSED (daemon down) are
            // both expected during normal operation — the daemon may not be
            // running yet. Keep the log line concise: the helper's message is
            // "connect(<path>): <reason>", or names the step that failed.
            LogLine() << "[bridge] " << connect_error << "\n";
            return -1;
        }
        // Block SIGPIPE on this socket BEFORE the first send. A half-closed
        // peer (daemon crash mid-handshake) would otherwise terminate the
        // bridge process; we want surfacing as EPIPE instead so the reconnect
        // loop handles it.
        ipc::disable_sigpipe(fd);

        // Send Register.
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
        body.skills = skill_descriptors(registered_skills_generation);
        reg.payload = std::move(body);

        if (!send_frame(fd, reg))
        {
            LogLine() << "[bridge] failed to send Register\n";
            ipc::close_socket(fd);
            return -1;
        }

        // Read RegisterAck. The protocol does not require any specific timeout
        // here — a healthy daemon replies in single-digit milliseconds — but we
        // honour cfg_.register_timeout via SO_RCVTIMEO so a hung daemon doesn't
        // pin the worker thread forever.
        (void)ipc::set_recv_timeout(fd, cfg_.register_timeout);

        std::vector<std::uint8_t> bytes;
        const int rc = ipc::read_frame(fd, bytes);
        if (rc <= 0)
        {
            LogLine() << "[bridge] no RegisterAck (rc=" << rc << ")\n";
            ipc::close_socket(fd);
            return -1;
        }
        auto ack = plug::decode(bytes.data(), bytes.size());
        if (!ack)
        {
            LogLine() << "[bridge] malformed RegisterAck\n";
            ipc::close_socket(fd);
            return -1;
        }
        if (ack->kind == plug::Kind::Error)
        {
            if (const auto *e = std::get_if<plug::ErrorResponse>(&ack->payload))
            {
                LogLine() << "[bridge] Register rejected by daemon: code="
                          << e->code << " message=" << e->message << "\n";
            }
            else
            {
                LogLine() << "[bridge] Register rejected (no error body)\n";
            }
            ipc::close_socket(fd);
            return -1;
        }
        if (ack->kind != plug::Kind::RegisterAck)
        {
            LogLine() << "[bridge] expected RegisterAck, got kind="
                      << static_cast<int>(ack->kind) << "\n";
            ipc::close_socket(fd);
            return -1;
        }
        if (const auto *a = std::get_if<plug::RegisterAck>(&ack->payload))
        {
            LogLine() << "[bridge] registered with daemon " << a->agent_version
                      << " (plugin_id=" << a->plugin_id
                      << ", " << a->bound_sessions.size()
                      << " bound sessions)\n";
        }
        // Restore blocking I/O for the steady-state read loop. Heartbeats are
        // timed by wait_or_shutdown's condition variable, not by socket
        // timeouts.
        (void)ipc::set_recv_timeout(fd, std::chrono::milliseconds(0));
        registrations_.fetch_add(1);
        return fd;
    }

    // ---------------------------------------------------------------------------
    // run_session: per-connection read loop with periodic heartbeats
    // ---------------------------------------------------------------------------

    void PluginClient::run_session(std::shared_ptr<ConnectionState> conn)
    {
        if (!conn || conn->fd < 0)
            return;
        const int fd = conn->fd;
        // We want to: (a) read frames as they arrive, (b) emit a Heartbeat
        // every cfg_.heartbeat_interval. The cleanest portable way is to set
        // SO_RCVTIMEO to the heartbeat interval — a read() that returns
        // EAGAIN/EWOULDBLOCK means "no frame, time to heartbeat".
        (void)ipc::set_recv_timeout(fd, cfg_.heartbeat_interval);

        // FrameReader, not the stateless read_frame: with SO_RCVTIMEO set, a
        // timeout can land *mid-frame*, and the stateless reader would have to
        // drop the bytes already consumed. The reader retains them so the next
        // call resumes, and the heartbeat below stays a pure interval tick
        // rather than a reconnect trigger. (Review finding B3.)
        ipc::FrameReader reader;
        while (running_.load())
        {
            std::vector<std::uint8_t> bytes;
            const int rc = reader.read(fd, bytes);
            if (rc == 0)
            {
                LogLine() << "[bridge] daemon closed the connection\n";
                return;
            }
            if (rc < 0)
            {
                // EAGAIN/EWOULDBLOCK means SO_RCVTIMEO fired — emit a Heartbeat
                // and loop; any retained partial frame resumes on the next read.
                // Any other errno is a real I/O failure.
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    plug::Frame hb;
                    hb.kind = plug::Kind::Heartbeat;
                    hb.correlation_id = next_corr_id();
                    hb.payload = plug::HeartbeatRequest{};
                    if (!send_frame(fd, hb))
                    {
                        LogLine() << "[bridge] heartbeat write failed\n";
                        return;
                    }
                    heartbeats_sent_.fetch_add(1);
                    continue;
                }
                LogLine() << "[bridge] read error: " << std::strerror(errno) << "\n";
                return;
            }

            auto frame = plug::decode(bytes.data(), bytes.size());
            if (!frame)
            {
                LogLine() << "[bridge] malformed frame from daemon; dropping connection\n";
                return;
            }

            switch (frame->kind)
            {
            case plug::Kind::HeartbeatAck:
                // Expected; nothing to do — the daemon's ack is purely
                // informational on the plugin side.
                break;

            case plug::Kind::ReplyAck:
            {
                (void)complete_reply_ack(frame->correlation_id, true);
                break;
            }

            case plug::Kind::SendTextAck:
            {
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
            }

            case plug::Kind::Deliver:
            {
                if (const auto *d = std::get_if<plug::DeliverEvent>(&frame->payload))
                {
                    dispatch_deliver(conn, *d);
                }
                else
                {
                    LogLine() << "[bridge] Deliver frame missing payload\n";
                }
                break;
            }

            case plug::Kind::DeliverCancel:
            {
                if (const auto *c = std::get_if<plug::DeliverCancelEvent>(&frame->payload))
                {
                    LogLine() << "[bridge] DeliverCancel for message_id="
                              << c->message_id << " (reason=" << c->reason << ")\n";
                    cancel_in_flight(c->session_id, c->message_id);
                }
                break;
            }

            case plug::Kind::BindNotice:
            {
                if (const auto *b = std::get_if<plug::BindNoticeEvent>(&frame->payload))
                {
                    LogLine() << "[bridge] BindNotice session=" << b->session_id
                              << " skill='" << b->bound_skill
                              << "' cause=" << b->cause << "\n";
                }
                break;
            }

            case plug::Kind::UnbindNotice:
            {
                if (const auto *b = std::get_if<plug::UnbindNoticeEvent>(&frame->payload))
                {
                    LogLine() << "[bridge] UnbindNotice session=" << b->session_id
                              << " skill='" << b->bound_skill
                              << "' cause=" << b->cause << "\n";
                }
                break;
            }

            case plug::Kind::Error:
            {
                std::string message;
                if (const auto *e = std::get_if<plug::ErrorResponse>(&frame->payload))
                {
                    message = e->message;
                    // The same correlation_id space is shared by ReplyAck
                    // and SendTextAck waiters, but each id lives in exactly
                    // one of the two maps — so try both before logging.
                    if (complete_reply_ack(frame->correlation_id, false, message))
                    {
                        break;
                    }
                    if (complete_send_ack(frame->correlation_id, false,
                                          message.empty() ? "daemon_error"
                                                          : message))
                    {
                        break;
                    }
                    // SkillUpdate has no success acknowledgement, but a name
                    // conflict is returned with the request correlation id.
                    // Roll that one skill out locally and republish the rest
                    // so reconnects do not keep advertising a rejected name.
                    constexpr std::uint32_t kSkillNameConflict = 22;
                    if (e->code == kSkillNameConflict &&
                        handle_skill_update_conflict(frame->correlation_id,
                                                     e->message))
                    {
                        break;
                    }
                    LogLine() << "[bridge] Error from daemon: code="
                              << e->code << " message=" << e->message << "\n";
                }
                else if (complete_reply_ack(frame->correlation_id, false,
                                            "daemon returned Error"))
                {
                    break;
                }
                else if (complete_send_ack(frame->correlation_id, false,
                                           "daemon_error"))
                {
                    break;
                }
                break;
            }

            case plug::Kind::UnregisterAck:
                // Sent by the daemon in response to our shutdown
                // Unregister. The worker is about to exit; nothing to do.
                break;

            default:
                // Unknown kinds are tolerated — per §4.7, plugins MUST
                // ignore frame kinds they don't recognise within v1.
                LogLine() << "[bridge] ignoring unknown frame kind="
                          << static_cast<int>(frame->kind) << "\n";
                break;
            }
        }
    }

    // ---------------------------------------------------------------------------
    // dispatch_deliver
    // ---------------------------------------------------------------------------

    void PluginClient::dispatch_deliver(std::shared_ptr<ConnectionState> conn,
                                        plug::DeliverEvent d)
    {
        const std::string message_id = d.message_id;
        const std::string session_id = d.session_id;
        const std::string lane_id = d.session_id.empty()
                                        ? std::string{"(no-session)"}
                                        : d.session_id;
        std::shared_ptr<SessionLane> lane;
        std::shared_ptr<SessionLane> reaped;
        bool lane_unavailable = false;
        {
            std::lock_guard<std::mutex> lk(session_lanes_mu_);
            auto it = session_lanes_.find(lane_id);
            // If a previous lane self-reaped between reaper passes, take it
            // out of the map now so we replace it with a fresh one — running
            // a Deliver on a thread that has already exited would hang.
            if (it != session_lanes_.end() && it->second->self_reaped.load())
            {
                reaped = std::move(it->second);
                session_lanes_.erase(it);
                it = session_lanes_.end();
            }
            if (it == session_lanes_.end())
            {
                auto fresh = std::make_shared<SessionLane>(lane_id);
                try
                {
                    fresh->thread = std::thread([this, fresh]
                                                { session_lane_loop(fresh.get()); });
                }
                catch (...)
                {
                    // Thread creation failed (std::system_error once the host is
                    // out of thread slots). dispatch_deliver runs on the protocol
                    // thread, whose std::thread body has no handler, so letting
                    // this escape would call std::terminate and take the whole
                    // bridge down over one session's lane. Degrade to a definite
                    // error reply below, which also releases the daemon's
                    // in-flight slot for this Deliver.
                    //
                    // Nothing to unwind: `fresh` was never published to
                    // session_lanes_, and its thread member is still
                    // default-constructed (non-joinable), so dropping the last
                    // reference here is clean.
                    LogLine() << "[bridge] session lane '" << lane_id
                              << "' could not start its worker; rejecting deliver id="
                              << message_id << "\n";
                    lane_unavailable = true;
                }
                if (!lane_unavailable)
                {
                    lane = fresh;
                    session_lanes_.emplace(lane_id, std::move(fresh));
                }
            }
            else
            {
                lane = it->second;
            }
        }
        // Join outside the registry lock so we don't deadlock if the reaped
        // thread is finishing its own exit work.
        if (reaped && reaped->thread.joinable())
            reaped->thread.join();

        if (lane_unavailable)
        {
            // Same shape as the `overloaded` reply below: tell the peer rather
            // than dropping the Deliver silently and letting it time out.
            plug::ReplyTextRequest reply;
            reply.message_id = message_id;
            reply.session_id = session_id;
            reply.text =
                "y-llm-bridge: could not start a worker for this session — "
                "the host is out of thread resources.";
            (void)send_reply_untracked(conn, reply);
            return;
        }

        // Mint a cancel atomic for this Deliver BEFORE we publish it to the
        // queue. cancel_by_msg_id maps message_id → atomic so DeliverCancel
        // can find it whether or not the item has started executing.
        auto cancel = std::make_shared<std::atomic<bool>>(false);

        bool overloaded = false;
        bool detached_reply = false;
        {
            std::lock_guard<std::mutex> lk(lane->mu);
            if (lane->stopping)
                return;
            if (lane->queue.size() >= kMaxPendingPerSessionLane)
            {
                overloaded = true;
            }
            else
            {
                const bool lane_busy =
                    !lane->active_message_id.empty() || !lane->queue.empty();
                detached_reply = lane_busy && should_detach_queued_reply(d);
                // Track the cancel by message_id. If the daemon previously
                // sent a cancel for this exact (session_id, message_id) — which
                // shouldn't happen under spec but is defensive — coalesce: the
                // map entry from the prior cancel will simply be overwritten.
                lane->cancel_by_msg_id[message_id] = cancel;
                lane->queue.push_back(SessionLane::Item{conn, std::move(d),
                                                        detached_reply, cancel});
                lane->last_activity = std::chrono::steady_clock::now();
            }
        }
        if (overloaded)
        {
            // Defence-in-depth: the daemon should already be holding excess
            // Delivers in its per-plugin pending_ queue, so we expect to hit
            // this only if the daemon's cap was raised, a future SDK ships
            // without a cap, or a bug caused over-dispatch. Tell the peer
            // explicitly instead of growing memory unboundedly.
            plug::ReplyTextRequest reply;
            reply.message_id = message_id;
            reply.session_id = session_id;
            reply.text =
                "y-llm-bridge: too many pending requests on this session — "
                "please wait for the previous reply.";
            (void)send_reply_untracked(conn, reply);
            LogLine() << "[bridge] session lane '" << lane_id
                      << "' at cap (" << kMaxPendingPerSessionLane
                      << "); rejected deliver id="
                      << message_id.substr(0, std::min<std::size_t>(8u, message_id.size()))
                      << "\n";
            return;
        }
        if (detached_reply)
        {
            plug::ReplyTextRequest notice;
            notice.message_id = message_id;
            notice.session_id = session_id;
            notice.text = kQueuedBehindTurnText;
            (void)send_reply_untracked(conn, notice);
        }
        lane->cv.notify_one();
    }

    void PluginClient::process_deliver(std::shared_ptr<ConnectionState> conn,
                                       const plug::DeliverEvent &d,
                                       bool detached_reply,
                                       std::atomic<bool> *replied)
    {
        // Inspector hook — the Analyst layer uses this to short-circuit Vault-session
        // Delivers (tool responses) without dispatching to a skill. If the
        // hook returns true, we ack-only so the daemon releases the slot but
        // ships no text back to the peer. (See ReplyTextRequest.acknowledged
        // semantics in send_plugin_reply.)
        if (deliver_hook_)
        {
            DeliverHookResult hook_result = deliver_hook_(d);
            if (hook_result.disposition != DeliverDisposition::Pass)
            {
                plug::ReplyTextRequest reply;
                reply.message_id = d.message_id;
                reply.session_id = d.session_id;
                if (hook_result.disposition == DeliverDisposition::Ack)
                {
                    reply.acknowledged = true;
                }
                else
                {
                    reply.text = std::move(hook_result.reply_text);
                    if (replied)
                        replied->store(true);
                }
                (void)send_reply_untracked(conn, reply);
                return;
            }
        }

        // Route by command_name first (set by the daemon for "/<name>" inputs);
        // fall back to "" (any-message primary binding) if the bridge has a
        // skill registered under that name.
        std::shared_ptr<Skill> target;
        {
            std::lock_guard<std::mutex> lk(skills_mu_);
            auto it = skills_by_name_.find(d.command_name);
            if (it != skills_by_name_.end())
                target = it->second;
            if (!target)
            {
                // Try the empty-name skill (primary catch-all). Useful when
                // the daemon's router picks the bridge as the primary plugin
                // and dispatches free-text turns to us.
                auto def = skills_by_name_.find("");
                if (def != skills_by_name_.end())
                    target = def->second;
            }
        }

        if (!target)
        {
            // Tell the peer rather than silently dropping — saves a confused
            // user from wondering why nothing came back. Inline this through
            // the same ReplyChannel surface skills use, so the size cap and
            // wire format are exercised even for this degraded path.
            plug::ReplyTextRequest reply;
            reply.message_id = d.message_id;
            reply.session_id = d.session_id;
            reply.text = d.command_name.empty()
                             ? "y-llm-bridge: no skill bound to this session"
                             : "y-llm-bridge: unknown skill '" + d.command_name + "'";
            if (replied)
                replied->store(true);
            if (detached_reply)
            {
                (void)send_detached_reply(reply);
            }
            else
            {
                (void)send_reply(conn, reply);
            }
            return;
        }

        ReplyChannel out = [this, conn = std::move(conn), detached_reply, replied](const plug::ReplyTextRequest &r) -> bool
        {
            // A text-bearing response means the user has heard from us; an
            // acknowledged=true frame is a slot-release only and must NOT count
            // (otherwise it would suppress the "still working" nudge).
            if (replied && !r.acknowledged)
                replied->store(true);
            if (detached_reply)
                return send_detached_reply(r);
            return send_reply(conn, r);
        };
        (void)target->handle(d, out);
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
                // Poll on the reap interval so a long-idle lane can self-exit
                // and free its thread + map slot. A real Deliver wakes us
                // immediately via cv.notify_one in dispatch_deliver.
                lane->cv.wait_for(lk, kSessionLaneReapInterval, [lane]
                                  { return lane->stopping || !lane->queue.empty(); });
                if (lane->stopping && lane->queue.empty())
                    return;
                if (lane->queue.empty())
                {
                    if (steady_clock::now() - lane->last_activity >=
                        kSessionLaneIdleTimeout)
                    {
                        // No traffic for the idle window. Mark self-reaped so
                        // dispatch_deliver and the reaper thread know this
                        // entry is dead, and exit. cancel_by_msg_id is
                        // guaranteed empty here because every item we ever
                        // popped erased its entry on completion.
                        lane->self_reaped.store(true);
                        return;
                    }
                    continue;
                }
                item = std::move(lane->queue.front());
                lane->queue.pop_front();
                lane->active_conn = item.conn;
                lane->active_message_id = item.deliver.message_id;
                lane->active_cancel = item.cancel;
                lane->active_detached_reply = item.detached_reply;
                lane->last_activity = steady_clock::now();
                have_item = true;
            }
            if (!have_item)
                continue;

            // Park the cancel atomic where LlmClient can find it via the
            // thread_local. Set BEFORE process_deliver so a DeliverCancel that
            // flipped the atomic between enqueue and now is honoured on the
            // very first xferinfo poll. Cleared on every return path.
            std::atomic<bool> *tok = item.cancel ? item.cancel.get() : nullptr;
            struct CancelTokenGuard
            {
                ~CancelTokenGuard() { g_dispatch_cancel_token = nullptr; }
            };
            g_dispatch_cancel_token = tok;
            CancelTokenGuard cancel_guard;

            // "Still working" watchdog: if the turn emits no output to the peer
            // within kStillWorkingDelay and is still running, send a single
            // interstitial so the user isn't left in silence behind a slow tool
            // call. Output (any text ReplyText, tracked via `replied`), turn
            // completion, or cancellation all suppress it. The mutex/cv live on
            // this stack frame; we always join before they go out of scope.
            auto replied = std::make_shared<std::atomic<bool>>(false);
            auto turn_done = std::make_shared<std::atomic<bool>>(false);
            std::mutex wd_mu;
            std::condition_variable wd_cv;
            const std::string wd_session = item.deliver.session_id;
            std::atomic<bool> *const wd_tok = tok;
            //
            // The spawn is guarded for the same reason the lane spawn in
            // dispatch_deliver is: this runs on the lane thread, which has no
            // handler either, so a std::system_error under thread exhaustion
            // would terminate the process. This site fires once per Deliver
            // rather than once per session, so it is the likelier of the two to
            // hit the limit first. Losing the watchdog only costs the
            // interstitial — the turn itself still runs and still replies.
            std::thread watchdog;
            try
            {
                watchdog = std::thread([this, &wd_mu, &wd_cv, replied, turn_done,
                                        wd_session, wd_tok]
                                       {
                std::unique_lock<std::mutex> lk(wd_mu);
                wd_cv.wait_for(lk, kStillWorkingDelay,
                               [&] { return turn_done->load(); });
                const bool still_running = !turn_done->load();
                lk.unlock();
                if (!still_running) return;            // finished within the window
                if (replied->load())  return;          // user already heard from us
                if (wd_tok && wd_tok->load()) return;  // turn was cancelled
                (void)send_text(wd_session, kStillWorkingText,
                                /*message_id=*/std::string{},
                                std::chrono::seconds(10)); });
            }
            catch (...)
            {
                LogLine() << "[bridge] could not start the still-working watchdog"
                             " for message_id="
                          << item.deliver.message_id
                          << "; continuing without it\n";
            }

            try
            {
                process_deliver(item.conn, item.deliver, item.detached_reply,
                                replied.get());
            }
            catch (const std::exception &e)
            {
                LogLine() << "[bridge] skill dispatch threw for message_id="
                          << item.deliver.message_id << ": " << e.what() << "\n";
                plug::ReplyTextRequest reply;
                reply.message_id = item.deliver.message_id;
                reply.session_id = item.deliver.session_id;
                reply.text = "y-llm-bridge: internal error while handling this request.";
                if (item.detached_reply)
                {
                    (void)send_detached_reply(reply);
                }
                else
                {
                    (void)send_reply_untracked(item.conn, reply);
                }
            }
            catch (...)
            {
                LogLine() << "[bridge] skill dispatch threw for message_id="
                          << item.deliver.message_id << "\n";
                plug::ReplyTextRequest reply;
                reply.message_id = item.deliver.message_id;
                reply.session_id = item.deliver.session_id;
                reply.text = "y-llm-bridge: internal error while handling this request.";
                if (item.detached_reply)
                {
                    (void)send_detached_reply(reply);
                }
                else
                {
                    (void)send_reply_untracked(item.conn, reply);
                }
            }

            // Retire the watchdog (it may already have fired) before its
            // stack-allocated mutex/cv leave scope.
            {
                std::lock_guard<std::mutex> lk(wd_mu);
                turn_done->store(true);
            }
            wd_cv.notify_all();
            if (watchdog.joinable())
                watchdog.join();

            {
                std::lock_guard<std::mutex> lk(lane->mu);
                lane->cancel_by_msg_id.erase(item.deliver.message_id);
                lane->active_conn.reset();
                lane->active_message_id.clear();
                lane->active_cancel.reset();
                lane->active_detached_reply = false;
                lane->last_activity = steady_clock::now();
            }
        }
    }

    void PluginClient::stop_session_lanes()
    {
        std::vector<std::shared_ptr<SessionLane>> lanes;
        {
            std::lock_guard<std::mutex> lk(session_lanes_mu_);
            lanes.reserve(session_lanes_.size());
            for (auto &[_, lane] : session_lanes_)
            {
                lanes.push_back(std::move(lane));
            }
            session_lanes_.clear();
        }
        for (auto &lane : lanes)
        {
            {
                std::lock_guard<std::mutex> lk(lane->mu);
                lane->stopping = true;
                // Flip every cancel so any in-progress libcurl call aborts
                // immediately instead of running to its 600 s timeout. The
                // not-yet-started items will simply be discarded when the
                // loop sees stopping + empty queue.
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
            if (lane->thread.joinable())
                lane->thread.join();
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
            auto active = lane->active_conn.lock();
            if (active && active.get() == conn.get() &&
                !lane->active_detached_reply)
            {
                if (lane->active_cancel)
                {
                    lane->active_cancel->store(true, std::memory_order_relaxed);
                }
                auto cit = lane->cancel_by_msg_id.find(lane->active_message_id);
                if (cit != lane->cancel_by_msg_id.end() && cit->second)
                {
                    cit->second->store(true, std::memory_order_relaxed);
                }
            }
            for (auto it = lane->queue.begin(); it != lane->queue.end();)
            {
                if (it->conn && it->conn.get() == conn.get() &&
                    !it->detached_reply)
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
        if (!lane)
            return;

        std::lock_guard<std::mutex> lk(lane->mu);
        // Flip the atomic for the in-progress item (if any). If the item is
        // still queued, also remove it so we don't waste a slot running work
        // the daemon already abandoned. The currently-running item (if its
        // message_id matches) is owned by the lane thread via the popped
        // Item.cancel shared_ptr; erasing the map entry just drops the
        // map's reference — the lane thread still holds one.
        auto cit = lane->cancel_by_msg_id.find(message_id);
        if (cit != lane->cancel_by_msg_id.end() && cit->second)
        {
            cit->second->store(true, std::memory_order_relaxed);
        }
        const auto old_size = lane->queue.size();
        lane->queue.erase(
            std::remove_if(lane->queue.begin(), lane->queue.end(),
                           [&](const SessionLane::Item &it)
                           {
                               return it.deliver.message_id == message_id;
                           }),
            lane->queue.end());
        if (lane->queue.size() != old_size &&
            lane->active_message_id != message_id)
        {
            lane->cancel_by_msg_id.erase(message_id);
        }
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
                        to_join.push_back(std::move(it->second));
                        it = session_lanes_.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            // Join outside the registry lock — dispatch_deliver and other
            // paths may also be holding session_lanes_mu_ briefly.
            for (auto &dead : to_join)
            {
                if (dead->thread.joinable())
                    dead->thread.join();
            }
        }
    }

    // ---------------------------------------------------------------------------
    // Frame I/O helpers
    // ---------------------------------------------------------------------------

    bool PluginClient::send_frame(int fd, const plug::Frame &f)
    {
        auto bytes = plug::encode(f);
        if (bytes.size() > plug::kMaxFrameBytes)
        {
            LogLine() << "[bridge] refusing to send frame of "
                      << bytes.size() << " bytes (over 10 MiB)\n";
            return false;
        }
        std::lock_guard<std::mutex> lk(write_mu_);
        return ipc::write_frame_with_timeout(fd, bytes, kSocketWriteTimeout);
    }

    bool PluginClient::send_frame(const std::shared_ptr<ConnectionState> &conn,
                                  const plug::Frame &f)
    {
        if (!conn)
            return false;
        auto bytes = plug::encode(f);
        if (bytes.size() > plug::kMaxFrameBytes)
        {
            LogLine() << "[bridge] refusing to send frame of "
                      << bytes.size() << " bytes (over 10 MiB)\n";
            return false;
        }
        std::lock_guard<std::mutex> lk(write_mu_);
        if (conn->fd < 0 || !conn->alive.load())
            return false;
        return ipc::write_frame_with_timeout(
            conn->fd, bytes, kSocketWriteTimeout);
    }

    bool PluginClient::send_reply(const std::shared_ptr<ConnectionState> &conn,
                                  const plug::ReplyTextRequest &reply)
    {
        if (!conn || conn->fd < 0 || !conn->alive.load())
            return false;
        plug::ReplyTextRequest sized = reply;
        if (sized.text.size() > plug::kMaxMessageBytes)
        {
            // Truncate before the daemon does. The "[output truncated]" suffix
            // matches the convention for LLM responses
            // exceeding their per-skill max_tokens.
            constexpr const char *kSuffix = "\n\n[output truncated]";
            const std::size_t budget = plug::kMaxMessageBytes - std::strlen(kSuffix);
            sized.text = utf8_clamp(sized.text, budget, kSuffix);
        }
        const std::uint64_t correlation_id = next_corr_id();
        {
            std::lock_guard<std::mutex> lk(reply_ack_mu_);
            pending_reply_acks_[correlation_id] = PendingReplyAck{};
        }

        plug::Frame f;
        f.kind = plug::Kind::ReplyText;
        f.correlation_id = correlation_id;
        f.payload = std::move(sized);
        if (!send_frame(conn, f))
        {
            std::lock_guard<std::mutex> lk(reply_ack_mu_);
            pending_reply_acks_.erase(correlation_id);
            return false;
        }

        std::string error_message;
        bool acknowledged = false;
        bool timed_out = false;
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
                LogLine() << "[bridge] ReplyText timed out waiting for ReplyAck\n";
            }
            else if (!error_message.empty())
            {
                LogLine() << "[bridge] ReplyText was not acknowledged: "
                          << error_message << "\n";
            }
        }
        return acknowledged;
    }

    bool PluginClient::send_reply_untracked(const std::shared_ptr<ConnectionState> &conn,
                                            const plug::ReplyTextRequest &reply)
    {
        if (!conn || conn->fd < 0 || !conn->alive.load())
            return false;
        plug::ReplyTextRequest sized = reply;
        if (sized.text.size() > plug::kMaxMessageBytes)
        {
            constexpr const char *kSuffix = "\n\n[output truncated]";
            const std::size_t budget = plug::kMaxMessageBytes - std::strlen(kSuffix);
            sized.text = utf8_clamp(sized.text, budget, kSuffix);
        }
        plug::Frame frame;
        frame.kind = plug::Kind::ReplyText;
        frame.correlation_id = next_corr_id();
        frame.payload = std::move(sized);
        return send_frame(conn, frame);
    }

    bool PluginClient::send_detached_reply(const plug::ReplyTextRequest &reply)
    {
        if (reply.acknowledged)
            return true;
        // Preserve ReplyText extras that SendText also carries: inline images
        // (e.g. chart images) and wire expiry (e.g. /agent approval prompts).
        auto result = send_text(reply.session_id, reply.text,
                                /*message_id=*/std::string{},
                                cfg_.reply_ack_timeout,
                                /*suppress_push=*/false,
                                reply.image_b64,
                                reply.image_type,
                                reply.expires_at,
                                /*retry=*/true);
        if (!result.ok)
        {
            LogLine() << "[bridge] detached queued reply failed: "
                      << (result.error.empty() ? std::string{"send_failed"}
                                               : result.error)
                      << "\n";
        }
        return result.ok;
    }

    bool PluginClient::should_detach_queued_reply(const plug::DeliverEvent &d) const
    {
        if (!cfg_.detach_queued_deliver_replies)
            return false;
        if (d.session_id.empty())
            return false;
        return std::find(cfg_.detached_reply_excluded_sessions.begin(),
                         cfg_.detached_reply_excluded_sessions.end(),
                         d.session_id) ==
               cfg_.detached_reply_excluded_sessions.end();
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
            auto &w = entry.second;
            if (!w.done)
            {
                w.done = true;
                w.delivered = false;
                w.error = error;
            }
        }
        send_ack_cv_.notify_all();
    }

    namespace
    {
        // Mint a short hex id when the caller doesn't supply one. Doesn't need to
        // be globally unique — uniqueness within the bridge process for the
        // in-flight envelope set is enough, since the Vault correlates against
        // envelope.reply_to and the SDK only uses message_id for log lines.
        std::string mint_message_id()
        {
            static std::atomic<std::uint64_t> ctr{0};
            const std::uint64_t n = ++ctr;
            const std::uint64_t ts = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            char buf[33];
            std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                          static_cast<unsigned long long>(ts),
                          static_cast<unsigned long long>(n));
            return std::string(buf);
        }
    } // namespace

    PluginClient::SendTextResult PluginClient::send_text(
        const std::string &session_id,
        const std::string &text,
        std::string message_id,
        std::chrono::milliseconds timeout,
        bool suppress_push,
        const std::string &image_b64,
        const std::string &image_type,
        std::uint64_t expires_at,
        bool retry)
    {

        SendTextResult result;
        if (message_id.empty())
            message_id = mint_message_id();
        result.message_id = message_id;

        if (session_id.empty())
        {
            result.error = "session_unknown";
            return result;
        }

        // Snapshot the current connection so we don't race the worker thread
        // tearing it down behind our back. send_frame() rechecks alive before
        // writing.
        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> lk(conn_mu_);
            conn = current_conn_;
        }
        if (!conn || conn->fd < 0 || !conn->alive.load())
        {
            result.error = "connection_lost";
            return result;
        }

        plug::SendTextRequest body;
        body.message_id = message_id;
        body.session_id = session_id;
        body.text = text;
        body.expires_at = expires_at;
        body.suppress_push = suppress_push;
        body.image_b64 = image_b64;
        body.image_type = image_type;
        body.retry = retry;
        // Bridge-side truncation matches the ReplyText path so a too-long
        // envelope is rejected client-side rather than the daemon emitting
        // PayloadTooLarge mid-handshake.
        if (body.text.size() > plug::kMaxMessageBytes)
        {
            constexpr const char *kSuffix = "\n\n[output truncated]";
            const std::size_t budget = plug::kMaxMessageBytes - std::strlen(kSuffix);
            body.text = utf8_clamp(body.text, budget, kSuffix);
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
            else
            {
                // Shouldn't happen — entry was inserted just above and we hold
                // the mutex. Treat as success only if we got here via a
                // completion that erased it; otherwise as timeout.
                result.error = completed ? "" : "ack_timeout";
                result.ok = completed;
            }
        }
        return result;
    }

    std::vector<plug::Skill> PluginClient::skill_descriptors(
        std::uint64_t *generation) const
    {
        std::lock_guard<std::mutex> lk(skills_mu_);
        std::vector<plug::Skill> out;
        out.reserve(skills_.size());
        for (const auto &s : skills_)
        {
            out.push_back(s->descriptor());
        }
        if (generation)
            *generation = skills_generation_;
        return out;
    }

    bool PluginClient::send_skill_update(
        const std::shared_ptr<ConnectionState> &conn)
    {
        plug::SkillUpdateRequest body;
        {
            std::lock_guard<std::mutex> lk(skills_mu_);
            body.skills.reserve(skills_.size());
            for (const auto &skill : skills_)
            {
                body.skills.push_back(skill->descriptor());
            }
        }
        plug::Frame frame;
        frame.kind = plug::Kind::SkillUpdate;
        frame.correlation_id = next_corr_id();
        frame.payload = std::move(body);
        {
            std::lock_guard<std::mutex> lk(skill_update_corr_mu_);
            skill_update_corrs_.push_back(frame.correlation_id);
            constexpr std::size_t kMaxPendingSkillUpdates = 32;
            while (skill_update_corrs_.size() > kMaxPendingSkillUpdates)
            {
                skill_update_corrs_.pop_front();
            }
        }
        if (send_frame(conn, frame))
            return true;
        {
            std::lock_guard<std::mutex> lk(skill_update_corr_mu_);
            auto found = std::find(skill_update_corrs_.begin(),
                                   skill_update_corrs_.end(),
                                   frame.correlation_id);
            if (found != skill_update_corrs_.end())
                skill_update_corrs_.erase(found);
        }
        return false;
    }

    bool PluginClient::handle_skill_update_conflict(
        std::uint64_t correlation_id, const std::string &message)
    {
        {
            std::lock_guard<std::mutex> lk(skill_update_corr_mu_);
            const auto found = std::find(skill_update_corrs_.begin(),
                                         skill_update_corrs_.end(), correlation_id);
            if (found == skill_update_corrs_.end())
                return false;
            skill_update_corrs_.erase(found);
        }

        constexpr const char *kPrefix = "skill '";
        const auto begin = message.find(kPrefix);
        if (begin == std::string::npos)
            return false;
        const auto name_begin = begin + std::strlen(kPrefix);
        const auto end = message.find('\'', name_begin);
        if (end == std::string::npos || end == name_begin)
            return false;
        const std::string name = message.substr(name_begin, end - name_begin);

        std::lock_guard<std::mutex> update_lk(skill_update_mu_);
        {
            std::lock_guard<std::mutex> skills_lk(skills_mu_);
            const auto found = skills_by_name_.find(name);
            if (found == skills_by_name_.end())
                return true;
            const auto rejected = found->second;
            skills_by_name_.erase(found);
            skills_.erase(std::remove(skills_.begin(), skills_.end(), rejected),
                          skills_.end());
            ++skills_generation_;
        }
        LogLine() << "[bridge] live skill rejected by daemon: name=" << name
                  << " reason=" << message
                  << "; removed local dispatch and republishing remaining skills\n";

        std::shared_ptr<ConnectionState> conn;
        {
            std::lock_guard<std::mutex> lk(conn_mu_);
            conn = current_conn_;
        }
        if (conn)
            (void)send_skill_update(conn);
        return true;
    }

    // ---------------------------------------------------------------------------
    // Shutdown-aware waiting
    // ---------------------------------------------------------------------------

    bool PluginClient::wait_or_shutdown(std::chrono::milliseconds dur)
    {
        std::unique_lock<std::mutex> lk(shutdown_mu_);
        shutdown_cv_.wait_for(lk, dur, [this]
                              { return !running_.load(); });
        return !running_.load();
    }

    std::chrono::milliseconds PluginClient::backoff_for(std::size_t attempt) const
    {
        // attempt is 1-indexed (1 == first failure).
        constexpr std::size_t kTableSize =
            sizeof(kReconnectBackoffs) / sizeof(kReconnectBackoffs[0]);
        if (attempt == 0)
            attempt = 1;
        if (attempt <= kTableSize)
        {
            // Scale the base table by the configured reconnect_initial so
            // tests can collapse the 1s→16s ladder to e.g. 10ms→160ms.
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
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            kReconnectBackoffMax);
    }

    std::uint64_t PluginClient::next_corr_id()
    {
        return next_corr_id_.fetch_add(1);
    }
} // namespace y_llm_bridge
