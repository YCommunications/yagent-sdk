// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// vault_tools.json side-car — loader + serializer + crypto-parity tests.
//
// The bridge externalizes the LLM-facing Vault tool catalogue
// so the same binary can run a different "pack" by config/data only. The
// compiled-in default_vault_tool_specs() stays the crypto demo's source of
// truth AND the fallback. These tests pin three contracts:
//
//   1. load_vault_tool_specs is FAIL-SAFE: empty path, missing file,
//      malformed JSON, and any missing required field all return nullopt so
//      the caller keeps the known-good compiled defaults.
//   2. serialize → load round-trips the compiled defaults losslessly.
//   3. The checked-in vault_tools.crypto.json (the parity fixture) decodes
//      back to default_vault_tool_specs() — a drift guard so the data file
//      and the compiled defaults can't silently diverge.
#include <catch2/catch_test_macros.hpp>

#include <nlohmann/json.hpp>

#include "y_llm_bridge/vault_tool.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "test_support.h"

namespace fs = std::filesystem;
using y_llm_bridge::VaultToolSpec;

namespace
{
    std::string make_tempfile(const std::string &contents)
    {
        return test_support::write_tmp_file("y-llm-bridge-vt-", contents);
    }

    // Schema strings are compared as PARSED JSON, not byte-for-byte: the object
    // round-trip re-serializes with nlohmann's key ordering / spacing, which is
    // not the same text as the hand-written kSchema* constants but IS the same
    // document.
    bool schemas_equal(const std::string &a, const std::string &b)
    {
        auto ja = nlohmann::json::parse(a, nullptr, false);
        auto jb = nlohmann::json::parse(b, nullptr, false);
        REQUIRE_FALSE(ja.is_discarded());
        REQUIRE_FALSE(jb.is_discarded());
        return ja == jb;
    }

    void require_specs_equal(const std::vector<VaultToolSpec> &got,
                             const std::vector<VaultToolSpec> &want)
    {
        REQUIRE(got.size() == want.size());
        for (std::size_t i = 0; i < want.size(); ++i)
        {
            INFO("tool index " << i << " (" << want[i].name << ")");
            CHECK(got[i].name == want[i].name);
            CHECK(got[i].description == want[i].description);
            CHECK(got[i].capability == want[i].capability);
            CHECK(got[i].mcp_server == want[i].mcp_server);
            CHECK(got[i].mcp_tool == want[i].mcp_tool);
            CHECK(got[i].requires_user_approval == want[i].requires_user_approval);
            CHECK(got[i].ttl_seconds == want[i].ttl_seconds);
            CHECK(schemas_equal(got[i].parameters_schema_json,
                                want[i].parameters_schema_json));
        }
    }

} // namespace

TEST_CASE("vault_tools: empty path yields nullopt (keep defaults)",
          "[vault_tools]")
{
    REQUIRE_FALSE(y_llm_bridge::load_vault_tool_specs("").has_value());
}

TEST_CASE("vault_tools: missing file yields nullopt (keep defaults)",
          "[vault_tools]")
{
    REQUIRE_FALSE(
        y_llm_bridge::load_vault_tool_specs(
            "/tmp/definitely-not-a-vault-tools-file-xyz.json")
            .has_value());
}

TEST_CASE("vault_tools: malformed JSON falls back to defaults (nullopt)",
          "[vault_tools]")
{
    const auto path = make_tempfile("{ this is not json ]");
    REQUIRE_FALSE(y_llm_bridge::load_vault_tool_specs(path).has_value());
    fs::remove(path);
}

TEST_CASE("vault_tools: zero-tool file falls back to defaults (nullopt)",
          "[vault_tools]")
{
    const auto path = make_tempfile(R"({ "tools": [] })");
    REQUIRE_FALSE(y_llm_bridge::load_vault_tool_specs(path).has_value());
    fs::remove(path);
}

TEST_CASE("vault_tools: mcp.call without mcp_server is rejected (nullopt)",
          "[vault_tools]")
{
    const auto path = make_tempfile(R"({
      "tools": [
        { "name": "x", "description": "d", "capability": "mcp.call",
          "parameters_schema": { "type": "object" } }
      ]
    })");
    REQUIRE_FALSE(y_llm_bridge::load_vault_tool_specs(path).has_value());
    fs::remove(path);
}

