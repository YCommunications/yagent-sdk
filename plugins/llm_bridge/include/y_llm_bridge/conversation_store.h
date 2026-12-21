// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// conversation_store — per-session chat history for the `/chat` skill.
//
// Why an in-process, in-memory store:
//   * The bridge is stateless across restarts by design.
//     Persisting history would leak plaintext to disk for no
//     real benefit — the next plugin restart drops it anyway, and the
//     mobile peer is fine starting a fresh conversation.
//   * The /chat skill is the only consumer; co-locating its store
//     keeps the surface area small.
//
// Semantics:
//   * Keyed by session_id (32-hex). Different sessions never share
//     history.
//   * Each conversation holds at most kMaxTurnsPerSession messages
//     (user+assistant pairs counted individually). When the cap is
//     hit, the oldest pair drops first — never split a turn.
//   * Conversations idle longer than kTtl get evicted on the next
//     call to any method (lazy sweep, no background thread).
//   * Total conversation count caps at kMaxConversations. When the
//     cap is reached, the least-recently-touched conversation is
//     evicted before inserting a new one.
//   * Thread-safe: a single std::mutex guards everything. The /chat
//     skill is dispatched on PluginClient's worker thread, but tests
//     hammer the store from multiple threads — keep the guarantee
//     even if the dispatch model later relaxes.
//
// The `Clock` parameter is exposed so tests can advance time
// deterministically. Production uses std::chrono::steady_clock.
#pragma once

#include "y_llm_bridge/llm_client.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace y_llm_bridge
{
    class ConversationStore
    {
    public:
        // Defaults: 8 turns of history per session,
        // 30-minute TTL, 256 simultaneous conversations max.
        //
        // kMaxTurnsPerSession counts *messages*, not user/assistant pairs.
        // The /chat skill always appends user → assistant in lockstep, so
        // an even cap retains a whole number of turn pairs.
        static constexpr std::size_t kMaxTurnsPerSession = 16;
        static constexpr std::size_t kMaxConversations = 256;
        static constexpr std::chrono::seconds kTtl = std::chrono::seconds(30 * 60);

        using TimePoint = std::chrono::steady_clock::time_point;
        using NowFn = std::function<TimePoint()>;

        explicit ConversationStore(NowFn now = nullptr,
                                   std::size_t max_turns = kMaxTurnsPerSession,
                                   std::size_t max_convs = kMaxConversations,
                                   std::chrono::seconds ttl = kTtl);

        // Append a single message to the session's history. Bumps the
        // session's LRU position. If the cap is hit, oldest messages are
        // discarded in pairs to preserve the alternating user/assistant
        // invariant.
        void append(const std::string &session_id, ChatMessage msg);

        // Snapshot the current history for a session. Touches the LRU
        // position so an idle session reading-only stays warm. Returns an
        // empty vector when the session has no history (either never
        // populated, or evicted by TTL/LRU).
        std::vector<ChatMessage> history(const std::string &session_id);

        // Forget everything about a session — useful when the caller knows
        // the peer wants a fresh context (e.g. a future `/reset` command).
        void forget(const std::string &session_id);

        // Number of conversations currently stored. Test affordance.
        std::size_t size() const;

        // Trigger TTL eviction on demand. Production code doesn't need to
        // call this — it runs lazily on every append/history call. Tests
        // use it after advancing the clock fixture.
        void sweep();

    private:
        struct Entry
        {
            std::vector<ChatMessage> messages;
            TimePoint last_used;
        };

        // The LRU is a std::list of session_id strings; the map holds an
        // Entry plus an iterator pointing to its position in the list so
        // a touch is O(1).
        using LruList = std::list<std::string>;
        struct MapEntry
        {
            Entry entry;
            LruList::iterator lru_it;
        };

        void touch_locked(const std::string &session_id, MapEntry &me);
        void sweep_locked(TimePoint now);
        void evict_one_locked();

        NowFn now_fn_;
        std::size_t max_turns_;
        std::size_t max_convs_;
        std::chrono::seconds ttl_;

        mutable std::mutex mu_;
        LruList lru_; // back == most recent
        std::unordered_map<std::string, MapEntry> map_;
    };

} // namespace y_llm_bridge
