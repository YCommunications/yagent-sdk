// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// McpTool — see include/y_llm_bridge/mcp_tool.h for the contract.
#include "y_llm_bridge/mcp_tool.h"
#include "y_llm_bridge/log_line.h"

#include "y_llm_bridge/net_alert_pump.h"
#include "y_llm_bridge/utf8.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <iostream>
#include <utility>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        // MCP tools/call results wrap their payload in a `content` array of typed
        // blocks. For the common text block, concatenate the `text` fields. When the
        // server also supplies `structuredContent` (the Python mcp SDK does this for
        // dict-returning tools) prefer that — it's the clean JSON the model should
        // reason over.
        std::string extract_model_content(const json &result)
        {
            if (result.is_object() && result.contains("structuredContent") &&
                !result["structuredContent"].is_null())
            {
                return result["structuredContent"].dump();
            }
            if (result.is_object() && result.contains("content") &&
                result["content"].is_array())
            {
                std::string joined;
                for (const auto &block : result["content"])
                {
                    if (!block.is_object())
                        continue;
                    if (block.value("type", "") == "text" && block.contains("text") &&
                        block["text"].is_string())
                    {
                        if (!joined.empty())
                            joined.push_back('\n');
                        joined += block["text"].get<std::string>();
                    }
                }
                if (!joined.empty())
                    return joined;
            }
            // Fall back to the whole result object so the model still gets something.
            return result.dump();
        }

        // A net_chart-style payload. The image_b64/image_type live either at the top
        // level of structuredContent or inside the JSON-decoded text content. Pull
        // them out (and a caption if present) so the chart rides ReplyText.image_b64
        // rather than being fed to the model. Returns the parsed object on success.
        const json *find_chart_object(const json &candidate)
        {
            if (candidate.is_object() && candidate.contains("image_b64") &&
                candidate["image_b64"].is_string())
            {
                return &candidate;
            }
            return nullptr;
        }

    } // namespace

    McpTool::McpTool(McpToolInfo info,
                     std::shared_ptr<McpClient> client,
                     std::uint32_t timeout_seconds,
                     std::size_t max_content_chars,
                     std::string server_name,
                     std::shared_ptr<NetAlertPump> alert_pump)
        : info_(std::move(info)),
          client_(std::move(client)),
          timeout_seconds_(timeout_seconds),
          max_content_chars_(max_content_chars),
          server_name_(std::move(server_name)),
          alert_pump_(std::move(alert_pump)) {}

    std::string inject_session_id(const std::string &schema_json,
                                  const std::string &arguments_json,
                                  const std::string &session_id)
    {
        if (session_id.empty())
            return arguments_json;
        // Only tools that advertise a top-level `session_id` property opt in.
        json schema = json::parse(schema_json, nullptr, /*allow_exceptions=*/false);
        if (schema.is_discarded() || !schema.is_object())
            return arguments_json;
        auto props = schema.find("properties");
        if (props == schema.end() || !props->is_object() ||
            !props->contains("session_id"))
        {
            return arguments_json;
        }
        json args = json::parse(arguments_json, nullptr, /*allow_exceptions=*/false);
        if (args.is_discarded() || !args.is_object())
            args = json::object();
        args["session_id"] = session_id; // trusted lane value wins over the model
        return args.dump();
    }

    ToolResult McpTool::invoke_for_session(const std::string &session_id,
                                           const std::string &arguments_json)
    {
        if (alert_pump_ && !session_id.empty() &&
            (info_.name == "news_watch" || info_.name == "net_alert_prefs"))
        {
            const auto &configured = alert_pump_->configured_session_ids();
            if (std::find(configured.begin(), configured.end(), session_id) ==
                configured.end())
            {
                ToolResult out;
                out.error_message =
                    "This session is not configured for " +
                    (server_name_.empty() ? std::string("this MCP server")
                                          : server_name_) +
                    " alerts. Add its session id to this server's "
                    "mcp.servers[].alert_session_ids in the llm-bridge config "
                    "before creating or changing alerts for this session.";
                return out;
            }
        }
        return invoke(inject_session_id(parameters_schema_json(), arguments_json,
                                        session_id));
    }

    std::string McpTool::parameters_schema_json() const
    {
        // tools/list gives us the server's schema verbatim. When a server omits
        // inputSchema, fall back to a permissive empty-object schema so the
        // OpenAI tools[] array stays well-formed.
        if (!info_.input_schema_json.empty())
            return info_.input_schema_json;
        return R"({"type":"object","properties":{}})";
    }

    ToolResult McpTool::invoke(const std::string &arguments_json)
    {
        ToolResult out;
        const std::string provider = server_name_.empty()
                                         ? std::string("MCP server")
                                         : server_name_;
        if (!client_)
        {
            out.error_message = provider + " client not configured";
            return out;
        }

        // An analysis the operator asked for runs to completion: net_analyze
        // gets no deadline here (0 = none), and the server does not bound it
        // either. Alert-triggered analyses bound themselves in NetAlertPump.
        const bool untimed = info_.name == "net_analyze";
        const auto timeout = std::chrono::seconds(
            untimed ? 0 : (timeout_seconds_ == 0 ? 30 : timeout_seconds_));

        LogLine() << "[mcp_tool] invoke: server="
                  << (server_name_.empty() ? "unknown" : server_name_)
                  << " name=" << info_.name
                  << " args_bytes=" << arguments_json.size()
                  << " timeout_s="
                  << (untimed ? std::string("none") : std::to_string(timeout.count()))
                  << "\n";

        McpClient::CallResult cr = client_->call_tool(info_.name, arguments_json,
                                                      timeout);

        if (!cr.ok)
        {
            // Wire-level failure. Map the tag to a readable line for the model.
            const std::string &e = cr.error;
            if (e == "timeout")
                out.error_message =
                    provider + " did not respond in time. The tool call timed out; try again.";
            else if (e == "not_configured")
                out.error_message =
                    provider + " is not configured on this bridge.";
            else if (e == "http_error")
                out.error_message =
                    provider + " returned an HTTP error.";
            else if (e == "transport")
                out.error_message =
                    "Could not reach " + provider + ".";
            else
                out.error_message =
                    provider + " tool error: " + cr.error;
            LogLine() << "[mcp_tool] result: name=" << info_.name
                      << " wire_ok=false tag=" << cr.error << "\n";
            return out;
        }

        // The result is re-dumped for the model, and dump() recurses once per
        // nesting level: refuse a response too deep for the stack.
        bool too_deep = false;
        const json::parser_callback_t depth_probe =
            [&](int depth, json::parse_event_t, json &)
        {
            too_deep = too_deep || depth > 64;
            return true;
        };
        json resp = json::parse(cr.response_json, depth_probe, /*allow_exceptions=*/false);
        if (resp.is_discarded() || !resp.is_object() || too_deep)
        {
            out.error_message = provider + " returned an unparseable response.";
            return out;
        }

        // JSON-RPC error → tool failure.
        if (resp.contains("error") && resp["error"].is_object())
        {
            std::string msg = provider + " rejected the call";
            if (resp["error"].contains("message") &&
                resp["error"]["message"].is_string())
            {
                msg += ": " + resp["error"]["message"].get<std::string>();
            }
            out.error_message = msg;
            LogLine() << "[mcp_tool] result: name=" << info_.name
                      << " jsonrpc_error\n";
            return out;
        }

        if (!resp.contains("result"))
        {
            out.error_message = provider + " response missing result.";
            return out;
        }
        const json &result = resp["result"];

        // tools/call result with isError:true is a handler-level failure.
        const bool is_error = result.is_object() &&
                              result.value("isError", false);

        std::string content = extract_model_content(result);

        // Chart special-case. The payload (structuredContent, or a JSON-decoded
        // text block) may carry image_b64 + image_type. Lift it out of the
        // model-visible content into the ToolResult so SkillAgent attaches it to
        // ReplyText, and replace content with a compact caption the model CAN see.
        {
            json payload = json::parse(content, nullptr, /*allow_exceptions=*/false);
            const json *chart = nullptr;
            if (!payload.is_discarded())
                chart = find_chart_object(payload);
            if (chart)
            {
                out.image_b64 = (*chart)["image_b64"].get<std::string>();
                out.image_type = chart->value("image_type", "png");
                const std::string caption = chart->value("caption", "");
                json visible = json::object();
                if (!caption.empty())
                    visible["caption"] = caption;
                visible["image_type"] = out.image_type;
                visible["image_bytes"] = out.image_b64.size();
                visible["note"] = "Chart image attached to the reply for the user.";
                content = visible.dump();
                LogLine() << "[mcp_tool] result: name=" << info_.name
                          << " chart image_b64_bytes=" << out.image_b64.size()
                          << "\n";
            }
        }

        if (max_content_chars_ > 0)
            content = utf8_clamp(content, max_content_chars_, "\n[truncated]");

        out.content = content;
        out.ok = !is_error;
        if (is_error)
        {
            out.error_message = content.empty()
                                    ? provider + " tool reported an error."
                                    : content;
        }
        LogLine() << "[mcp_tool] result: name=" << info_.name
                  << " ok=" << (out.ok ? "true" : "false")
                  << " content_bytes=" << out.content.size()
                  << (out.image_b64.empty() ? "" : " +image") << "\n";
        return out;
    }

    std::vector<std::shared_ptr<AgentTool>>
    make_mcp_tools(const std::vector<McpToolInfo> &infos,
                   const std::shared_ptr<McpClient> &client,
                   std::uint32_t timeout_seconds,
                   std::size_t max_content_chars,
                   std::string server_name,
                   std::shared_ptr<NetAlertPump> alert_pump)
    {
        std::vector<std::shared_ptr<AgentTool>> out;
        if (!client)
            return out;
        for (const auto &info : infos)
        {
            out.push_back(std::make_shared<McpTool>(
                info, client, timeout_seconds, max_content_chars, server_name,
                alert_pump));
        }
        return out;
    }

    std::vector<std::shared_ptr<AgentTool>>
    make_mcp_tools(const std::shared_ptr<McpClient> &client,
                   std::uint32_t timeout_seconds,
                   std::size_t max_content_chars,
                   std::string server_name,
                   std::shared_ptr<NetAlertPump> alert_pump)
    {
        if (!client)
            return {};
        return make_mcp_tools(client->tools(), client, timeout_seconds,
                              max_content_chars, std::move(server_name),
                              std::move(alert_pump));
    }

} // namespace y_llm_bridge
