// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 8 — PluginClient handshake / heartbeat / reconnect tests.
//
// Each test stands up an in-process MockDaemon that listens on a tmp
// Unix-domain socket and speaks the real plugin protocol (CBOR codec
// vendored from desktop/agent). The PluginClient under test connects to
// it just like it would to the real daemon.
//
// Coverage:
//   * Full handshake: Register → RegisterAck; skill descriptors flow
//     through; registrations() counter advances.
//   * Echo dispatch: Deliver → ReplyText round trip.
//   * Heartbeats: under sustained idle, the client emits heartbeats at
//     the configured cadence.
//   * Reconnect: dropping the socket mid-session causes the client to
//     reconnect with exponential backoff and re-register all skills.
#include <catch2/catch_test_macros.hpp>

#include "agent/plugin_proto.h"
#include "agent/plugin_ipc.h"
#include "y_llm_bridge/llm_client.h"
#include "y_llm_bridge/plugin_client.h"
#include "y_llm_bridge/skill.h"
#include "y_llm_bridge/skill_echo.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "test_support.h"

namespace fs = std::filesystem;
namespace plug = agent::plugin;
namespace ipc = agent::plugin::ipc;
using namespace std::chrono_literals;

namespace
{
    // ---------------------------------------------------------------------------
    // MockDaemon — listens on a tmp socket, accepts ONE connection at a time,
    // stores every frame it receives, and lets the test enqueue frames to
    // send back.
    //
    // Threading: an internal accept/read thread runs while running_ is true.
    // The mock holds the only fd; tests interact via thread-safe accessors.
    // ---------------------------------------------------------------------------
    class MockDaemon
    {
    public:
        explicit MockDaemon(std::string socket_path)
            : socket_path_(std::move(socket_path)) {}

        ~MockDaemon() { stop(); }

        bool start()
        {
            // Removes a stale socket file first, like the daemon.
            listen_fd_ = ipc::listen_unix(socket_path_, 4);
            if (listen_fd_ < 0)
                return false;
            running_.store(true);
            thread_ = std::thread([this]
                                  { accept_loop(); });
            return true;
        }

        void stop()
        {
            if (!running_.exchange(false))
                return;
            if (listen_fd_ >= 0)
            {
                ipc::shutdown_socket(listen_fd_);
                ipc::close_socket(listen_fd_);
                listen_fd_ = -1;
            }
            // Drop the active client connection so the accept thread's read
            // loop unblocks.
            drop_client();
            if (thread_.joinable())
                thread_.join();
            ipc::remove_socket_file(socket_path_);
        }

        // Test helpers — thread-safe.
        std::size_t connections() const { return connections_.load(); }
        std::size_t registers() const { return registers_.load(); }
        std::size_t heartbeats() const { return heartbeats_.load(); }
        std::size_t replies() const { return replies_.load(); }
        std::size_t send_texts() const { return send_texts_.load(); }
        std::size_t skill_updates() const { return skill_updates_.load(); }
        std::size_t unregisters() const { return unregisters_.load(); }

        void reject_skill(std::string name)
        {
            std::lock_guard<std::mutex> lk(mu_);
            rejected_skill_ = std::move(name);
        }

        // Snapshot of the latest RegisterRequest seen, if any.
        std::optional<plug::RegisterRequest> last_register() const
        {
            std::lock_guard<std::mutex> lk(mu_);
            return last_register_;
        }
        std::optional<plug::ReplyTextRequest> last_reply() const
        {
            std::lock_guard<std::mutex> lk(mu_);
            return last_reply_;
        }
        std::optional<plug::SendTextRequest> last_send_text() const
        {
            std::lock_guard<std::mutex> lk(mu_);
            return last_send_text_;
        }
        std::optional<plug::SkillUpdateRequest> last_skill_update() const
        {
            std::lock_guard<std::mutex> lk(mu_);
            return last_skill_update_;
        }
        int current_client_fd() const
        {
            std::lock_guard<std::mutex> lk(mu_);
            return client_fd_;
        }

        // Send a frame to the currently-connected client. Returns false if
        // there is no client.
        bool send(const plug::Frame &f)
        {
            int fd;
            {
                std::lock_guard<std::mutex> lk(mu_);
                fd = client_fd_;
            }
            if (fd < 0)
                return false;
            auto bytes = plug::encode(f);
            return ipc::write_frame(fd, bytes);
        }

