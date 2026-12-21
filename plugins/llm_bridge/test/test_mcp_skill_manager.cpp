// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

#include "y_llm_bridge/mcp_skill_manager.h"

#include "y_llm_bridge/skill.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using namespace y_llm_bridge;

namespace
{

    struct FakeEndpoint
    {
        std::string name;
        std::string instructions;
        bool start_ok = true;
        bool ping_ok = true;
        bool probe_ok = true;
        int starts = 0;
        int pings = 0;
        int probes = 0;
        std::vector<McpToolInfo> tools{{"status", "Status", R"({"type":"object"})"}};
    };

    class FakeMcpClient final : public McpClient
    {
    public:
        FakeMcpClient(Config config, std::shared_ptr<FakeEndpoint> endpoint)
            : McpClient(std::move(config)), endpoint_(std::move(endpoint)) {}

        bool start(std::string *err) override
        {
            ++endpoint_->starts;
            started_ = endpoint_->start_ok;
            if (!started_ && err)
                *err = "offline";
            return started_;
        }

        bool started() const override { return started_; }
        std::vector<McpToolInfo> tools() const override { return endpoint_->tools; }
        std::string server_name() const override { return endpoint_->name; }
        std::string server_version() const override { return "test"; }
        std::string server_instructions() const override
        {
            return endpoint_->instructions;
        }
        bool ping(std::string *err) override
        {
            ++endpoint_->pings;
            if (!endpoint_->ping_ok && err)
                *err = "ping failed";
            return endpoint_->ping_ok;
        }
        bool list_tools_probe(std::vector<McpToolInfo> *out,
                              std::string *err) override
        {
            ++endpoint_->probes;
            if (!endpoint_->probe_ok)
            {
                if (err)
                    *err = "probe failed";
                return false;
            }
            if (out)
                *out = endpoint_->tools;
            return true;
        }

    private:
        std::shared_ptr<FakeEndpoint> endpoint_;
        bool started_ = false;
    };

    McpServerConfig server(std::string url)
    {
        McpServerConfig out;
        out.enabled = true;
        out.url = std::move(url);
        out.alert_pump = false;
        return out;
    }

    McpSkillManager::Options options_for(
        std::vector<McpServerConfig> servers,
        const std::unordered_map<std::string, std::shared_ptr<FakeEndpoint>> &endpoints,
        std::vector<std::string> *published,
        std::vector<std::string> *removed)
    {
        McpSkillManager::Options options;
        options.mcp.servers = std::move(servers);
        options.mcp.health_interval_seconds = 1;
        options.mcp.health_failures = 2;
        options.skill_config = [](const std::string &, const std::string &)
        {
            return AgentSkillConfig{};
        };
        options.client_factory = [endpoints](McpClient::Config config)
        {
            const auto found = endpoints.find(config.url);
            if (found == endpoints.end())
                return std::shared_ptr<McpClient>{};
            return std::shared_ptr<McpClient>(
                std::make_shared<FakeMcpClient>(std::move(config), found->second));
        };
        options.publish_skill = [published](std::shared_ptr<Skill> skill)
        {
            published->push_back(skill->name());
            return true;
        };
        options.remove_skill = [removed](const std::string &name)
        {
            removed->push_back(name);
            return true;
        };
        return options;
    }

} // namespace

