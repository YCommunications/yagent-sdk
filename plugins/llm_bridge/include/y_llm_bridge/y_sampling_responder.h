// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Handles receptacle-originated mcp.server_request envelopes over Y.
#pragma once

#include "y_llm_bridge/config.h"
#include "y_llm_bridge/sampling_core.h"

#include <memory>
#include <string>
#include <unordered_map>

namespace y_llm_bridge
{
    class YSamplingResponder
    {
    public:
        YSamplingResponder(std::shared_ptr<LlmClient> llm,
                           const McpConfig &mcp);

        // `payload_json` is {"server":<selector>,"request":<JSON-RPC object>}.
        // The delivery session must be that server's configured interactive Y
        // session. Always returns a raw JSON-RPC response.
        std::string respond(const std::string &session_id,
                            const std::string &payload_json);

        bool empty() const { return cores_.empty(); }

    private:
        struct Entry
        {
            std::string session_id;
            std::shared_ptr<SamplingCore> core;
        };
        std::unordered_map<std::string, Entry> cores_;
    };
} // namespace y_llm_bridge
