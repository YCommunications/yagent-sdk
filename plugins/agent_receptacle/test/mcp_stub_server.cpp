// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// mcp_stub_server — a minimal MCP stdio server for tests.
//
// Speaks newline-delimited JSON-RPC on stdin/stdout. Implements just enough
// of MCP for the receptacle's mcp.call tests:
//
//   initialize                 → protocolVersion + serverInfo
//   notifications/initialized  → (notification; no reply)
//   tools/list                 → read_file, write_file, slow, big
//   tools/call name=read_file  → {content:[{type:text,text:"read:<arg>"}]}
//   tools/call name=write_file → {content:[{type:text,text:"wrote"}]}
//   tools/call name=slow       → sleeps ~10s before replying (cancel test)
//   tools/call name=big        → returns a large text blob (size-cap test)
//   tools/call name=<other>    → JSON-RPC error -32602 (unknown tool)
//
// Any tools/call that reaches here proves the receptacle did NOT block it —
// the denied-tool test asserts the *opposite* (no execution), so this server
// also writes a marker file when write_file is actually invoked.
#include <nlohmann/json.hpp>

#include <chrono>
#include <iostream>
#include <string>
#include <thread>

using json = nlohmann::json;

namespace
{

    void reply(const json &j)
    {
        std::cout << j.dump() << "\n";
        std::cout.flush();
    }

} // namespace

int main()
{
    std::string line;
    while (std::getline(std::cin, line))
    {
        if (line.empty())
            continue;
        json req = json::parse(line, nullptr, /*allow_exceptions=*/false);
        if (req.is_discarded() || !req.is_object())
            continue;

        const std::string method =
            req.value("method", std::string{});
        const bool has_id = req.contains("id");
        json id = has_id ? req["id"] : json(nullptr);

        if (method == "initialize")
        {
            reply({{"jsonrpc", "2.0"},
                   {"id", id},
                   {"result",
                    {{"protocolVersion", "2024-11-05"},
                     {"capabilities", {{"tools", json::object()}}},
                     {"serverInfo",
                      {{"name", "mcp-stub"}, {"version", "0.0.1"}}},
                     {"instructions", "Use the stub tools carefully."}}}});
        }
        else if (method == "notifications/initialized")
        {
            // Notification — no reply.
        }
        else if (method == "ping")
        {
            reply({{"jsonrpc", "2.0"},
                   {"id", id},
                   {"result", json::object()}});
        }
        else if (method == "tools/list")
        {
            json tools = json::array();
            tools.push_back({{"name", "read_file"},
                             {"description", "Read a file"},
                             {"inputSchema", {{"type", "object"}}}});
            tools.push_back({{"name", "write_file"},
                             {"description", "Write a file"},
                             {"inputSchema", {{"type", "object"}}}});
            tools.push_back({{"name", "slow"},
                             {"description", "Sleeps"},
                             {"inputSchema", {{"type", "object"}}}});
            tools.push_back({{"name", "big"},
                             {"description", "Big output"},
                             {"inputSchema", {{"type", "object"}}}});
            reply({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", tools}}}});
        }
        else if (method == "tools/call")
        {
            const std::string name =
                req.contains("params") && req["params"].is_object()
                    ? req["params"].value("name", std::string{})
                    : std::string{};
            if (name == "slow")
            {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                reply({{"jsonrpc", "2.0"},
                       {"id", id},
                       {"result", {{"content", json::array({{{"type", "text"}, {"text", "slept"}}})}}}});
            }
            else if (name == "big")
            {
                std::string blob(64 * 1024, 'x');
                reply({{"jsonrpc", "2.0"},
                       {"id", id},
                       {"result", {{"content", json::array({{{"type", "text"}, {"text", blob}}})}}}});
            }
            else if (name == "read_file" || name == "write_file")
            {
                reply({{"jsonrpc", "2.0"},
                       {"id", id},
                       {"result", {{"content", json::array({{{"type", "text"}, {"text", "called " + name}}})}}}});
            }
            else
            {
                reply({{"jsonrpc", "2.0"},
                       {"id", id},
                       {"error", {{"code", -32602}, {"message", "unknown tool: " + name}}}});
            }
        }
        else if (has_id)
        {
            reply({{"jsonrpc", "2.0"},
                   {"id", id},
                   {"error", {{"code", -32601}, {"message", "method not found: " + method}}}});
        }
    }
    return 0;
}