TEST_CASE("MCP manager adds, removes, and re-adds independent live skills",
          "[mcp_manager]")
{
    auto netmon = std::make_shared<FakeEndpoint>();
    netmon->name = "netmon";
    auto ynews = std::make_shared<FakeEndpoint>();
    ynews->name = "ynews";
    ynews->tools.push_back({"headlines", "Headlines", "{}"});

    std::unordered_map<std::string, std::shared_ptr<FakeEndpoint>> endpoints{
        {"http://netmon/mcp", netmon}, {"http://ynews/mcp", ynews}};
    std::vector<std::string> published;
    std::vector<std::string> removed;
    McpSkillManager manager(options_for(
        {server("http://netmon/mcp"), server("http://ynews/mcp")}, endpoints,
        &published, &removed));

    manager.poll_once();
    REQUIRE(manager.server_count() == 2);
    CHECK(manager.server_up(0));
    CHECK(manager.server_up(1));
    CHECK(manager.skill_published(0));
    CHECK(manager.skill_published(1));
    CHECK(published == std::vector<std::string>{"netmon", "ynews"});

    const auto stores_before = manager.clearable_stores();
    REQUIRE(stores_before.size() == 2);
    std::unordered_set<const ConversationStore *> store_ids;
    for (const auto &store : stores_before)
        store_ids.insert(store.get());

    // The first failed heartbeat is tolerated; the second crosses the
    // configured threshold and unpublishes only netmon.
    netmon->ping_ok = false;
    manager.poll_once();
    CHECK(manager.server_up(0));
    CHECK(removed.empty());
    manager.poll_once();
    CHECK_FALSE(manager.server_up(0));
    CHECK(manager.server_up(1));
    REQUIRE(removed.size() == 1);
    CHECK(removed.front() == "netmon");

    // The next pass re-handshakes and republishes; history stores survive the
    // bounce instead of being recreated with the SkillAgent.
    netmon->ping_ok = true;
    manager.poll_once();
    CHECK(manager.server_up(0));
    CHECK(manager.skill_published(0));
    CHECK(std::count(published.begin(), published.end(), "netmon") == 2);
    const auto stores_after = manager.clearable_stores();
    REQUIRE(stores_after.size() == 2);
    for (const auto &store : stores_after)
        CHECK(store_ids.count(store.get()) == 1);
}

TEST_CASE("MCP manager resolves skill config with the server's instructions",
          "[mcp_manager][instructions]")
{
    auto netmon = std::make_shared<FakeEndpoint>();
    netmon->name = "netmon";
    netmon->instructions = "You monitor the Y-node relay network.";

    std::unordered_map<std::string, std::shared_ptr<FakeEndpoint>> endpoints{
        {"http://netmon/mcp", netmon}};
    std::vector<std::string> published;
    std::vector<std::string> removed;
    auto options = options_for({server("http://netmon/mcp")}, endpoints,
                               &published, &removed);

    // Mirror production wiring: the resolver is BridgeConfig::mcp_skill_config,
    // so the fake server's initialize instructions must arrive here and
    // become the published skill's system prompt.
    std::vector<std::pair<std::string, std::string>> resolved;
    options.skill_config = [&resolved](const std::string &name,
                                       const std::string &instructions)
    {
        resolved.emplace_back(name, instructions);
        BridgeConfig cfg;
        return cfg.mcp_skill_config(name, instructions);
    };

    McpSkillManager manager(std::move(options));
    manager.poll_once();

    CHECK(published == std::vector<std::string>{"netmon"});
    REQUIRE(resolved.size() == 1);
    CHECK(resolved.front().first == "netmon");
    CHECK(resolved.front().second == "You monitor the Y-node relay network.");
}