        // Force-drop the current client connection (test-driven socket loss).
        void drop_client()
        {
            int fd = -1;
            {
                std::lock_guard<std::mutex> lk(mu_);
                std::swap(fd, client_fd_);
            }
            if (fd >= 0)
            {
                ipc::shutdown_socket(fd);
                ipc::close_socket(fd);
            }
        }

    private:
        void accept_loop()
        {
            while (running_.load())
            {
                const int fd = ipc::accept_socket(listen_fd_);
                if (fd < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return;
                }
                ipc::disable_sigpipe(fd);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    client_fd_ = fd;
                }
                connections_.fetch_add(1);
                client_loop(fd);
                // client_loop returns when the client disconnected (or we
                // closed the socket via drop_client / stop).
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (client_fd_ == fd)
                        client_fd_ = -1;
                }
            }
        }

        void client_loop(int fd)
        {
            while (running_.load())
            {
                std::vector<std::uint8_t> bytes;
                const int rc = ipc::read_frame(fd, bytes);
                if (rc <= 0)
                    return;
                auto frame = plug::decode(bytes.data(), bytes.size());
                if (!frame)
                    return;
                switch (frame->kind)
                {
                case plug::Kind::Register:
                {
                    registers_.fetch_add(1);
                    if (const auto *r = std::get_if<plug::RegisterRequest>(&frame->payload))
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        last_register_ = *r;
                    }
                    // Always-OK RegisterAck unless test poisoned it.
                    plug::Frame ack;
                    ack.kind = plug::Kind::RegisterAck;
                    ack.correlation_id = frame->correlation_id;
                    plug::RegisterAck body;
                    body.plugin_id = "y-llm-bridge";
                    body.agent_version = "test-0.0.1";
                    body.server_capabilities.max_message_bytes = plug::kMaxMessageBytes;
                    ack.payload = std::move(body);
                    auto out = plug::encode(ack);
                    (void)ipc::write_frame(fd, out);
                    break;
                }
                case plug::Kind::Heartbeat:
                {
                    heartbeats_.fetch_add(1);
                    plug::Frame ack;
                    ack.kind = plug::Kind::HeartbeatAck;
                    ack.correlation_id = frame->correlation_id;
                    ack.payload = plug::HeartbeatAck{};
                    auto out = plug::encode(ack);
                    (void)ipc::write_frame(fd, out);
                    break;
                }
                case plug::Kind::ReplyText:
                {
                    replies_.fetch_add(1);
                    if (const auto *r = std::get_if<plug::ReplyTextRequest>(&frame->payload))
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        last_reply_ = *r;
                    }
                    plug::Frame ack;
                    ack.kind = plug::Kind::ReplyAck;
                    ack.correlation_id = frame->correlation_id;
                    if (const auto *reply = std::get_if<plug::ReplyTextRequest>(&frame->payload))
                    {
                        plug::ReplyAck body;
                        body.message_id = reply->message_id;
                        body.session_id = reply->session_id;
                        ack.payload = std::move(body);
                    }
                    auto out = plug::encode(ack);
                    (void)ipc::write_frame(fd, out);
                    break;
                }
                case plug::Kind::SendText:
                {
                    send_texts_.fetch_add(1);
                    plug::SendTextAck body;
                    if (const auto *s = std::get_if<plug::SendTextRequest>(&frame->payload))
                    {
                        {
                            std::lock_guard<std::mutex> lk(mu_);
                            last_send_text_ = *s;
                        }
                        body.message_id = s->message_id;
                        body.session_id = s->session_id;
                        body.delivered = true;
                    }
                    else
                    {
                        body.delivered = false;
                        body.error = "malformed_send_text";
                    }
                    plug::Frame ack;
                    ack.kind = plug::Kind::SendTextAck;
                    ack.correlation_id = frame->correlation_id;
                    ack.payload = std::move(body);
                    auto out = plug::encode(ack);
                    (void)ipc::write_frame(fd, out);
                    break;
                }
                case plug::Kind::SkillUpdate:
                {
                    skill_updates_.fetch_add(1);
                    std::string rejected;
                    if (const auto *update =
                            std::get_if<plug::SkillUpdateRequest>(&frame->payload))
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        last_skill_update_ = *update;
                        for (const auto &skill : update->skills)
                        {
                            if (skill.name == rejected_skill_)
                            {
                                rejected = skill.name;
                                break;
                            }
                        }
                    }
                    if (!rejected.empty())
                    {
                        plug::Frame error;
                        error.kind = plug::Kind::Error;
                        error.correlation_id = frame->correlation_id;
                        plug::ErrorResponse body;
                        body.code = 22; // ErrorCode::SkillNameConflict
                        body.message = "skill '" + rejected +
                                       "' is owned by another plugin";
                        error.payload = std::move(body);
                        auto out = plug::encode(error);
                        (void)ipc::write_frame(fd, out);
                    }
                    break;
                }
                case plug::Kind::Unregister:
                {
                    unregisters_.fetch_add(1);
                    plug::Frame ack;
                    ack.kind = plug::Kind::UnregisterAck;
                    ack.correlation_id = frame->correlation_id;
                    ack.payload = plug::UnregisterAck{};
                    auto out = plug::encode(ack);
                    (void)ipc::write_frame(fd, out);
                    return;
                }
                default:
                    break;
                }
            }
        }

        std::string socket_path_;
        int listen_fd_ = -1;
        std::atomic<bool> running_{false};
        std::thread thread_;

        mutable std::mutex mu_;
        int client_fd_ = -1;
        std::optional<plug::RegisterRequest> last_register_;
        std::optional<plug::ReplyTextRequest> last_reply_;
        std::optional<plug::SendTextRequest> last_send_text_;
        std::optional<plug::SkillUpdateRequest> last_skill_update_;
        std::string rejected_skill_;

        std::atomic<std::size_t> connections_{0};
        std::atomic<std::size_t> registers_{0};
        std::atomic<std::size_t> heartbeats_{0};
        std::atomic<std::size_t> replies_{0};
        std::atomic<std::size_t> send_texts_{0};
        std::atomic<std::size_t> skill_updates_{0};
        std::atomic<std::size_t> unregisters_{0};
    };

    // ---------------------------------------------------------------------------
    // Test fixture
    // ---------------------------------------------------------------------------

    struct Fixture
    {
        std::string socket_path;
        std::unique_ptr<MockDaemon> daemon;

        Fixture()
        {
            socket_path = test_support::unique_tmp_path("y-llm-bridge-test-");
            daemon = std::make_unique<MockDaemon>(socket_path);
            REQUIRE(daemon->start());
        }
        ~Fixture()
        {
            daemon.reset();
            std::error_code ec;
            fs::remove(socket_path, ec);
        }
    };

    class BlockingSkill final : public y_llm_bridge::Skill
    {
    public:
        std::string name() const override { return "slow"; }
        std::string description() const override { return "blocking test skill"; }

        bool handle(const plug::DeliverEvent &d,
                    const y_llm_bridge::ReplyChannel &out) override
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                started_ = true;
                message_id_ = d.message_id;
                session_id_ = d.session_id;
            }
            cv_.notify_all();

            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]
                     { return release_; });
            plug::ReplyTextRequest reply;
            reply.message_id = message_id_;
            reply.session_id = session_id_;
            reply.text = "slow done";
            lk.unlock();
            return out(reply);
        }

        bool wait_started(std::chrono::milliseconds budget)
        {
            std::unique_lock<std::mutex> lk(mu_);
            return cv_.wait_for(lk, budget, [this]
                                { return started_; });
        }

        void release()
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                release_ = true;
            }
            cv_.notify_all();
        }

    private:
        std::mutex mu_;
        std::condition_variable cv_;
        bool started_ = false;
        bool release_ = false;
        std::string message_id_;
        std::string session_id_;
    };

    class DistinctBlockingSkill final : public y_llm_bridge::Skill
    {
    public:
        std::string name() const override { return "distinct"; }
        std::string description() const override { return "distinct blocking skill"; }

        bool handle(const plug::DeliverEvent &d,
                    const y_llm_bridge::ReplyChannel &out) override
        {
            bool block_this_turn = false;
            {
                std::unique_lock<std::mutex> lk(mu_);
                ++started_count_;
                if (started_count_ == 1)
                {
                    first_started_ = true;
                    block_this_turn = true;
                }
                cv_.notify_all();
                if (block_this_turn)
                {
                    cv_.wait(lk, [this]
                             { return release_; });
                }
            }

            plug::ReplyTextRequest reply;
            reply.message_id = d.message_id;
            reply.session_id = d.session_id;
            reply.text = "answer:" + d.command_args;
            return out(reply);
        }

        bool wait_first_started(std::chrono::milliseconds budget)
        {
            std::unique_lock<std::mutex> lk(mu_);
            return cv_.wait_for(lk, budget, [this]
                                { return first_started_; });
        }

        void release()
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                release_ = true;
            }
            cv_.notify_all();
        }

    private:
        std::mutex mu_;
        std::condition_variable cv_;
        std::size_t started_count_ = 0;
        bool first_started_ = false;
        bool release_ = false;
    };

    class CancelAwareSkill final : public y_llm_bridge::Skill
    {
    public:
        std::string name() const override { return "cancel"; }
        std::string description() const override { return "cancel-aware test skill"; }

        bool handle(const plug::DeliverEvent &,
                    const y_llm_bridge::ReplyChannel &) override
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                started_ = true;
            }
            cv_.notify_all();

            const auto deadline = std::chrono::steady_clock::now() + 3s;
            while (std::chrono::steady_clock::now() < deadline)
            {
                auto *tok = y_llm_bridge::g_dispatch_cancel_token;
                if (tok && tok->load(std::memory_order_relaxed))
                {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        cancelled_ = true;
                    }
                    cv_.notify_all();
                    return false;
                }
                std::this_thread::sleep_for(5ms);
            }
            return false;
        }

        bool wait_started(std::chrono::milliseconds budget)
        {
            std::unique_lock<std::mutex> lk(mu_);
            return cv_.wait_for(lk, budget, [this]
                                { return started_; });
        }

        bool wait_cancelled(std::chrono::milliseconds budget)
        {
            std::unique_lock<std::mutex> lk(mu_);
            return cv_.wait_for(lk, budget, [this]
                                { return cancelled_; });
        }

    private:
        std::mutex mu_;
        std::condition_variable cv_;
        bool started_ = false;
        bool cancelled_ = false;
    };

    // Block until pred() returns true or `budget` elapses. Used for polling
    // state mutated by other threads.
    template <typename F>
    bool wait_until(F pred, std::chrono::milliseconds budget,
                    std::chrono::milliseconds tick = 5ms)
    {
        const auto deadline = std::chrono::steady_clock::now() + budget;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
                return true;
            std::this_thread::sleep_for(tick);
        }
        return pred();
    }

    y_llm_bridge::PluginClient::Config make_cfg(const std::string &sock,
                                                std::chrono::milliseconds hb = 50ms,
                                                std::chrono::milliseconds reconnect = 20ms)
    {
        y_llm_bridge::PluginClient::Config c;
        c.socket_path = sock;
        c.plugin_id = "y-llm-bridge";
        c.plugin_token = "test-token";
        c.heartbeat_interval = hb;
        c.register_timeout = 1s;
        c.reconnect_initial = reconnect;
        c.reply_ack_timeout = 1s;
        c.capabilities.max_in_flight = 2;
        return c;
    }

} // namespace

