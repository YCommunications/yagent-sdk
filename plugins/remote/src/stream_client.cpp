// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// stream/1 client — see stream_client.h.
#include "stream_client.h"

#include "agent/plugin_ipc.h"
#include "common.h"
#include "platform/platform.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>

namespace yrun
{
    namespace plugin = agent::plugin;
    namespace ipc = agent::plugin::ipc;

    StreamClient::~StreamClient()
    {
        close(false);
    }

    RegisterOutcome StreamClient::connect(const StreamConfig &cfg, int wake_fd, int timeout_ms)
    {
        RegisterOutcome out;
        wake_fd_ = wake_fd;

        // Never inherited by the wrapped child (the SDK's sockets never are).
        const int fd = ipc::connect_unix(cfg.socket_path);
        if (fd < 0)
        {
            if (errno == ENAMETOOLONG)
                out.error = "plugin socket path too long: " + cfg.socket_path;
            else
                out.error = "cannot connect to yagentd at '" + cfg.socket_path +
                            "': " + std::strerror(errno) + ". Check that the Y Agent daemon is running.";
            return out;
        }
        ipc::disable_sigpipe(fd);
        ipc::set_send_timeout(fd, std::chrono::seconds(5));

        plugin::Frame reg;
        reg.kind = plugin::Kind::Register;
        reg.correlation_id = 1;
        plugin::RegisterRequest body;
        body.plugin_id = cfg.plugin_id;
        body.plugin_token = cfg.token;
        body.sdk_name = "y-run";
        body.sdk_version = kVersion;
        body.capabilities.max_in_flight = 8;
        body.capabilities.features = {plugin::kFeatureStream1, plugin::kFeatureMedia1, plugin::kFeatureDelivery1};
        body.capabilities.max_inbound_bytes = static_cast<std::uint32_t>(plugin::kMaxMediaFrameBytes);
        body.bind_sessions = cfg.sessions;
        // Our self-description: the daemon lists it in /help for the granted
        // sessions and never publishes it as a global skill.
        {
            const std::string name = cfg.plugin_id.substr(cfg.plugin_id.find('.') + 1);
            plugin::Skill self;
            self.name = name;
            self.description = cfg.description;
            self.args_help = "/" + name + " /help";
            body.skills.push_back(std::move(self));
        }
        reg.payload = std::move(body);
        if (!plugin::ipc::write_frame(fd, plugin::encode(reg)))
        {
            ipc::close_socket(fd);
            out.error = "yagentd closed the connection before agent registration completed";
            return out;
        }

        // Wait for RegisterAck or Error. The daemon installs the connection
        // just before it writes the ack, so a Deliver (or a BindNotice) can
        // arrive first: keep those for the loop instead of failing.
        std::optional<plugin::Frame> frame;
        std::deque<std::optional<plugin::Frame>> early;
        const std::uint64_t deadline = mono_ms() + static_cast<std::uint64_t>(timeout_ms);
        while (!frame)
        {
            const std::uint64_t now = mono_ms();
            ipc::PollFd pfd{fd, ipc::kPollIn, 0};
            if (now >= deadline ||
                ipc::poll_sockets(&pfd, 1, static_cast<int>(deadline - now)) <= 0)
            {
                ipc::close_socket(fd);
                out.error = "yagentd did not confirm agent registration within " +
                            std::to_string(timeout_ms / 1000) + " seconds";
                return out;
            }
            // media/1 was asked for, so a Deliver queued just before the ack
            // may already be a large one.
            std::vector<std::uint8_t> bytes;
            if (plugin::ipc::read_frame(fd, bytes, plugin::ipc::kMaxMediaFrameBytes) <= 0)
            {
                ipc::close_socket(fd);
                out.error = "yagentd closed the connection before agent registration completed";
                return out;
            }
            auto f = plugin::decode(bytes.data(), bytes.size());
            if (!f)
                continue;
            if (f->kind == plugin::Kind::RegisterAck || f->kind == plugin::Kind::Error)
                frame = std::move(f);
            else
                early.push_back(std::move(f));
        }
        if (frame->kind == plugin::Kind::Error)
        {
            const auto &e = std::get<plugin::ErrorResponse>(frame->payload);
            out.error = e.message;
            out.lease_held = e.code == static_cast<std::uint32_t>(plugin::ErrorCode::LeaseHeld);
            out.refused = e.code == static_cast<std::uint32_t>(plugin::ErrorCode::Unauthorized);
            ipc::close_socket(fd);
            return out;
        }
        if (frame->kind != plugin::Kind::RegisterAck)
        {
            ipc::close_socket(fd);
            out.error = "yagentd sent an unexpected response to agent registration";
            return out;
        }
        out.ack = std::get<plugin::RegisterAck>(frame->payload);
        const auto &features = out.ack.server_capabilities.features;
        if (std::find(features.begin(), features.end(), plugin::kFeatureStream1) == features.end())
        {
            // No fallback to plain v1: it would deliver without seq or grants.
            plugin::Frame bye;
            bye.kind = plugin::Kind::Unregister;
            bye.payload = plugin::UnregisterRequest{"incompatible"};
            (void)plugin::ipc::write_frame(fd, plugin::encode(bye));
            ipc::close_socket(fd);
            out.incompatible = true;
            out.error = "yagentd does not support remote control (stream/1). Upgrade Y Agent and restart its daemon.";
            return out;
        }

        media_ = std::find(features.begin(), features.end(), plugin::kFeatureMedia1) != features.end();
        delivery_ = std::find(features.begin(), features.end(), plugin::kFeatureDelivery1) != features.end();
        // From here on only the writer thread writes. The daemon may be
        // busy uploading (up to a minute or more on a bad relay): waiting
        // that long is fine there; a dead daemon is seen by the reader.
        ipc::set_send_timeout(fd, std::chrono::seconds(180));
        fd_ = fd;
        closed_.store(false);
        {
            std::lock_guard<std::mutex> lk(out_mu_);
            out_.clear();
            out_bytes_ = 0;
            writer_stop_ = false;
        }
        {
            std::lock_guard<std::mutex> lk(queue_mu_);
            for (auto &f : early)
                queue_.push_back(std::move(f));
        }
        if (!early.empty())
            os::post_event(wake_fd_, 'f');
        reader_ = std::thread([this]
                              { reader_loop(); });
        writer_ = std::thread([this]
                              { writer_loop(); });
        out.ok = true;
        return out;
    }

