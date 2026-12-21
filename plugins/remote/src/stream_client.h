// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// stream/1 connection to yagentd.
//
// Registers on the plugin socket with capabilities.features = ["stream/1",
// "media/1", "delivery/1"] and the requested bind_sessions, and refuses to continue unless
// the RegisterAck echoes stream/1 (an older daemon simply omits it). media/1
// (files, and frames big enough for them) is optional: media() says whether
// the daemon confirmed it. After
// that a reader thread turns inbound frames into events for the wrapper's
// single-threaded loop, and a writer thread writes what the loop sends, in
// order: the daemon handles a SendText — its upload to the relay included —
// before it reads the next frame, so a write can wait for seconds, and the
// loop (the program's output, the local terminal) must not wait with it.
#pragma once

#include "agent/plugin_proto.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace yrun
{
    struct StreamConfig
    {
        std::string socket_path;
        std::string plugin_id; // "agent.<name>"
        std::string token;
        std::vector<std::string> sessions;
        // One line shown next to /<name> in the phone's /help (and command list).
        std::string description;
    };

    struct RegisterOutcome
    {
        bool ok = false;
        std::string error;         // human-readable
        bool incompatible = false; // daemon lacks stream/1 → exit 5
        bool lease_held = false;   // another wrapper is running this agent
        bool refused = false;      // the daemon does not know this agent or its token (or disabled it)
        agent::plugin::RegisterAck ack;
    };

    class StreamClient
    {
    public:
        StreamClient() = default;
        ~StreamClient();
        StreamClient(const StreamClient &) = delete;
        StreamClient &operator=(const StreamClient &) = delete;

        // Connect, register and wait (≤ timeout_ms) for the ack. On success
        // the reader thread is running and `wake_fd` gets a byte per event.
        RegisterOutcome connect(const StreamConfig &cfg, int wake_fd, int timeout_ms = 10000);

        bool connected() const { return fd_ >= 0 && !closed_.load(); }

        // The daemon confirmed media/1: files go both ways, in frames up to
        // kMaxMediaFrameBytes.
        bool media() const { return media_; }

        // The daemon confirmed delivery/1: a DeliveryNotice says the phone
        // has a message (its D;). Without it nothing says so.
        bool delivery() const { return delivery_; }

        // Queue a frame for the writer thread (never blocks). False once the
        // connection is dead, or while kMaxQueuedBytes are still unwritten;
        // a write that fails later closes the connection, as a read does.
        bool send(const agent::plugin::Frame &f);
        std::uint64_t next_correlation() { return ++corr_; }

        // Drain frames the reader thread queued. A std::nullopt entry means the
        // connection closed.
        std::vector<std::optional<agent::plugin::Frame>> drain();

        // Polite goodbye (Unregister) and teardown. Idempotent.
        void close(bool unregister);

        static constexpr std::size_t kMaxQueuedBytes = 64u << 20;

    private:
        void reader_loop();
        void writer_loop();

        int fd_ = -1;
        int wake_fd_ = -1;
        bool media_ = false;
        bool delivery_ = false;
        std::atomic<bool> closed_{false};
        std::atomic<std::uint64_t> corr_{100};
        std::mutex queue_mu_;
        std::deque<std::optional<agent::plugin::Frame>> queue_;
        std::thread reader_;
        // Frames for the writer thread.
        std::mutex out_mu_;
        std::condition_variable out_cv_;
        std::deque<std::vector<std::uint8_t>> out_;
        std::size_t out_bytes_ = 0;
        bool writer_stop_ = false;
        std::thread writer_;
    };

} // namespace yrun