// -----------------------------------------------------------------------------
// 1. Full handshake — Register → RegisterAck; skill descriptors transmitted.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: completes Register handshake on connect", "[handshake]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());

    REQUIRE(client.start());

    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));
    REQUIRE(fx.daemon->registers() == 1);

    auto reg = fx.daemon->last_register();
    REQUIRE(reg.has_value());
    REQUIRE(reg->plugin_id == "y-llm-bridge");
    REQUIRE(reg->plugin_token == "test-token");
    REQUIRE(reg->capabilities.max_in_flight == 2);
    REQUIRE(reg->skills.size() == 1);
    REQUIRE(reg->skills[0].name == "echo");

    client.stop();
}

TEST_CASE("plugin-client: live skill add and remove publish full snapshots",
          "[handshake][skill-update]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    auto live = std::make_shared<BlockingSkill>();
    REQUIRE(client.add_skill_live(live));
    REQUIRE_FALSE(client.add_skill_live(live));
    REQUIRE(wait_until([&]
                       { return fx.daemon->skill_updates() == 1; }, 1s));
    auto added = fx.daemon->last_skill_update();
    REQUIRE(added.has_value());
    REQUIRE(added->skills.size() == 2);
    REQUIRE(added->skills[0].name == "echo");
    REQUIRE(added->skills[1].name == "slow");

    REQUIRE(client.remove_skill_live("echo"));
    REQUIRE_FALSE(client.remove_skill_live("missing"));
    REQUIRE(wait_until([&]
                       { return fx.daemon->skill_updates() == 2; }, 1s));
    auto removed = fx.daemon->last_skill_update();
    REQUIRE(removed.has_value());
    REQUIRE(removed->skills.size() == 1);
    REQUIRE(removed->skills[0].name == "slow");

    client.stop();
}

