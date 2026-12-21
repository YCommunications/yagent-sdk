// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// handlers.d/ loader — see include/y_agent_receptacle/handlers_dir.h
// for the contract. This is the ONE-TIME C++ change that makes drop-in
// MCP handlers possible without rebuilding the receptacle.
#include "y_agent_receptacle/handlers_dir.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string_view>
#include <unordered_set>

namespace y_agent_receptacle
{
    namespace
    {
        using json = nlohmann::json;
        namespace fs = std::filesystem;

        // ---------------------------------------------------------------------------
        // Permissive JSON field readers — same style as src/config.cpp.
        // ---------------------------------------------------------------------------

        void take_string(const json &j, const char *key, std::string &out)
        {
            if (j.contains(key) && j[key].is_string())
                out = j[key].get<std::string>();
        }
        void take_bool(const json &j, const char *key, bool &out)
        {
            if (j.contains(key) && j[key].is_boolean())
                out = j[key].get<bool>();
        }
        void take_string_array(const json &j, const char *key,
                               std::vector<std::string> &out)
        {
            if (!j.contains(key) || !j[key].is_array())
                return;
            out.clear();
            for (const auto &v : j[key])
            {
                if (v.is_string())
                    out.push_back(v.get<std::string>());
            }
        }

        // ---------------------------------------------------------------------------
        // Template expansion. We support exactly three forms:
        //
        //   ${NAME}            – Looked up in the receptacle's process env. NAME
        //                        must be in the allowlist. Missing ⇒ "".
        //   ${NAME:-default}   – Same lookup; falls back to literal `default`
        //                        when the env var is unset OR empty. Allowlist
        //                        applies only to NAME; the default is literal.
        //   ${KEY}             – KEY ∈ {HANDLER_DIR, PYTHON} — resolved by the
        //                        caller-provided substitutions table. Missing ⇒
        //                        load error.
        //
        // We deliberately do not support arbitrary shell-style substitutions.
        // Two special tokens (HANDLER_DIR, PYTHON) live in `subs`; everything
        // else is treated as a host-env lookup gated by `allowed_passthrough`.
        // ---------------------------------------------------------------------------

        bool expand_template(const std::string &in,
                             const std::map<std::string, std::string> &subs,
                             const std::vector<std::string> &allowed_passthrough,
                             std::string &out,
                             std::string *err)
        {
            out.clear();
            out.reserve(in.size());

            std::size_t i = 0;
            while (i < in.size())
            {
                // Look for "${" — anything else is literal.
                if (in[i] != '$' || i + 1 >= in.size() || in[i + 1] != '{')
                {
                    out.push_back(in[i]);
                    ++i;
                    continue;
                }

                // Find the closing '}'.
                const std::size_t end = in.find('}', i + 2);
                if (end == std::string::npos)
                {
                    if (err)
                        *err = "unterminated '${...}' in '" + in + "'";
                    return false;
                }
                const std::string spec = in.substr(i + 2, end - (i + 2));

                // Split spec on ":-".
                std::string name;
                std::string fallback;
                bool has_fallback = false;
                if (const auto pos = spec.find(":-"); pos != std::string::npos)
                {
                    name = spec.substr(0, pos);
                    fallback = spec.substr(pos + 2);
                    has_fallback = true;
                }
                else
                {
                    name = spec;
                }

                // Validate the name shape — letters/digits/underscore only.
                if (name.empty())
                {
                    if (err)
                        *err = "empty variable name in '${" + spec + "}'";
                    return false;
                }
                for (const char c : name)
                {
                    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
                    {
                        if (err)
                            *err = "invalid character in variable name '${" + spec + "}'";
                        return false;
                    }
                }

                // 1) Caller-provided substitutions (HANDLER_DIR, PYTHON, …).
                if (auto it = subs.find(name); it != subs.end())
                {
                    out += it->second;
                    i = end + 1;
                    continue;
                }

                // 2) Allowlisted host-env passthrough. A non-allowlisted name is
                // treated identically to "the env var is unset": if the manifest
                // wrote `${VAR:-default}`, the default kicks in; if it wrote a
                // bare `${VAR}`, that's a hard error (we'd otherwise silently
                // emit "" for a name the manifest expected to resolve).
                const bool allowed =
                    std::find(allowed_passthrough.begin(),
                              allowed_passthrough.end(), name) !=
                    allowed_passthrough.end();
                if (!allowed)
                {
                    if (has_fallback)
                    {
                        out += fallback;
                        i = end + 1;
                        continue;
                    }
                    if (err)
                        *err = "variable '" + name +
                               "' is not in allowed_passthrough_vars; "
                               "either add it to config.json or use "
                               "${" +
                               name + ":-default}";
                    return false;
                }

                const char *host = std::getenv(name.c_str());
                const std::string host_val = host ? std::string(host) : std::string();
                if (host_val.empty() && has_fallback)
                {
                    out += fallback;
                }
                else
                {
                    out += host_val;
                }
                i = end + 1;
            }
            return true;
        }

