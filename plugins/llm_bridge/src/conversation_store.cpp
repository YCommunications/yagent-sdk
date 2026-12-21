// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// ConversationStore implementation. Lazy TTL sweep + simple
// list-backed LRU. All public methods take the mutex.
#include "y_llm_bridge/conversation_store.h"

namespace y_llm_bridge
{
    ConversationStore::ConversationStore(NowFn now,
                                         std::size_t max_turns,
                                         std::size_t max_convs,
                                         std::chrono::seconds ttl)
        : now_fn_(std::move(now)),
          max_turns_(max_turns),
          max_convs_(max_convs),
          ttl_(ttl)
    {
        if (!now_fn_)
        {
            now_fn_ = []()
            { return std::chrono::steady_clock::now(); };
        }
    }

    void ConversationStore::append(const std::string &session_id, ChatMessage msg)
    {
        std::lock_guard<std::mutex> lk(mu_);
        const TimePoint now = now_fn_();
        sweep_locked(now);

        auto it = map_.find(session_id);
        if (it == map_.end())
        {
            // First message for this session — make room if we're at the
            // conversation cap, then insert.
            while (map_.size() >= max_convs_ && !lru_.empty())
            {
                evict_one_locked();
            }
            lru_.push_back(session_id);
            auto lru_it = std::prev(lru_.end());
            Entry e;
            e.messages.push_back(std::move(msg));
            e.last_used = now;
            map_.emplace(session_id, MapEntry{std::move(e), lru_it});
            return;
        }

        auto &me = it->second;
        me.entry.messages.push_back(std::move(msg));
        // Drop oldest pairs (user/assistant) until we're at or below cap.
        // Always drop two at a time so the surviving history stays aligned
        // on a user→assistant boundary (the model expects alternating
        // roles starting with the system prompt that skill_chat prepends).
        while (me.entry.messages.size() > max_turns_)
        {
            const std::size_t drop = std::min<std::size_t>(
                2, me.entry.messages.size());
            me.entry.messages.erase(me.entry.messages.begin(),
                                    me.entry.messages.begin() +
                                        static_cast<std::ptrdiff_t>(drop));
        }
        me.entry.last_used = now;
        touch_locked(session_id, me);
    }

    std::vector<ChatMessage> ConversationStore::history(const std::string &session_id)
    {
        std::lock_guard<std::mutex> lk(mu_);
        const TimePoint now = now_fn_();
        sweep_locked(now);

        auto it = map_.find(session_id);
        if (it == map_.end())
            return {};
        it->second.entry.last_used = now;
        touch_locked(session_id, it->second);
        return it->second.entry.messages;
    }

    void ConversationStore::forget(const std::string &session_id)
    {
        std::lock_guard<std::mutex> lk(mu_);
        auto it = map_.find(session_id);
        if (it == map_.end())
            return;
        lru_.erase(it->second.lru_it);
        map_.erase(it);
    }

    std::size_t ConversationStore::size() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return map_.size();
    }

    void ConversationStore::sweep()
    {
        std::lock_guard<std::mutex> lk(mu_);
        sweep_locked(now_fn_());
    }

    void ConversationStore::touch_locked(const std::string &session_id, MapEntry &me)
    {
        // Move the existing LRU node to the back without invalidating
        // iterators in `map_`. splice on a list is O(1).
        lru_.splice(lru_.end(), lru_, me.lru_it);
        me.lru_it = std::prev(lru_.end());
        (void)session_id;
    }

    void ConversationStore::sweep_locked(TimePoint now)
    {
        // Walk from the LRU front (oldest) and stop at the first entry
        // that's still within TTL — entries behind it are even fresher.
        while (!lru_.empty())
        {
            const std::string &oldest = lru_.front();
            auto it = map_.find(oldest);
            if (it == map_.end())
            {
                // Defensive — shouldn't happen, but don't deadlock if it does.
                lru_.pop_front();
                continue;
            }
            if (now - it->second.entry.last_used < ttl_)
                return;
            lru_.pop_front();
            map_.erase(it);
        }
    }

    void ConversationStore::evict_one_locked()
    {
        if (lru_.empty())
            return;
        const std::string oldest = lru_.front();
        lru_.pop_front();
        map_.erase(oldest);
    }

} // namespace y_llm_bridge
