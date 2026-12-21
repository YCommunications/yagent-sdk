// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PTY child: the input queue, shared by every platform — see pty_child.h.
// Spawning, the terminal's modes and the process group are in
// platform/{posix,win}/pty_child.cpp.
#include "pty_child.h"

#include "agent/plugin_ipc.h"
#include "common.h"

#include <algorithm>
#include <cerrno>
#include <thread>

namespace yrun
{
    namespace ipc = agent::plugin::ipc;

    bool PtyChild::queue_input(std::vector<std::string> chunks, int gap_ms, bool as_typed)
    {
        if (master_ < 0)
            return false;
        if (!as_typed)
        {
            for (auto &c : chunks)
                c = terminal_keys(std::move(c));
        }
        std::size_t total = 0;
        for (const auto &c : chunks)
            total += c.size();
        if (input_bytes_ + total > kMaxQueuedInput)
            return false;
        const std::uint64_t now = mono_ms();
        bool first = true;
        for (auto &c : chunks)
        {
            if (c.empty())
                continue;
            const int gap = first ? 0 : std::max(gap_ms, 0);
            if (input_.empty())
                input_at_ = now + static_cast<std::uint64_t>(gap);
            input_bytes_ += c.size();
            input_.push_back({std::move(c), gap});
            first = false;
        }
        flush_input(now);
        return true;
    }

    void PtyChild::flush_input(std::uint64_t now_ms, bool writable)
    {
        // Once the terminal refused input (its buffer is full), only POLLOUT
        // tries again — a timer would wake the caller's loop over and over
        // while the program reads nothing. A POLLOUT that still takes nothing
        // (a platform reporting a full master writable) is polled again only
        // after this pause, or that would be the busy loop.
        constexpr std::uint64_t kRetryMs = 10;
        if (input_blocked_ && !writable)
            return;
        bool wrote = false;
        while (!input_.empty() && master_ >= 0 && now_ms >= input_at_)
        {
            const Input &in = input_.front();
            const std::ptrdiff_t n =
                ipc::write_some(master_, in.bytes.data() + input_written_, in.bytes.size() - input_written_);
            if (n > 0)
            {
                wrote = true;
                input_blocked_ = false;
                input_written_ += static_cast<std::size_t>(n);
                input_bytes_ -= static_cast<std::size_t>(n);
                if (input_written_ < in.bytes.size())
                    continue;
                input_.pop_front();
                input_written_ = 0;
                if (!input_.empty())
                    input_at_ = now_ms + static_cast<std::uint64_t>(input_.front().gap_ms);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                if (writable && !wrote)
                    input_at_ = now_ms + kRetryMs;
                input_blocked_ = true;
                return;
            }
            // The terminal is gone: nothing more can be typed.
            input_.clear();
            input_written_ = 0;
            input_bytes_ = 0;
            input_blocked_ = false;
            return;
        }
    }

    std::size_t PtyChild::clear_input()
    {
        // A chunk the terminal already took part of is finished: the program
        // would otherwise read half an escape sequence, character or
        // bracketed paste — one that never ends swallows what comes next.
        const std::size_t keep = input_written_ > 0 ? 1 : 0;
        std::size_t dropped = 0;
        while (input_.size() > keep)
        {
            dropped += input_.back().bytes.size();
            input_.pop_back();
        }
        input_bytes_ -= dropped;
        return dropped;
    }

    void PtyChild::terminate(int grace_ms)
    {
        if (!spawned_ || exit_code_)
            return;
        end_group(/*hangup*/ true);
        for (int waited = 0; waited < grace_ms; waited += 50)
        {
            if (poll_exit())
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        kill_group();
        for (int i = 0; i < 40 && !poll_exit(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }

} // namespace yrun