        // Locate the python interpreter for a manifest. Strategy:
        //   1) If `requirements.venv` is set and the venv's interpreter exists
        //      (<handler_dir>/<venv>/bin/python3; on Windows
        //      <venv>\Scripts\python.exe), use it.
        //   2) Otherwise, find `python3` on PATH (on Windows python.exe, then
        //      python3.exe, then the py.exe launcher).
        // Returns empty string if neither resolves; the caller decides whether to
        // error (only matters if a manifest actually templates ${PYTHON}).
        std::string resolve_python(const fs::path &handler_dir,
                                   const std::string &venv_rel)
        {
#ifdef _WIN32
            const fs::path venv_python = fs::path("Scripts") / "python.exe";
            const char *const path_names[] = {"python.exe", "python3.exe", "py.exe"};
#else
            const fs::path venv_python = fs::path("bin") / "python3";
            const char *const path_names[] = {"python3"};
#endif
            if (!venv_rel.empty())
            {
                const fs::path candidate = handler_dir / venv_rel / venv_python;
                std::error_code ec;
                if (fs::exists(candidate, ec) && !ec)
                {
                    return candidate.string();
                }
            }
            // Fall back to PATH lookup. We avoid `which`-spawn here to keep this
            // hermetic; the caller's PATH is what would be inherited anyway.
            if (const char *path = std::getenv("PATH"); path && *path)
            {
                for (const char *name : path_names)
                {
                    std::stringstream ss(path);
                    std::string seg;
                    while (std::getline(ss, seg, agent::plugin::util::kPathListSeparator))
                    {
                        if (seg.size() >= 2 && seg.front() == '"' && seg.back() == '"')
                            seg = seg.substr(1, seg.size() - 2);
                        if (seg.empty())
                            continue;
                        const fs::path candidate = fs::path(seg) / name;
                        std::error_code ec;
                        if (fs::exists(candidate, ec) && !ec)
                        {
                            return candidate.string();
                        }
                    }
                }
            }
            return {};
        }

