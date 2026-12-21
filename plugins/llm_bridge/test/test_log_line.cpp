// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// LogLine — every stderr line of the bridge is written whole. Before it, the
// bridge's threads wrote each `<<` piece separately and their lines spliced
// into each other (`EVT mcp_finding name=ynews[bridge] EVT sample_end ...`),
// which the dashboard read as new MCP servers.
#include "y_llm_bridge/log_line.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdio>
#include <iostream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace y_llm_bridge;

namespace
{
    // Points std::cerr at a string for the life of the object.
    class CaptureCerr
    {
    public:
        CaptureCerr() : old_(std::cerr.rdbuf(buf_.rdbuf())) {}
        ~CaptureCerr() { std::cerr.rdbuf(old_); }
        std::string text() const { return buf_.str(); }

    private:
        std::ostringstream buf_;
        std::streambuf *old_;
    };

    std::vector<std::string> split_lines(const std::string &text)
    {
        std::vector<std::string> lines;
        std::istringstream in(text);
        for (std::string line; std::getline(in, line);)
            lines.push_back(line);
        return lines;
    }
} // namespace

TEST_CASE("LogLine writes one whole line per statement", "[log_line]")
{
    CaptureCerr capture;
    LogLine() << "[bridge] EVT mcp_up name=" << "ynews" << " tools=" << 15 << "\n";
    LogLine() << "no newline " << 42;
    LogLine() << "endl" << std::endl;
    LogLine(); // nothing at all
    CHECK(capture.text() ==
          "[bridge] EVT mcp_up name=ynews tools=15\n"
          "no newline 42\n"
          "endl\n");
}

TEST_CASE("LogLine lines from concurrent threads never interleave", "[log_line]")
{
    constexpr int kThreads = 8;
    constexpr int kLines = 2000;
    std::string text;
    {
        CaptureCerr capture;
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t)
        {
            threads.emplace_back([t]
                                 {
                for (int i = 0; i < kLines; ++i)
                {
                    // Many small pieces, as the bridge's markers are built.
                    LogLine() << "[bridge] EVT mcp_finding name=" << "server" << t
                              << " wait_tool=" << "wait" << t
                              << " finding=" << i
                              << " severity=" << "warning" << "\n";
                } });
        }
        for (auto &th : threads)
            th.join();
        text = capture.text();
    }

    const auto lines = split_lines(text);
    REQUIRE(lines.size() == static_cast<std::size_t>(kThreads * kLines));
    std::map<int, int> next; // per thread: the next finding number expected
    for (const auto &line : lines)
    {
        int t = -1, i = -1;
        char tail[16] = {};
        const int n = std::sscanf(line.c_str(),
                                  "[bridge] EVT mcp_finding name=server%d wait_tool=wait%*d "
                                  "finding=%d severity=%15s",
                                  &t, &i, tail);
        INFO(line);
        REQUIRE(n == 3);
        REQUIRE(std::string(tail) == "warning");
        REQUIRE(line == "[bridge] EVT mcp_finding name=server" + std::to_string(t) +
                            " wait_tool=wait" + std::to_string(t) +
                            " finding=" + std::to_string(i) + " severity=warning");
        // A thread's own lines stay in the order it wrote them.
        REQUIRE(i == next[t]);
        ++next[t];
    }
    for (int t = 0; t < kThreads; ++t)
        CHECK(next[t] == kLines);
}