TEST_CASE("plugin-client: disconnected live mutation is sent by reconnect Register",
          "[handshake][skill-update][reconnect]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    fx.daemon->drop_client();
    REQUIRE(client.add_skill_live(std::make_shared<BlockingSkill>()));
    REQUIRE(wait_until([&]
                       { return client.registrations() == 2; }, 3s));
    auto registration = fx.daemon->last_register();
    REQUIRE(registration.has_value());
    REQUIRE(registration->skills.size() == 2);
    REQUIRE(registration->skills[0].name == "echo");
    REQUIRE(registration->skills[1].name == "slow");

    client.stop();
}

TEST_CASE("plugin-client: daemon skill conflict rolls back the rejected live name",
          "[handshake][skill-update][conflict]")
{
    Fixture fx;
    fx.daemon->reject_skill("slow");
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    REQUIRE(client.add_skill_live(std::make_shared<BlockingSkill>()));
    // First snapshot is rejected; the client removes only `slow` and sends a
    // clean full snapshot, leaving the MCP endpoint itself unaffected.
    REQUIRE(wait_until([&]
                       { return fx.daemon->skill_updates() >= 2; }, 1s));
    auto clean = fx.daemon->last_skill_update();
    REQUIRE(clean.has_value());
    REQUIRE(clean->skills.size() == 1);
    CHECK(clean->skills.front().name == "echo");
    REQUIRE_FALSE(client.remove_skill_live("slow"));

    client.stop();
}