        // Parse and validate a single handler.json. On success, builds an
        // `McpServerConfig` and sets `enabled` according to manifest +
        // per-handler overrides. Returns false on hard validation error.
        bool load_one_manifest(
            const fs::path &manifest_path,
            const std::map<std::string, HandlerOverride> &handler_overrides,
            const std::vector<std::string> &allowed_passthrough,
            McpServerConfig &out_server,
            bool &out_enabled,
            std::string *err)
        {
            std::ifstream f(manifest_path);
            if (!f.is_open())
            {
                if (err)
                    *err = manifest_path.string() + ": cannot open";
                return false;
            }
            std::ostringstream oss;
            oss << f.rdbuf();

            json j;
            try
            {
                j = json::parse(oss.str());
            }
            catch (const std::exception &e)
            {
                if (err)
                    *err = manifest_path.string() + ": JSON parse error: " + e.what();
                return false;
            }
            if (!j.is_object())
            {
                if (err)
                    *err = manifest_path.string() + ": top-level must be an object";
                return false;
            }

            // manifest_version
            int manifest_version = 0;
            if (j.contains("manifest_version") && j["manifest_version"].is_number_integer())
            {
                manifest_version = j["manifest_version"].get<int>();
            }
            if (manifest_version != 1)
            {
                if (err)
                    *err = manifest_path.string() +
                           ": unsupported manifest_version (want 1, got " +
                           std::to_string(manifest_version) + ")";
                return false;
            }

            std::string name, description, language, transport, url;
            take_string(j, "name", name);
            take_string(j, "description", description);
            take_string(j, "language", language);
            take_string(j, "transport", transport);
            take_string(j, "url", url);

            if (name.empty())
            {
                if (err)
                    *err = manifest_path.string() + ": 'name' is required";
                return false;
            }
            // Match the schema's pattern: lowercase identifier.
            auto valid_name = [&]()
            {
                if (name.size() > 64)
                    return false;
                if (!std::islower(static_cast<unsigned char>(name.front())) &&
                    !(name.front() >= 'a' && name.front() <= 'z'))
                    return false;
                for (const char c : name)
                {
                    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_'))
                        return false;
                    if (std::isupper(static_cast<unsigned char>(c)))
                        return false;
                }
                return true;
            }();
            if (!valid_name)
            {
                if (err)
                    *err = manifest_path.string() +
                           ": 'name' '" + name +
                           "' must match [a-z][a-z0-9_]* and be ≤ 64 chars";
                return false;
            }
            if (transport != "stdio" && transport != "http")
            {
                if (err)
                    *err = manifest_path.string() +
                           ": invalid 'transport' '" + transport +
                           "' (want stdio|http)";
                return false;
            }

            // requirements.venv → used by ${PYTHON} resolution.
            std::string venv_rel;
            if (j.contains("requirements") && j["requirements"].is_object())
            {
                take_string(j["requirements"], "venv", venv_rel);
            }

            // Resolve the handler dir from the manifest's parent (resolving symlinks
            // so handlers.d/foo -> /opt/handlers/foo points template expansion at
            // the real directory).
            std::error_code ec;
            const fs::path handler_dir = fs::canonical(manifest_path.parent_path(), ec);
            if (ec)
            {
                if (err)
                    *err = manifest_path.string() +
                           ": cannot canonicalize handler directory: " +
                           ec.message();
                return false;
            }

            // Build the substitution table.
            std::map<std::string, std::string> subs;
            subs["HANDLER_DIR"] = handler_dir.string();
            // Only when it resolves: an empty ${PYTHON} would load the handler
            // with an empty argv[0], and it would fail only at first use.
            const std::string python = resolve_python(handler_dir, venv_rel);
            if (!python.empty())
                subs["PYTHON"] = python;

            auto expand = [&](const std::string &s, std::string &out) -> bool
            {
                std::string sub_err;
                if (!expand_template(s, subs, allowed_passthrough, out, &sub_err))
                {
                    if (python.empty() && s.find("${PYTHON}") != std::string::npos)
                        sub_err = "${PYTHON}: no Python interpreter found (none in the "
                                  "handler's venv, none on PATH)";
                    if (err)
                        *err = manifest_path.string() + ": " + sub_err;
                    return false;
                }
                return true;
            };

            // command.argv / command.env
            std::vector<std::string> argv;
            std::vector<std::string> env_kv; // formatted "KEY=VAL" for McpServerConfig::env
            bool has_command = false;
            if (j.contains("command") && j["command"].is_object())
            {
                const auto &cmd = j["command"];
                has_command = true;
                if (cmd.contains("argv") && cmd["argv"].is_array())
                {
                    for (const auto &v : cmd["argv"])
                    {
                        if (!v.is_string())
                        {
                            if (err)
                                *err = manifest_path.string() +
                                       ": command.argv entries must be strings";
                            return false;
                        }
                        std::string expanded;
                        if (!expand(v.get<std::string>(), expanded))
                            return false;
                        argv.push_back(std::move(expanded));
                    }
                }
                if (cmd.contains("env") && cmd["env"].is_object())
                {
                    for (auto it = cmd["env"].begin(); it != cmd["env"].end(); ++it)
                    {
                        if (!it.value().is_string())
                        {
                            if (err)
                                *err = manifest_path.string() +
                                       ": command.env values must be strings";
                            return false;
                        }
                        std::string expanded;
                        if (!expand(it.value().get<std::string>(), expanded))
                            return false;
                        env_kv.push_back(it.key() + "=" + std::move(expanded));
                    }
                }
            }

            if (transport == "stdio")
            {
                if (!has_command || argv.empty())
                {
                    if (err)
                        *err = manifest_path.string() +
                               ": stdio transport requires command.argv";
                    return false;
                }
            }
            else
            {
                // http
                if (!url.empty())
                {
                    std::string expanded;
                    if (!expand(url, expanded))
                        return false;
                    url = std::move(expanded);
                }
                if (!has_command && url.empty())
                {
                    if (err)
                        *err = manifest_path.string() +
                               ": http transport requires command or url";
                    return false;
                }
            }

            std::vector<std::string> allowlist, denylist;
            take_string_array(j, "tool_allowlist", allowlist);
            take_string_array(j, "tool_denylist", denylist);

            bool enabled_by_default = true;
            take_bool(j, "enabled_by_default", enabled_by_default);

            // Operator override wins if present.
            bool enabled = enabled_by_default;
            if (auto it = handler_overrides.find(name); it != handler_overrides.end())
            {
                if (it->second.enabled_override == 0)
                    enabled = false;
                else if (it->second.enabled_override == 1)
                    enabled = true;
            }

            out_server.name = std::move(name);
            out_server.transport = std::move(transport);
            out_server.command = std::move(argv);
            out_server.env = std::move(env_kv);
            out_server.url = std::move(url);
            out_server.tool_allowlist = std::move(allowlist);
            out_server.tool_denylist = std::move(denylist);
            out_enabled = enabled;
            return true;
        }
    } // namespace

