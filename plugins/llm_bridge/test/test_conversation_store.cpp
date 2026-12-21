// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 9 — ConversationStore tests.
//
// Coverage:
//   * append + history round-trip.
//   * per-session cap drops oldest pair (history stays aligned on
//     user→assistant boundaries).
//   * forget() removes a session.
//   * TTL eviction on sweep with a controlled clock.
//   * LRU eviction when conversation count hits the cap.
//   * Multi-threaded append doesn't crash (smoke-test the mutex).
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/conversation_store.h"

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using y_llm_bridge::ChatMessage;
using y_llm_bridge::ConversationStore;

namespace
{
    // Manually advanced clock so TTL tests don't depend on real time. The
    // store holds the lambda by std::function; we share a steady_clock
    // time_point via an std::atomic so the test can advance it from the
    // outside.
    struct FakeClock
    {
        std::atomic<std::chrono::steady_clock::time_point> now{
            std::chrono::steady_clock::now()};
        ConversationStore::NowFn fn()
        {
            return [this]()
            { return now.load(); };
        }
        void advance(std::chrono::seconds s)
        {
            now.store(now.load() + s);
        }
    };

    ChatMessage user_msg(const std::string &s) { return {"user", s}; }
    ChatMessage assistant_msg(const std::string &s) { return {"assistant", s}; }

} // namespace

TEST_CASE("conversation_store: append + history round-trip", "[store]")
{
    ConversationStore s;
    REQUIRE(s.size() == 0);
    s.append("sid-1", user_msg("hi"));
    s.append("sid-1", assistant_msg("hello"));
    REQUIRE(s.size() == 1);
    auto h = s.history("sid-1");
    REQUIRE(h.size() == 2);
    REQUIRE(h[0].role == "user");
    REQUIRE(h[0].content == "hi");
    REQUIRE(h[1].role == "assistant");
    REQUIRE(h[1].content == "hello");
}

TEST_CASE("conversation_store: per-session cap drops oldest pair", "[store][cap]")
{
    // max_turns=4 → at most 2 user/assistant pairs retained.
    ConversationStore s(nullptr, /*max_turns=*/4, /*max_convs=*/256, 30min);
    for (int i = 0; i < 5; ++i)
    {
        s.append("sid", user_msg("u" + std::to_string(i)));
        s.append("sid", assistant_msg("a" + std::to_string(i)));
    }
    auto h = s.history("sid");
    REQUIRE(h.size() == 4);
    // We appended u0/a0..u4/a4. Cap of 4 means u3/a3/u4/a4 survives.
    REQUIRE(h[0].content == "u3");
    REQUIRE(h[1].content == "a3");
    REQUIRE(h[2].content == "u4");
    REQUIRE(h[3].content == "a4");
}

TEST_CASE("conversation_store: forget() removes a session", "[store]")
{
    ConversationStore s;
    s.append("sid-A", user_msg("hi"));
    s.append("sid-B", user_msg("hi"));
    REQUIRE(s.size() == 2);
    s.forget("sid-A");
    REQUIRE(s.size() == 1);
    REQUIRE(s.history("sid-A").empty());
    REQUIRE(s.history("sid-B").size() == 1);
}

TEST_CASE("conversation_store: TTL eviction sweeps idle sessions", "[store][ttl]")
{
    FakeClock clk;
    ConversationStore s(clk.fn(), 16, 256, /*ttl=*/60s);
    s.append("idle", user_msg("hi"));
    s.append("idle", assistant_msg("hi back"));
    REQUIRE(s.size() == 1);

    // Advance past TTL with no touches.
    clk.advance(61s);
    s.sweep();
    REQUIRE(s.size() == 0);
    REQUIRE(s.history("idle").empty());
}

TEST_CASE("conversation_store: history() touches LRU and prevents TTL eviction",
          "[store][ttl][lru]")
{
    FakeClock clk;
    ConversationStore s(clk.fn(), 16, 256, /*ttl=*/60s);
    s.append("active", user_msg("hi"));

    // 40s pass, then a touch via history().
    clk.advance(40s);
    (void)s.history("active");

    // Another 40s — total 80s since the original append, but only 40s
    // since the last touch. Should still be present.
    clk.advance(40s);
    s.sweep();
    REQUIRE(s.size() == 1);
}

TEST_CASE("conversation_store: LRU eviction at conversation cap", "[store][lru]")
{
    FakeClock clk;
    ConversationStore s(clk.fn(), 16, /*max_convs=*/3, 30min);
    s.append("A", user_msg("hi"));
    clk.advance(1s);
    s.append("B", user_msg("hi"));
    clk.advance(1s);
    s.append("C", user_msg("hi"));
    clk.advance(1s);
    REQUIRE(s.size() == 3);
    // Touch A so it's no longer the oldest.
    (void)s.history("A");
    clk.advance(1s);
    // Adding D must evict the least-recently-used (B).
    s.append("D", user_msg("hi"));
    REQUIRE(s.size() == 3);
    REQUIRE(s.history("B").empty());
    REQUIRE_FALSE(s.history("A").empty());
    REQUIRE_FALSE(s.history("C").empty());
    REQUIRE_FALSE(s.history("D").empty());
}

TEST_CASE("conversation_store: concurrent appends don't crash", "[store][thread]")
{
    ConversationStore s;
    constexpr int kThreads = 4;
    constexpr int kAppendsPerThread = 200;
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&s, t]
                             {
            const std::string sid = "sid-" + std::to_string(t);
            for (int i = 0; i < kAppendsPerThread; ++i) {
                s.append(sid, user_msg("u"));
                s.append(sid, assistant_msg("a"));
            } });
    }
    for (auto &th : threads)
        th.join();
    REQUIRE(s.size() == kThreads);
}
