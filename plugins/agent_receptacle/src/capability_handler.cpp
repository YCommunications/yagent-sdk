// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// CapabilityHandler helpers + EchoHandler implementation.
#include "y_agent_receptacle/capability_handler.h"

#include <string>
#include <utility>

namespace y_agent_receptacle
{
    CapabilityResult make_json_result(std::string_view json_text)
    {
        CapabilityResult r;
        r.content_type = std::string(kContentTypeJson);
        r.payload.assign(
            reinterpret_cast<const std::uint8_t *>(json_text.data()),
            reinterpret_cast<const std::uint8_t *>(json_text.data()) + json_text.size());
        return r;
    }

    CapabilityResult make_bytes_result(std::vector<std::uint8_t> bytes,
                                       std::string_view content_type)
    {
        CapabilityResult r;
        r.content_type = std::string(content_type);
        r.payload = std::move(bytes);
        return r;
    }

    CapabilityResult make_error_result(std::string_view message,
                                       std::string_view code)
    {
        // Compose a small JSON object by hand to avoid pulling nlohmann/json
        // into a header that downstream handlers include. The escape set is
        // minimal — message is operator-controlled text, never a peer's bytes.
        std::string body = R"({"error":")";
        auto append_escaped = [&body](std::string_view s)
        {
            for (char c : s)
            {
                switch (c)
                {
                case '"':
                    body += R"(\")";
                    break;
                case '\\':
                    body += R"(\\)";
                    break;
                case '\n':
                    body += R"(\n)";
                    break;
                case '\r':
                    body += R"(\r)";
                    break;
                case '\t':
                    body += R"(\t)";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20)
                    {
                        constexpr char hex[] = "0123456789abcdef";
                        body += "\\u00";
                        body += hex[(c >> 4) & 0xF];
                        body += hex[c & 0xF];
                    }
                    else
                    {
                        body += c;
                    }
                }
            }
        };
        append_escaped(message);
        body += R"(","code":")";
        append_escaped(code);
        body += "\"}";

        CapabilityResult r;
        r.content_type = std::string(kContentTypeJson);
        r.payload.assign(
            reinterpret_cast<const std::uint8_t *>(body.data()),
            reinterpret_cast<const std::uint8_t *>(body.data()) + body.size());
        r.is_error = true;
        return r;
    }

    // ---------------------------------------------------------------------------
    // EchoHandler
    // ---------------------------------------------------------------------------

    CapabilityResult EchoHandler::handle(const Envelope &env,
                                         const CallContext & /*ctx*/)
    {
        CapabilityResult r;
        // Preserve content_type so a binary echo round-trips losslessly. If the
        // sender omitted it, fall back to JSON so we emit something well-typed.
        r.content_type = env.content_type.empty()
                             ? std::string(kContentTypeJson)
                             : env.content_type;
        r.payload = env.payload;
        return r;
    }
} // namespace y_agent_receptacle