    bool StreamClient::send(const plugin::Frame &f)
    {
        if (fd_ < 0 || closed_.load())
            return false;
        std::vector<std::uint8_t> bytes = plugin::encode(f);
        {
            std::lock_guard<std::mutex> lk(out_mu_);
            if (writer_stop_ || out_bytes_ + bytes.size() > kMaxQueuedBytes)
                return false;
            out_bytes_ += bytes.size();
            out_.push_back(std::move(bytes));
        }
        out_cv_.notify_one();
        return true;
    }

    void StreamClient::writer_loop()
    {
        while (true)
        {
            std::vector<std::uint8_t> bytes;
            {
                std::unique_lock<std::mutex> lk(out_mu_);
                out_cv_.wait(lk, [this]
                             { return writer_stop_ || !out_.empty(); });
                if (writer_stop_)
                    return;
                bytes = std::move(out_.front());
                out_.pop_front();
                out_bytes_ -= bytes.size();
            }
            if (!plugin::ipc::write_frame(fd_, bytes))
            {
                closed_.store(true);
                // A torn frame leaves the stream unusable: wake the reader so
                // the loop sees the end now and reconnects, instead of waiting
                // for the daemon's heartbeat timeout.
                ipc::shutdown_socket(fd_);
                std::lock_guard<std::mutex> lk(out_mu_);
                out_.clear();
                out_bytes_ = 0;
                return;
            }
        }
    }

    std::vector<std::optional<plugin::Frame>> StreamClient::drain()
    {
        std::lock_guard<std::mutex> lk(queue_mu_);
        std::vector<std::optional<plugin::Frame>> out(queue_.begin(), queue_.end());
        queue_.clear();
        return out;
    }

    void StreamClient::reader_loop()
    {
        auto push = [this](std::optional<plugin::Frame> f)
        {
            {
                std::lock_guard<std::mutex> lk(queue_mu_);
                queue_.push_back(std::move(f));
            }
            os::post_event(wake_fd_, 'f');
        };
        while (!closed_.load())
        {
            std::vector<std::uint8_t> bytes;
            const int rc = plugin::ipc::read_frame(
                fd_, bytes,
                media_ ? plugin::ipc::kMaxMediaFrameBytes : plugin::ipc::kMaxFrameBytes);
            if (rc <= 0)
                break;
            auto frame = plugin::decode(bytes.data(), bytes.size());
            if (!frame)
                continue; // an unknown kind from a newer daemon: ignore
            push(std::move(frame));
        }
        closed_.store(true);
        push(std::nullopt);
    }

    void StreamClient::close(bool unregister)
    {
        if (fd_ < 0)
            return;
        if (unregister && !closed_.load())
        {
            plugin::Frame bye;
            bye.kind = plugin::Kind::Unregister;
            bye.correlation_id = next_correlation();
            bye.payload = plugin::UnregisterRequest{"shutting_down"};
            (void)send(bye);
            // Let the writer get it (and what was before it) out, then give
            // the daemon a moment to answer before the socket goes away.
            const std::uint64_t until = mono_ms() + 1500;
            while (mono_ms() < until && !closed_.load())
            {
                {
                    std::lock_guard<std::mutex> lk(out_mu_);
                    if (out_.empty())
                        break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            ipc::PollFd pfd{fd_, ipc::kPollIn, 0};
            (void)ipc::poll_sockets(&pfd, 1, 300);
        }
        closed_.store(true);
        {
            std::lock_guard<std::mutex> lk(out_mu_);
            writer_stop_ = true;
            out_.clear();
            out_bytes_ = 0;
        }
        out_cv_.notify_all();
        ipc::shutdown_socket(fd_); // wakes the reader and a blocked write, on Windows too
        if (reader_.joinable())
            reader_.join();
        if (writer_.joinable())
            writer_.join();
        ipc::close_socket(fd_);
        fd_ = -1;
    }

} // namespace yrun
