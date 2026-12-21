// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// {{NAME}}_mcp — C++ HTTP MCP server (Streamable HTTP transport).
//
// Scaffolded by `yagent-receptacle-handler new --template cpp-http`.
//
// Endpoints:
//   POST /mcp        JSON-RPC. Handles initialize, tools/list, tools/call.
//   GET  /healthz    Liveness probe (returns "ok\n", 200).
//
// Add new tools by extending the kTools table and adding a branch in
// handle_tools_call(). Mirror the tool name in handler.json's
// tool_allowlist so the receptacle lets peers call it.
//
// This template intentionally implements only the request side of MCP:
// notifications and SSE are not used. That's enough for tool dispatch,
// which is what most handlers need.
#include <httplib.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>

using json = nlohmann::json;

namespace
{
    constexpr const char *kServerName = "{{NAME}}_mcp";
    constexpr const char *kServerVersion = "0.1.0";
    constexpr const char *kProtocolVer = "2025-06-18";

    std::atomic<bool> g_stop{false};
    httplib::Server *g_server = nullptr;

    // ---------------------------------------------------------------------------
    // Tool catalog. Add new tools here AND in handle_tools_call() below.
    // Mirror names in handler.json's tool_allowlist.
    // ---------------------------------------------------------------------------
    const json kTools = json::array({{{"name", "echo"},
                                      {"description", "Returns the input text verbatim."},
                                      {"inputSchema", {{"type", "object"}, {"properties", {{"text", {{"type", "string"}}}}}, {"required", json::array({"text"})}}}}});

    // JSON-RPC envelope helpers — keep replies minimal but spec-compliant.
    json result_envelope(const json &id, json result)
    {
        return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
    }
    json error_envelope(const json &id, int code, const std::string &message)
    {
        return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
    }

    json handle_initialize(const json &id)
    {
        return result_envelope(id, {{"protocolVersion", kProtocolVer},
                                    {"capabilities", {{"tools", json::object()}}},
                                    {"serverInfo", {{"name", kServerName}, {"version", kServerVersion}}}});
    }

    json handle_tools_list(const json &id)
    {
        return result_envelope(id, {{"tools", kTools}});
    }

    json handle_tools_call(const json &id, const json &params)
    {
        const std::string tool = params.value("name", "");
        const json args = params.value("arguments", json::object());
        if (tool == "echo")
        {
            const std::string text = args.value("text", "");
            return result_envelope(id, {{"content", json::array({{{"type", "text"}, {"text", text}}})},
                                        {"isError", false}});
        }
        return error_envelope(id, -32601, "unknown tool: " + tool);
    }

    // ---------------------------------------------------------------------------
    // JSON-RPC router for POST /mcp.
    // ---------------------------------------------------------------------------
    void handle_mcp(const httplib::Request &req, httplib::Response &res)
    {
        json req_j;
        try
        {
            req_j = json::parse(req.body);
        }
        catch (const std::exception &e)
        {
            res.status = 400;
            res.set_content(error_envelope(nullptr, -32700,
                                           "parse error: " + std::string(e.what()))
                                .dump(),
                            "application/json");
            return;
        }
        const json id = req_j.value("id", json(nullptr));
        const std::string method = req_j.value("method", "");
        const json params = req_j.value("params", json::object());

        json reply;
        if (method == "initialize")
            reply = handle_initialize(id);
        else if (method == "tools/list")
            reply = handle_tools_list(id);
        else if (method == "tools/call")
            reply = handle_tools_call(id, params);
        else if (method == "notifications/initialized")
        {
            // Notification — no response. Return 204 No Content.
            res.status = 204;
            return;
        }
        else
            reply = error_envelope(id, -32601, "method not found: " + method);

        res.set_content(reply.dump(), "application/json");
    }

    void on_signal(int /*signo*/)
    {
        g_stop.store(true);
        if (g_server)
            g_server->stop();
    }
} // namespace

int main(int argc, char **argv)
{
    int port = 8731;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        if ((a == "--port" || a == "-p") && i + 1 < argc)
        {
            port = std::atoi(argv[++i]);
        }
        else if (a == "-h" || a == "--help")
        {
            std::cout << "Usage: " << argv[0] << " [--port N]\n"
                      << "  Listens on 127.0.0.1:N (default 8731).\n";
            return 0;
        }
    }

    httplib::Server server;
    g_server = &server;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    server.Get("/healthz", [](const httplib::Request &, httplib::Response &res)
               { res.set_content("ok\n", "text/plain"); });
    server.Post("/mcp", handle_mcp);

    std::cerr << kServerName << ": listening on http://127.0.0.1:" << port
              << "/mcp\n";
    if (!server.listen("127.0.0.1", port))
    {
        std::cerr << kServerName << ": listen failed on port " << port << "\n";
        return 1;
    }
    std::cerr << kServerName << ": clean shutdown\n";
    return 0;
}