// -----------------------------------------------------------------------------
// 1b. send_text image plumbing — image_b64/image_type round-trip through
//     the proto codec to the daemon. The alert pump pushes a rendered
//     chart this way; assert the optional fields survive encode → decode.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: send_text carries image_b64 + image_type through the wire",
          "[handshake][sendtext][image]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    auto res = client.send_text("00112233445566778899aabbccddeeff",
                                "weekday-evening load is climbing",
                                /*message_id=*/{}, 1s, /*suppress_push=*/false,
                                /*image_b64=*/"iVBORw0KGgoFAKE",
                                /*image_type=*/"png");
    REQUIRE(res.ok);

    REQUIRE(wait_until([&]
                       { return fx.daemon->send_texts() == 1; }, 2s));
    auto got = fx.daemon->last_send_text();
    REQUIRE(got.has_value());
    REQUIRE(got->text == "weekday-evening load is climbing");
    REQUIRE(got->image_b64 == "iVBORw0KGgoFAKE");
    REQUIRE(got->image_type == "png");

    client.stop();
}

// -----------------------------------------------------------------------------
// 2. Echo dispatch — Deliver round trips through SkillEcho into a ReplyText.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: routes Deliver to echo skill and emits ReplyText",
          "[handshake][dispatch]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    plug::Frame d;
    d.kind = plug::Kind::Deliver;
    plug::DeliverEvent body;
    body.message_id = "msg-1";
    body.session_id = "ses-1";
    body.text = "/echo hello world";
    body.is_command = true;
    body.command_name = "echo";
    body.command_args = "hello world";
    d.payload = std::move(body);
    REQUIRE(fx.daemon->send(d));

    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() == 1; }, 2s));
    auto rep = fx.daemon->last_reply();
    REQUIRE(rep.has_value());
    REQUIRE(rep->message_id == "msg-1");
    REQUIRE(rep->session_id == "ses-1");
    REQUIRE(rep->text == "hello world");

    client.stop();
}

// -----------------------------------------------------------------------------
// 3. Heartbeats — emitted under sustained idle at configured cadence.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: emits Heartbeat under sustained idle", "[handshake][heartbeat]")
{
    Fixture fx;
    // Heartbeat cadence dialed to 30ms so the test stays under 1s.
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path, 30ms));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    // Wait for the mock daemon to observe heartbeats, not just for the
    // client to queue writes locally, so the assertion is not racy.
    REQUIRE(wait_until([&]
                       { return fx.daemon->heartbeats() >= 3; }, 1s));
    REQUIRE(fx.daemon->heartbeats() >= 3);

    client.stop();
}