    bool merge_handlers_d(
        const std::string &handlers_d_path,
        McpConfig &mcp,
        const std::map<std::string, HandlerOverride> &handler_overrides,
        const std::vector<std::string> &allowed_passthrough_vars,
        std::string *err,
        std::vector<std::string> *warnings)
    {
        namespace fs = std::filesystem;

        std::error_code ec;
        if (handlers_d_path.empty())
            return true;
        if (!fs::exists(handlers_d_path, ec) || ec)
        { // no dir → no-op
            if (warnings)
            {
                warnings->push_back("handlers.d not found at '" + handlers_d_path +
                                    "' — no drop-in handlers will be wired" +
                                    (ec ? " (" + ec.message() + ")" : ""));
            }
            return true;
        }
        if (!fs::is_directory(handlers_d_path, ec) || ec)
        {
            if (warnings)
            {
                warnings->push_back("handlers.d path '" + handlers_d_path +
                                    "' is not a directory — no drop-in handlers "
                                    "will be wired");
            }
            return true;
        }

        // Stable iteration order so duplicate-name diagnostics are deterministic.
        // An iteration error (typically EACCES on the directory) would otherwise
        // leave `entries` empty and be indistinguishable from "nothing installed".
        std::vector<fs::path> entries;
        for (auto &it : fs::directory_iterator(handlers_d_path, ec))
        {
            if (ec)
                break;
            entries.push_back(it.path());
        }
        if (ec && warnings)
        {
            warnings->push_back("handlers.d '" + handlers_d_path +
                                "' could not be listed: " + ec.message());
        }
        std::sort(entries.begin(), entries.end());
        const std::size_t servers_before = mcp.servers.size();

        // Track names accumulated from manifests in this pass so two manifests
        // with the same `name` are a hard error (the plan calls for idempotent
        // load with clear duplicate diagnostics).
        std::unordered_set<std::string> manifest_names;

        for (const auto &entry : entries)
        {
            // Skip hidden entries and the parked-disabled tree by convention.
            const std::string fname = entry.filename().string();
            if (fname.empty() || fname.front() == '.')
                continue;

            // `fs::status` follows symlinks, so a link whose target moved or was
            // renamed lands here with `stat_ec` set. Silently skipping it made a
            // stale handlers.d/ symlink indistinguishable from an empty directory
            // — the operator only saw the downstream "no servers are configured"
            // error with nothing pointing at the cause.
            std::error_code stat_ec;
            const fs::file_status st = fs::status(entry, stat_ec);
            if (stat_ec)
            {
                if (warnings)
                {
                    std::string w = "handlers.d entry '" + fname +
                                    "' is unreadable: " + stat_ec.message();
                    // A symlink, or on Windows a directory junction (what
                    // yagent-receptacle-handler makes there, as a symlink
                    // needs a privilege): read_symlink names the target of
                    // either.
                    std::error_code link_ec;
                    const fs::path target = fs::read_symlink(entry, link_ec);
                    if (!link_ec && !target.empty())
                    {
                        w += " — broken symlink -> " + target.string();
                    }
                    warnings->push_back(std::move(w) + " (skipped)");
                }
                continue;
            }
            if (!fs::is_directory(st))
            {
                if (warnings)
                {
                    warnings->push_back("handlers.d entry '" + fname +
                                        "' is not a directory — skipped");
                }
                continue;
            }

            const fs::path manifest_path = entry / "handler.json";
            if (!fs::exists(manifest_path, stat_ec) || stat_ec)
            {
                if (warnings)
                {
                    warnings->push_back(
                        "handlers.d entry '" + entry.string() +
                        "' has no handler.json — skipped");
                }
                continue;
            }

            McpServerConfig sc;
            bool enabled = false;
            std::string load_err;
            if (!load_one_manifest(manifest_path, handler_overrides,
                                   allowed_passthrough_vars, sc, enabled,
                                   &load_err))
            {
                if (err)
                    *err = load_err;
                return false;
            }

            if (!manifest_names.insert(sc.name).second)
            {
                if (err)
                    *err = manifest_path.string() +
                           ": duplicate handler name '" + sc.name +
                           "' (already defined by another manifest in " +
                           handlers_d_path + ")";
                return false;
            }

            if (!enabled)
            {
                if (warnings)
                {
                    warnings->push_back("handler '" + sc.name +
                                        "' disabled by config — skipped");
                }
                continue;
            }

            // Check for collision with an inline `capabilities."mcp.call".servers[]`
            // entry. Manifest wins, but we warn so operators can see the override.
            auto inline_it = std::find_if(
                mcp.servers.begin(), mcp.servers.end(),
                [&](const McpServerConfig &s)
                { return s.name == sc.name; });
            if (inline_it != mcp.servers.end())
            {
                if (warnings)
                {
                    warnings->push_back("handlers.d manifest for '" + sc.name +
                                        "' overrides the inline server with "
                                        "the same name in config.json");
                }
                *inline_it = std::move(sc);
            }
            else
            {
                mcp.servers.push_back(std::move(sc));
            }
        }

        if (warnings)
        {
            warnings->push_back(
                "handlers.d '" + handlers_d_path + "': scanned " +
                std::to_string(entries.size()) + " entr" +
                (entries.size() == 1 ? "y" : "ies") + ", wired " +
                std::to_string(mcp.servers.size() - servers_before) + " server(s)");
        }
        return true;
    }
} // namespace y_agent_receptacle
