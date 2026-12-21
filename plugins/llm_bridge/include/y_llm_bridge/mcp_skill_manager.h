// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpSkillManager — turns healthy direct MCP endpoints into live slash skills.
#pragma once

#include "y_llm_bridge/agent_tool.h"
#include "y_llm_bridge/config.h"
#include "y_llm_bridge/conversation_store.h"
#include "y_llm_bridge/mcp_client.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace y_llm_bridge
{
    class LlmClient;
    class PluginClient;
    class Skill;
    class VaultClient;

    class McpSkillManager
    {
    public:
        // (discovered name, server initialize `instructions`) → effective skill
        // config. Production binds BridgeConfig::mcp_skill_config, which lets the
        // server-supplied instructions become the system prompt unless the
        // operator set an explicit skills.<name>.system_prompt.
        using SkillConfigResolver =
            std::function<AgentSkillConfig(const std::string &,
                                           const std::string &)>;
        using ClientFactory =
            std::function<std::shared_ptr<McpClient>(McpClient::Config)>;
        using SkillPublisher = std::function<bool(std::shared_ptr<Skill>)>;
        using SkillRemover = std::function<bool(const std::string &)>;

        struct Options
        {
            McpConfig mcp;
            SkillConfigResolver skill_config;
            std::shared_ptr<LlmClient> llm;
            std::shared_ptr<PluginClient> plugin;
            std::shared_ptr<VaultClient> envelope_transport;
            std::vector<std::shared_ptr<AgentTool>> common_tools;

            // Test seams. Production leaves these empty and uses McpClient plus
            // PluginClient::add/remove_skill_live directly.
            ClientFactory client_factory;
            SkillPublisher publish_skill;
            SkillRemover remove_skill;
        };

        explicit McpSkillManager(Options options);
        ~McpSkillManager();

        McpSkillManager(const McpSkillManager &) = delete;
        McpSkillManager &operator=(const McpSkillManager &) = delete;

        bool start();
        void stop();
        bool running() const { return running_.load(); }

        // One synchronous state-machine pass. Public so unit tests can exercise
        // transitions without sleeping; production uses the monitor thread.
        void poll_once();

        // Snapshot consumed by /clear. Stores are keyed by discovered server name
        // and deliberately outlive server bounces.
        std::vector<std::shared_ptr<ConversationStore>> clearable_stores() const;

        // Force every Y-transport server bound to `session_id` back to the
        // down/reconnect path. The bridge calls this when the peer's DAEMON
        // reports out of band that the receptacle is not running: that notice is
        // as good as an announce, and acting on it means the skill disappears at
        // once and is republished by the fast reconnect backoff the moment the
        // Vault is back — instead of waiting out health_failures ping timeouts.
        void mark_session_down(const std::string &session_id);

        std::size_t server_count() const;
        bool server_up(std::size_t index) const;
        bool skill_published(std::size_t index) const;

        static bool is_valid_skill_name(const std::string &name,
                                        std::string *reason = nullptr);
        // Y alert pumps must use their dedicated session; interactive clients
        // always use y_session_id.
        static std::string y_session_for(const McpServerConfig &config,
                                         bool alert_client);

    private:
        struct ServerState;

        void monitor_loop();
        // Reconnect cadence for a DOWN server: 2,4,8,16,30s. Deliberately
        // independent of health_interval_seconds — see monitor_loop().
        static std::uint32_t reconnect_backoff_seconds(std::uint32_t attempts);
        // Caller must hold state_mu_.
        std::chrono::seconds next_wake_interval() const;
        void activate(ServerState &state);
        void deactivate(ServerState &state, bool emit_event);
        void try_publish(ServerState &state);
        // On the refresh cadence, re-list a published server's tools over its live
        // session and republish the skill iff the surface changed (see .cpp).
        void maybe_refresh(ServerState &state);
        void republish(ServerState &state);
        std::shared_ptr<ConversationStore> store_for(const std::string &name);
        std::shared_ptr<McpClient> make_client(const McpServerConfig &config,
                                               bool alert_client,
                                               const std::string &name = {});

        Options options_;
        std::vector<std::unique_ptr<ServerState>> servers_;

        mutable std::mutex state_mu_;
        mutable std::mutex stores_mu_;
        std::unordered_map<std::string, std::shared_ptr<ConversationStore>> stores_;
        std::unordered_map<std::string, ServerState *> published_names_;

        std::atomic<bool> running_{false};
        std::thread monitor_;
        std::mutex wake_mu_;
        std::condition_variable wake_cv_;
    };

} // namespace y_llm_bridge
