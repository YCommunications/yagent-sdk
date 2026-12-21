// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// AlertSessionsTool — see include/y_llm_bridge/alert_sessions_tool.h.
#include "y_llm_bridge/alert_sessions_tool.h"

#include "y_llm_bridge/net_alert_pump.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <sstream>
#include <utility>
#include <vector>

namespace y_llm_bridge
{
    using json = nlohmann::json;

    namespace
    {
        // Daemon session ids are exactly 32 lowercase hex chars (16 bytes) — the
        // same wire format the mobile clients use. Reject anything else up front so
        // a hallucinated id can't silently become a recipient nobody receives on.
        bool is_session_id(const std::string &s)
        {
            if (s.size() != 32)
                return false;
            return std::all_of(s.begin(), s.end(), [](unsigned char c)
                               { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }

        std::string render_list(const std::vector<std::string> &ids)
        {
            if (ids.empty())
                return "No alert recipients configured — proactive alerts are paused "
                       "until a session is added.";
            std::ostringstream os;
            os << "Alert recipients (" << ids.size() << "):";
            for (const auto &id : ids)
                os << "\n  " << id;
            return os.str();
        }

    } // namespace

    AlertSessionsTool::AlertSessionsTool(std::shared_ptr<NetAlertPump> pump)
        : pump_(std::move(pump)) {}

    std::string AlertSessionsTool::parameters_schema_json() const
    {
        return R"json({
  "type": "object",
  "properties": {
    "action": {
      "type": "string",
      "enum": ["list", "add", "remove", "set", "clear"],
      "description": "list: show current recipients; add/remove: edit; set: replace the whole list; clear: remove all recipients (pauses proactive alerts)."
    },
    "session_ids": {
      "type": "array",
      "items": {"type": "string"},
      "description": "Session ids for add/remove/set: 32 lowercase hex chars each, or the literal 'current' for the session this conversation is on. If omitted for add/remove, defaults to the current session. Ignored for list/clear."
    }
  },
  "required": ["action"]
})json";
    }

    ToolResult AlertSessionsTool::invoke(const std::string &arguments_json)
    {
        return invoke_for_session(/*session_id=*/"", arguments_json);
    }

    ToolResult AlertSessionsTool::invoke_for_session(
        const std::string &session_id, const std::string &arguments_json)
    {
        ToolResult out;
        if (!pump_)
        {
            out.error_message =
                "The alert pump is not running (this MCP server's alert_pump is disabled), "
                "so there is no recipient list to manage.";
            return out;
        }

        json args = json::parse(arguments_json.empty() ? "{}" : arguments_json,
                                nullptr, /*allow_exceptions=*/false);
        if (args.is_discarded() || !args.is_object())
        {
            out.error_message = "arguments must be a JSON object";
            return out;
        }
        const std::string action = args.value("action", "");

        if (action == "list")
        {
            out.ok = true;
            out.content = render_list(pump_->session_ids());
            return out;
        }
        if (action == "clear")
        {
            pump_->set_session_ids({});
            out.ok = true;
            out.content = "Cleared all alert recipients; proactive alerts are "
                          "paused until a session is added again. (Runtime only — "
                          "config mcp.servers[].alert_session_ids is unchanged.)";
            return out;
        }
        if (action != "add" && action != "remove" && action != "set")
        {
            out.error_message =
                "unknown action '" + action + "' (use list|add|remove|set|clear)";
            return out;
        }

        // Resolve + validate the requested ids ('current' → the invoking session).
        std::vector<std::string> ids;
        if (args.contains("session_ids") && args["session_ids"].is_array())
        {
            for (const auto &e : args["session_ids"])
            {
                if (!e.is_string())
                    continue;
                std::string id = e.get<std::string>();
                if (id == "current" || id == "this")
                {
                    if (session_id.empty())
                    {
                        out.error_message =
                            "'current' cannot be resolved: no originating session "
                            "for this call — pass the explicit 32-hex session id";
                        return out;
                    }
                    // Daemon-supplied id — authoritative, no format check (only
                    // explicit model/user-typed ids get validated below).
                    if (std::find(ids.begin(), ids.end(), session_id) == ids.end())
                        ids.push_back(session_id);
                    continue;
                }
                if (!is_session_id(id))
                {
                    out.error_message =
                        "invalid session id '" + id +
                        "' — expected 32 lowercase hex chars or 'current'";
                    return out;
                }
                if (std::find(ids.begin(), ids.end(), id) == ids.end())
                    ids.push_back(id);
            }
        }
        if (ids.empty())
        {
            // add/remove with no explicit ids means "this conversation": the
            // common "subscribe me / unsubscribe me" case. set stays explicit —
            // silently replacing the whole list with one session is too easy to
            // trigger by accident.
            if ((action == "add" || action == "remove") && !session_id.empty())
            {
                ids.push_back(session_id);
            }
            else
            {
                out.error_message =
                    "action '" + action + "' needs at least one entry in "
                                          "session_ids (use 'current' for this conversation's session)";
                return out;
            }
        }

        if (action == "add" || action == "set")
        {
            const auto &configured = pump_->configured_session_ids();
            for (const auto &id : ids)
            {
                if (std::find(configured.begin(), configured.end(), id) ==
                    configured.end())
                {
                    out.error_message =
                        "Session '" + id +
                        "' is not configured for alerts on this MCP server. "
                        "Add it to this server's mcp.servers[].alert_session_ids "
                        "in the llm-bridge config and restart the bridge first.";
                    return out;
                }
            }
        }

        int changed = 0;
        if (action == "set")
        {
            pump_->set_session_ids(ids);
            changed = static_cast<int>(ids.size());
        }
        else if (action == "add")
        {
            for (const auto &id : ids)
                changed += pump_->add_session(id) ? 1 : 0;
        }
        else
        { // remove
            for (const auto &id : ids)
                changed += pump_->remove_session(id) ? 1 : 0;
        }

        std::ostringstream os;
        os << "OK — " << action << " affected " << changed << " session"
           << (changed == 1 ? "" : "s")
           << ". (Runtime only — add ids to mcp.servers[].alert_session_ids in the "
              "bridge config to persist across restarts.)\n"
           << render_list(pump_->session_ids());
        out.ok = true;
        out.content = os.str();
        return out;
    }
} // namespace y_llm_bridge