TEST_CASE("plugin-client: slow session skill does not block heartbeats",
          "[handshake][dispatch][heartbeat]")
{
    Fixture fx;
    auto slow = std::make_shared<BlockingSkill>();
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path, 30ms));
    client.add_skill(slow);
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    plug::Frame d;
    d.kind = plug::Kind::Deliver;
    plug::DeliverEvent body;
    body.message_id = "slow-msg-1";
    body.session_id = "session-a";
    body.text = "/slow wait";
    body.is_command = true;
    body.command_name = "slow";
    body.command_args = "wait";
    d.payload = std::move(body);
    REQUIRE(fx.daemon->send(d));

    REQUIRE(slow->wait_started(2s));
    REQUIRE(wait_until([&]
                       { return client.heartbeats_sent() >= 2; }, 1s));
    REQUIRE(fx.daemon->replies() == 0);

    slow->release();
    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() == 1; }, 2s));
    auto rep = fx.daemon->last_reply();
    REQUIRE(rep.has_value());
    REQUIRE(rep->message_id == "slow-msg-1");
    REQUIRE(rep->session_id == "session-a");
    REQUIRE(rep->text == "slow done");

    client.stop();
}

TEST_CASE("plugin-client: per-session lane caps at kMaxPendingPerSessionLane, "
          "rejecting excess with 'too many pending' reply",
          "[handshake][dispatch][backpressure]")
{
    Fixture fx;
    auto slow = std::make_shared<BlockingSkill>();
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path, /*hb=*/200ms));
    client.add_skill(slow);
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    constexpr std::size_t kCap =
        y_llm_bridge::PluginClient::kMaxPendingPerSessionLane;

    auto send_deliver = [&](const std::string &mid)
    {
        plug::Frame d;
        d.kind = plug::Kind::Deliver;
        plug::DeliverEvent body;
        body.message_id = mid;
        body.session_id = "burst-session";
        body.text = "/slow wait";
        body.is_command = true;
        body.command_name = "slow";
        body.command_args = "wait";
        d.payload = std::move(body);
        REQUIRE(fx.daemon->send(d));
    };

    // 1) Item 0 occupies the lane (BlockingSkill blocks).
    send_deliver("msg-000");
    REQUIRE(slow->wait_started(2s));    // lane is now parked in handle()
    REQUIRE(fx.daemon->replies() == 0); // nothing has finished yet

    // 2) Push exactly kCap more items. They should all queue successfully —
    //    the cap admits items 1..kCap into the deque.
    for (std::size_t i = 1; i <= kCap; ++i)
    {
        send_deliver("msg-q" + std::to_string(i));
    }

    // 3) The very next push must overflow. The bridge rejects it inline
    //    with a "too many pending requests" reply carrying the offending
    //    message_id back to the peer.
    send_deliver("msg-overflow");

    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() == 1; }, 2s));
    auto rejection = fx.daemon->last_reply();
    REQUIRE(rejection.has_value());
    REQUIRE(rejection->message_id == "msg-overflow");
    REQUIRE(rejection->session_id == "burst-session");
    REQUIRE(rejection->text.find("too many pending") != std::string::npos);

    // 4) Confirm the lane is still healthy: releasing BlockingSkill drains
    //    the kCap queued items plus the original in-flight one. Each
    //    finishes ~immediately once release_ is set. Total replies:
    //    1 (overflow rejection) + 1 (msg-000) + kCap (queued).
    slow->release();
    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() >= 1u + 1u + kCap; }, 3s));

    // (Heartbeat-during-slow-skill is already covered by the dedicated
    // test above; not duplicating that assertion here.)

    client.stop();
}