TEST_CASE("MCP manager refreshes a skill only when its tool surface changes",
          "[mcp_manager][refresh]")
{
    auto netmon = std::make_shared<FakeEndpoint>();
    netmon->name = "netmon"; // stable server — never changes
    auto ynews = std::make_shared<FakeEndpoint>();
    ynews->name = "ynews"; // will gain a tool later

    std::unordered_map<std::string, std::shared_ptr<FakeEndpoint>> endpoints{
        {"http://netmon/mcp", netmon}, {"http://ynews/mcp", ynews}};
    std::vector<std::string> published;
    std::vector<std::string> removed;
    auto options = options_for(
        {server("http://netmon/mcp"), server("http://ynews/mcp")}, endpoints,
        &published, &removed);
    // health_interval is 1 (options_for) → refresh every poll.
    options.mcp.refresh_interval_seconds = 1;
    McpSkillManager manager(std::move(options));

    manager.poll_once(); // activate + publish both
    CHECK(published == std::vector<std::string>{"netmon", "ynews"});
    const int netmon_starts = netmon->starts;
    const int ynews_starts = ynews->starts;

    // A poll with unchanged surfaces probes but neither re-handshakes nor
    // republishes — the stable server (and the unchanged ynews) is untouched.
    manager.poll_once();
    CHECK(removed.empty());
    CHECK(published.size() == 2);
    CHECK(netmon->starts == netmon_starts);
    CHECK(ynews->starts == ynews_starts);
    CHECK(netmon->probes >= 1);
    CHECK(ynews->probes >= 1);

    // ynews grows a tool → the next poll re-handshakes and republishes ONLY
    // ynews; netmon is never disturbed.
    ynews->tools.push_back({"search", "Search the archive", "{}"});
    manager.poll_once();
    CHECK(removed == std::vector<std::string>{"ynews"});
    CHECK(published == std::vector<std::string>{"netmon", "ynews", "ynews"});
    CHECK(ynews->starts == ynews_starts + 1); // one refresh handshake
    CHECK(netmon->starts == netmon_starts);       // stable server untouched
    CHECK(manager.skill_published(1));

    // Re-baselined at the new surface → no further churn.
    manager.poll_once();
    CHECK(removed.size() == 1);
    CHECK(published.size() == 3);

    // Disabling the feature stops all refresh work.
    ynews->tools.push_back({"digest", "Daily digest", "{}"});
    const int probes_before = ynews->probes;
    // (Can't mutate options post-construction; assert the config default path
    // instead: a fresh manager with refresh disabled never probes.)
    std::vector<std::string> pub2, rem2;
    auto opts_off = options_for({server("http://ynews/mcp")},
                                {{"http://ynews/mcp", ynews}}, &pub2, &rem2);
    opts_off.mcp.refresh_interval_seconds = 0; // disabled
    McpSkillManager off(std::move(opts_off));
    off.poll_once(); // activate + publish
    const int probes_at_publish = ynews->probes;
    off.poll_once(); // ping ok, but no probe when disabled
    CHECK(ynews->probes == probes_at_publish);
    CHECK(rem2.empty());
    (void)probes_before;
}

TEST_CASE("MCP manager rejects unsafe, reserved, and duplicate skill names",
          "[mcp_manager][names]")
{
    auto reserved = std::make_shared<FakeEndpoint>();
    reserved->name = "agent";
    auto unsafe = std::make_shared<FakeEndpoint>();
    unsafe->name = "bad name";
    auto first = std::make_shared<FakeEndpoint>();
    first->name = "netmon";
    auto duplicate = std::make_shared<FakeEndpoint>();
    duplicate->name = "netmon";

    std::unordered_map<std::string, std::shared_ptr<FakeEndpoint>> endpoints{
        {"reserved", reserved}, {"unsafe", unsafe}, {"first", first}, {"duplicate", duplicate}};
    std::vector<std::string> published;
    std::vector<std::string> removed;
    McpSkillManager manager(options_for(
        {server("reserved"), server("unsafe"), server("first"),
         server("duplicate")},
        endpoints, &published, &removed));

    manager.poll_once();
    CHECK(published == std::vector<std::string>{"netmon"});
    CHECK_FALSE(manager.skill_published(0));
    CHECK_FALSE(manager.skill_published(1));
    CHECK(manager.skill_published(2));
    CHECK_FALSE(manager.skill_published(3));
    CHECK(manager.clearable_stores().size() == 1);

    CHECK(McpSkillManager::is_valid_skill_name("ynews"));
    CHECK(McpSkillManager::is_valid_skill_name("my-mcp_2"));
    CHECK_FALSE(McpSkillManager::is_valid_skill_name("help"));
    CHECK_FALSE(McpSkillManager::is_valid_skill_name("bad/name"));
}

TEST_CASE("MCP manager selects dedicated Y sessions for alert clients",
          "[mcp_manager][y][alerts]")
{
    McpServerConfig config;
    config.transport = "y";
    config.y_session_id = "00112233445566778899aabbccddeeff";
    config.y_alert_session_id = "ffeeddccbbaa99887766554433221100";

    REQUIRE(McpSkillManager::y_session_for(config, false) ==
            config.y_session_id);
    REQUIRE(McpSkillManager::y_session_for(config, true) ==
            config.y_alert_session_id);
    REQUIRE(McpSkillManager::y_session_for(config, false) !=
            McpSkillManager::y_session_for(config, true));
}
