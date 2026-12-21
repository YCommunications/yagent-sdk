// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// handlers.d/ — drop-in MCP handler discovery.
//
// At config-load time the receptacle walks every `handlers.d/*/handler.json`
// under the platform config dir, validates each manifest, expands template
// variables (`${HANDLER_DIR}`, `${PYTHON}`, `${VAR:-default}`), and merges
// the entries into `McpConfig::servers` — strictly *appending* to anything
// already declared inline in `config.json` under
// `capabilities."mcp.call".servers[]`.
//
// Name semantics:
//   * Two manifests with the same `name` → hard error.
//   * Manifest collides with an inline server name → the manifest wins
//     and replaces the inline entry. A warning is emitted via `warnings`.
//
// This module is the ONE-TIME C++ change required to support drop-in
// handlers; from here on, adding a handler is a manifest + symlink, never
// a C++ rebuild. See docs/HANDLER_MANIFEST.md for the manifest schema.
#pragma once

#include "y_agent_receptacle/config.h"

#include <string>
#include <vector>

namespace y_agent_receptacle
{
    // Merge all manifests under `handlers_d_path` into `mcp`. The
    // `handler_overrides` map (from `ReceptacleConfig::handler_overrides`)
    // is consulted to decide whether a manifest's `enabled_by_default` is
    // in force. `allowed_passthrough_vars` gates which env names manifests
    // may template-expand via `${VAR}` / `${VAR:-default}`.
    //
    // Returns true on success. On failure, *err is set to a human-readable
    // message and false is returned. Any non-fatal events (collision wins,
    // disabled handler skipped) are appended to *warnings.
    //
    // A missing `handlers_d_path` is NOT an error — the merger no-ops and
    // returns true. This keeps the receptacle backwards compatible with
    // configs that predate drop-in handlers.
    bool merge_handlers_d(
        const std::string &handlers_d_path,
        McpConfig &mcp,
        const std::map<std::string, HandlerOverride> &handler_overrides,
        const std::vector<std::string> &allowed_passthrough_vars,
        std::string *err,
        std::vector<std::string> *warnings = nullptr);

} // namespace y_agent_receptacle