TEST_CASE("plugin-client: detached queued user turn notifies immediately and answers with SendText",
          "[handshake][dispatch][analyst][regression]")
{
    Fixture fx;
    auto slow = std::make_shared<BlockingSkill>();
    auto cfg = make_cfg(fx.socket_path, /*hb=*/200ms);
    cfg.detach_queued_deliver_replies = true;
    cfg.detached_reply_excluded_sessions = {"vault-session"};
    y_llm_bridge::PluginClient client(std::move(cfg));
    client.add_skill(slow);
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    auto send_slow = [&](const std::string &mid)
    {
        plug::Frame d;
        d.kind = plug::Kind::Deliver;
        plug::DeliverEvent body;
        body.message_id = mid;
        body.session_id = "user-session";
        body.text = "/slow wait";
        body.is_command = true;
        body.command_name = "slow";
        body.command_args = "wait";
        d.payload = std::move(body);
        REQUIRE(fx.daemon->send(d));
    };

    send_slow("user-1");
    REQUIRE(slow->wait_started(2s));
    REQUIRE(fx.daemon->replies() == 0);

    send_slow("user-2");

    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() == 1; }, 2s));
    auto queued_notice = fx.daemon->last_reply();
    REQUIRE(queued_notice.has_value());
    REQUIRE(queued_notice->message_id == "user-2");
    REQUIRE(queued_notice->session_id == "user-session");
    REQUIRE_FALSE(queued_notice->acknowledged);
    REQUIRE(queued_notice->text.find("queued") != std::string::npos);
    REQUIRE(fx.daemon->send_texts() == 0);

    slow->release();
    REQUIRE(wait_until([&]
                       { return fx.daemon->send_texts() == 1 && fx.daemon->replies() >= 2; }, 3s));
    auto sent = fx.daemon->last_send_text();
    REQUIRE(sent.has_value());
    REQUIRE(sent->session_id == "user-session");
    REQUIRE(sent->text == "slow done");

    client.stop();
}

TEST_CASE("plugin-client: detached queued answer uses queued turn text",
          "[handshake][dispatch][analyst][regression]")
{
    Fixture fx;
    auto skill = std::make_shared<DistinctBlockingSkill>();
    auto cfg = make_cfg(fx.socket_path, /*hb=*/200ms);
    cfg.detach_queued_deliver_replies = true;
    cfg.detached_reply_excluded_sessions = {"vault-session"};
    y_llm_bridge::PluginClient client(std::move(cfg));
    client.add_skill(skill);
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    auto send_distinct = [&](const std::string &mid,
                             const std::string &args)
    {
        plug::Frame d;
        d.kind = plug::Kind::Deliver;
        plug::DeliverEvent body;
        body.message_id = mid;
        body.session_id = "user-session";
        body.text = "/distinct " + args;
        body.is_command = true;
        body.command_name = "distinct";
        body.command_args = args;
        d.payload = std::move(body);
        REQUIRE(fx.daemon->send(d));
    };

    send_distinct("user-1", "first question");
    REQUIRE(skill->wait_first_started(2s));
    send_distinct("user-2", "second question");

    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() == 1; }, 2s));
    auto queued_notice = fx.daemon->last_reply();
    REQUIRE(queued_notice.has_value());
    REQUIRE(queued_notice->message_id == "user-2");
    REQUIRE(queued_notice->text.find("queued") != std::string::npos);

    skill->release();
    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() >= 2 && fx.daemon->send_texts() == 1; }, 3s));

    auto first_reply = fx.daemon->last_reply();
    REQUIRE(first_reply.has_value());
    REQUIRE(first_reply->message_id == "user-1");
    REQUIRE(first_reply->text == "answer:first question");

    auto second_send = fx.daemon->last_send_text();
    REQUIRE(second_send.has_value());
    REQUIRE(second_send->session_id == "user-session");
    REQUIRE(second_send->text == "answer:second question");

    client.stop();
}

TEST_CASE("plugin-client: excluded vault session keeps ReplyText grants",
          "[handshake][dispatch][analyst][regression]")
{
    Fixture fx;
    auto slow = std::make_shared<BlockingSkill>();
    auto cfg = make_cfg(fx.socket_path, /*hb=*/200ms);
    cfg.detach_queued_deliver_replies = true;
    cfg.detached_reply_excluded_sessions = {"vault-session"};
    y_llm_bridge::PluginClient client(std::move(cfg));
    client.add_skill(slow);
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    auto send_vault = [&](const std::string &mid)
    {
        plug::Frame d;
        d.kind = plug::Kind::Deliver;
        plug::DeliverEvent body;
        body.message_id = mid;
        body.session_id = "vault-session";
        body.text = "/slow wait";
        body.is_command = true;
        body.command_name = "slow";
        body.command_args = "wait";
        d.payload = std::move(body);
        REQUIRE(fx.daemon->send(d));
    };

    send_vault("vault-1");
    REQUIRE(slow->wait_started(2s));
    send_vault("vault-2");

    REQUIRE_FALSE(wait_until([&]
                             { return fx.daemon->replies() > 0 || fx.daemon->send_texts() > 0; }, 150ms));

    slow->release();
    REQUIRE(wait_until([&]
                       { return fx.daemon->replies() >= 2; }, 3s));
    REQUIRE(fx.daemon->send_texts() == 0);
    auto last = fx.daemon->last_reply();
    REQUIRE(last.has_value());
    REQUIRE(last->session_id == "vault-session");
    REQUIRE_FALSE(last->acknowledged);
    REQUIRE(last->text == "slow done");

    client.stop();
}

