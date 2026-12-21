// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// One stderr line, written in one piece.
//
// The bridge logs from many threads at once: an alert pump and a sampling
// receiver per MCP server, the MCP monitor, a worker per conversation. A
// `std::cerr << a << b << "\n"` chain is one write per `<<` (std::cerr is
// unbuffered), so two chains running together splice into each other
// mid-line — `EVT mcp_finding name=ynews[bridge] EVT sample_end ...` — and
// whatever reads the log (the dashboard does) gets fragments of both. LogLine
// collects the pieces and hands the finished line to std::cerr in one
// insertion, under a process-wide lock:
//
//     LogLine() << "[bridge] EVT mcp_up name=" << name << "\n";
//
// The line is written when the temporary is destroyed, at the end of the full
// expression; a missing final newline is added. Every stderr line in the
// bridge goes through it: a bare std::cerr chain is a bug.
#pragma once

#include <iostream>
#include <mutex>
#include <sstream>
#include <string>

namespace y_llm_bridge
{
    class LogLine
    {
    public:
        LogLine() = default;
        LogLine(const LogLine &) = delete;
        LogLine &operator=(const LogLine &) = delete;

        template <typename T>
        LogLine &operator<<(const T &value)
        {
            buf_ << value;
            return *this;
        }

        // std::endl, std::flush and the other manipulators.
        LogLine &operator<<(std::ostream &(*manip)(std::ostream &))
        {
            buf_ << manip;
            return *this;
        }
        LogLine &operator<<(std::ios_base &(*manip)(std::ios_base &))
        {
            buf_ << manip;
            return *this;
        }

        ~LogLine()
        {
            try
            {
                std::string text = buf_.str();
                if (text.empty())
                    return;
                if (text.back() != '\n')
                    text.push_back('\n');
                std::lock_guard<std::mutex> lock(mutex());
                std::cerr << text << std::flush;
            }
            catch (...)
            {
                // A log line must never take its caller down.
            }
        }

        // Held while a line is written.
        static std::mutex &mutex()
        {
            static std::mutex m;
            return m;
        }

    private:
        std::ostringstream buf_;
    };
} // namespace y_llm_bridge