TEST_CASE("vault_tools: a minimal well-formed file loads", "[vault_tools]")
{
    const auto path = make_tempfile(R"({
      "tools": [
        {
          "name": "city_roster_reveal",
          "description": "Reveal a restricted contact (approval gated).",
          "parameters_schema": { "type": "object",
                                 "properties": { "id": { "type": "string" } },
                                 "required": ["id"] },
          "capability": "mcp.call",
          "mcp_server": "roster",
          "mcp_tool": "reveal",
          "requires_user_approval": true,
          "ttl_seconds": 45
        }
      ]
    })");
    auto specs = y_llm_bridge::load_vault_tool_specs(path);
    REQUIRE(specs.has_value());
    REQUIRE(specs->size() == 1);
    const auto &s = (*specs)[0];
    CHECK(s.name == "city_roster_reveal");
    CHECK(s.capability == "mcp.call");
    CHECK(s.mcp_server == "roster");
    CHECK(s.mcp_tool == "reveal");
    CHECK(s.requires_user_approval == true);
    CHECK(s.ttl_seconds == 45u);
    CHECK(schemas_equal(s.parameters_schema_json,
                        R"({"type":"object",
                            "properties":{"id":{"type":"string"}},
                            "required":["id"]})"));
    fs::remove(path);
}

TEST_CASE("vault_tools: bare top-level array is accepted", "[vault_tools]")
{
    const auto path = make_tempfile(R"([
      { "name": "t", "description": "d", "capability": "custom.alerts",
        "parameters_schema": { "type": "object" } }
    ])");
    auto specs = y_llm_bridge::load_vault_tool_specs(path);
    REQUIRE(specs.has_value());
    REQUIRE(specs->size() == 1);
    CHECK((*specs)[0].name == "t");
    CHECK((*specs)[0].capability == "custom.alerts");
    // No ttl in the file → compiled default of 60 s.
    CHECK((*specs)[0].ttl_seconds == 60u);
    fs::remove(path);
}

TEST_CASE("vault_tools: pre-serialized parameters_schema_json string form",
          "[vault_tools]")
{
    const auto path = make_tempfile(R"({
      "tools": [
        { "name": "t", "description": "d", "capability": "custom.watches",
          "parameters_schema_json": "{\"type\":\"object\"}" }
      ]
    })");
    auto specs = y_llm_bridge::load_vault_tool_specs(path);
    REQUIRE(specs.has_value());
    CHECK(schemas_equal((*specs)[0].parameters_schema_json,
                        R"({"type":"object"})"));
    fs::remove(path);
}

TEST_CASE("vault_tools: serialize(defaults) round-trips to defaults",
          "[vault_tools]")
{
    const auto defaults = y_llm_bridge::default_vault_tool_specs();
    const auto json_text = y_llm_bridge::serialize_vault_tool_specs(defaults);
    const auto path = make_tempfile(json_text);
    auto reloaded = y_llm_bridge::load_vault_tool_specs(path);
    REQUIRE(reloaded.has_value());
    require_specs_equal(*reloaded, defaults);
    fs::remove(path);
}

#ifdef VAULT_TOOLS_CRYPTO_JSON
// Drift guard: the checked-in parity fixture must decode back to the
// compiled crypto catalogue. If this fails after editing
// default_vault_tool_specs(), regenerate the fixture by running the hidden
// "[.generate-crypto-fixture]" case below (or
// `ctest -R test_vault_tools` after deleting the file and running that case).
TEST_CASE("vault_tools: checked-in vault_tools.crypto.json matches defaults",
          "[vault_tools]")
{
    const std::string path = VAULT_TOOLS_CRYPTO_JSON;
    if (!fs::exists(path))
    {
        WARN("crypto parity fixture missing at " << path
                                                 << " — run [.generate-crypto-fixture] to create it");
        return;
    }
    auto specs = y_llm_bridge::load_vault_tool_specs(path);
    REQUIRE(specs.has_value());
    require_specs_equal(*specs, y_llm_bridge::default_vault_tool_specs());
}

// Hidden helper: (re)write the parity fixture from the compiled defaults.
// Tagged [.] so it never runs in the normal suite. Run explicitly with:
//   ./test/test_vault_tools "[.generate-crypto-fixture]"
TEST_CASE("vault_tools: generate crypto parity fixture",
          "[.generate-crypto-fixture]")
{
    const std::string path = VAULT_TOOLS_CRYPTO_JSON;
    const auto text = y_llm_bridge::serialize_vault_tool_specs(
        y_llm_bridge::default_vault_tool_specs());
    std::ofstream out(path, std::ios::trunc);
    REQUIRE(out.is_open());
    out << text;
    out.close();
    REQUIRE(fs::exists(path));
}
#endif