// -----------------------------------------------------------------------------
// 4. Reconnect — when the socket drops, the client reconnects and
//    re-registers automatically.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: reconnects + re-registers after socket drop",
          "[handshake][reconnect]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path,
                                               /*hb=*/100ms,
                                               /*reconnect=*/10ms));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    // Forcibly drop the client connection on the mock side. The client's
    // read loop should observe EOF and re-enter the reconnect path.
    fx.daemon->drop_client();

    REQUIRE(wait_until([&]
                       { return client.registrations() == 2; }, 3s));
    REQUIRE(fx.daemon->connections() == 2);
    REQUIRE(fx.daemon->registers() == 2);

    // Second Register should also carry the echo skill descriptor — i.e. the
    // bridge re-publishes its skill list, not just re-opens the socket.
    auto reg = fx.daemon->last_register();
    REQUIRE(reg.has_value());
    REQUIRE(reg->skills.size() == 1);
    REQUIRE(reg->skills[0].name == "echo");

    client.stop();
}

TEST_CASE("plugin-client: socket loss cancels old connection lane work",
          "[handshake][reconnect][cancel]")
{
    Fixture fx;
    auto skill = std::make_shared<CancelAwareSkill>();
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path,
                                               /*hb=*/100ms,
                                               /*reconnect=*/10ms));
    client.add_skill(skill);
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    plug::Frame d;
    d.kind = plug::Kind::Deliver;
    plug::DeliverEvent body;
    body.message_id = "cancel-on-drop";
    body.session_id = "session-drop";
    body.text = "/cancel wait";
    body.is_command = true;
    body.command_name = "cancel";
    body.command_args = "wait";
    d.payload = std::move(body);
    REQUIRE(fx.daemon->send(d));
    REQUIRE(skill->wait_started(2s));

    fx.daemon->drop_client();

    REQUIRE(skill->wait_cancelled(2s));
    REQUIRE(wait_until([&]
                       { return client.registrations() == 2; }, 3s));
    REQUIRE(fx.daemon->replies() == 0);

    client.stop();
}

// -----------------------------------------------------------------------------
// 5. Reconnect during daemon-unavailable window — client backs off until
//    the daemon comes back, then registers successfully.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: backs off when daemon is unavailable, then connects",
          "[handshake][reconnect]")
{
    const std::string socket_path =
        test_support::unique_tmp_path("y-llm-bridge-deferred-");

    // Start the client BEFORE the daemon exists — connect() will fail with
    // ENOENT, the client should back off and retry.
    y_llm_bridge::PluginClient client(make_cfg(socket_path,
                                               /*hb=*/100ms,
                                               /*reconnect=*/10ms));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());

    // No registrations yet (daemon is absent).
    std::this_thread::sleep_for(50ms);
    REQUIRE(client.registrations() == 0);

    // Bring up the mock daemon.
    MockDaemon daemon(socket_path);
    REQUIRE(daemon.start());

    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 3s));
    REQUIRE(daemon.registers() == 1);

    client.stop();
    daemon.stop();
    std::error_code ec;
    fs::remove(socket_path, ec);
}

// -----------------------------------------------------------------------------
// 6. Graceful shutdown — stop() sends an Unregister before closing.
// -----------------------------------------------------------------------------

TEST_CASE("plugin-client: stop() sends Unregister to the daemon",
          "[handshake][shutdown]")
{
    Fixture fx;
    y_llm_bridge::PluginClient client(make_cfg(fx.socket_path));
    client.add_skill(std::make_shared<y_llm_bridge::SkillEcho>());
    REQUIRE(client.start());
    REQUIRE(wait_until([&]
                       { return client.registrations() == 1; }, 2s));

    client.stop();
    // wait_until on the mock side because Unregister is delivered to the
    // mock asynchronously from stop()'s perspective (sent right before
    // shutdown(2) on the socket).
    REQUIRE(wait_until([&]
                       { return fx.daemon->unregisters() == 1; }, 1s));
}
