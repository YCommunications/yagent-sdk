// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// E3 — PolicyEngine tests:
//   * intersect_tools(): allowlist ceiling cannot be widened by the
//     envelope, and a narrower envelope further restricts.
//   * check_ttl(): both message expires_at (Y-level) and envelope ttl
//     (transport-level) gate dispatch.
//   * check_approval(): first pass produces a confirm token; second pass
//     with reply_to=token consumes it; stale tokens are rejected.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/policy.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace recept = y_agent_receptacle;

TEST_CASE("intersect_tools: no policy, no narrowing", "[policy][tools]")
{
    auto eff = recept::PolicyEngine::intersect_tools({}, {}, {});
    REQUIRE_FALSE(eff.enforced);
    REQUIRE(eff.allowed.empty());
}

TEST_CASE("intersect_tools: handler ceiling alone applies",
          "[policy][tools]")
{
    auto eff = recept::PolicyEngine::intersect_tools(
        {"read_file", "search"}, {}, {});
    REQUIRE(eff.enforced);
    std::sort(eff.allowed.begin(), eff.allowed.end());
    REQUIRE(eff.allowed == std::vector<std::string>{"read_file", "search"});
    REQUIRE_FALSE(eff.empty_after_narrow);
}

TEST_CASE("intersect_tools: envelope narrows handler ceiling",
          "[policy][tools]")
{
    auto eff = recept::PolicyEngine::intersect_tools(
        {"read_file", "search", "list_dir"},
        {"read_file", "write_file"}, // envelope asks for write — denied by host
        {});
    REQUIRE(eff.enforced);
    REQUIRE(eff.allowed == std::vector<std::string>{"read_file"});
    REQUIRE_FALSE(eff.empty_after_narrow);
}

TEST_CASE("intersect_tools: cannot widen beyond host ceiling",
          "[policy][tools]")
{
    auto eff = recept::PolicyEngine::intersect_tools(
        {"read_file"},
        {"read_file", "delete_file", "shell_exec"},
        {});
    REQUIRE(eff.allowed == std::vector<std::string>{"read_file"});
}

TEST_CASE("intersect_tools: empty after narrow flagged",
          "[policy][tools]")
{
    auto eff = recept::PolicyEngine::intersect_tools(
        {"read_file"},
        {"write_file"},
        {});
    REQUIRE(eff.enforced);
    REQUIRE(eff.allowed.empty());
    REQUIRE(eff.empty_after_narrow);
}

TEST_CASE("intersect_tools: global + handler intersect first",
          "[policy][tools]")
{
    auto eff = recept::PolicyEngine::intersect_tools(
        {"read_file", "search"},
        {"read_file", "search"},
        {"read_file"}); // global blocks search
    REQUIRE(eff.allowed == std::vector<std::string>{"read_file"});
}

TEST_CASE("check_ttl: respects Y-level expires_at", "[policy][ttl]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "echo";
    std::string detail;
    const std::uint64_t now = 1000;
    const auto v = eng.check_ttl(e, /*received_at*/ 0, /*expires_at*/ 500, now,
                                 &detail);
    REQUIRE(v == recept::PolicyVerdict::DenyExpired);
    REQUIRE(detail.find("message_expired") != std::string::npos);
}

TEST_CASE("check_ttl: envelope ttl deadline overrules allow",
          "[policy][ttl]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "echo";
    e.ttl_seconds = 1; // 1-second envelope deadline
    std::string detail;
    const std::uint64_t recv = 1000;
    const std::uint64_t now = 3000; // 2 seconds later
    const auto v = eng.check_ttl(e, recv, /*expires*/ 0, now, &detail);
    REQUIRE(v == recept::PolicyVerdict::DenyExpired);
    REQUIRE(detail.find("envelope_ttl_exceeded") != std::string::npos);
}

TEST_CASE("check_ttl: in-window allows", "[policy][ttl]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "echo";
    e.ttl_seconds = 60;
    const std::uint64_t recv = 1000;
    const std::uint64_t now = 2000;
    const auto v = eng.check_ttl(e, recv, /*expires*/ 0, now);
    REQUIRE(v == recept::PolicyVerdict::Allow);
}

TEST_CASE("check_approval: no flag, no engine state, allow",
          "[policy][approval]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "echo";
    std::string token;
    REQUIRE(eng.check_approval(e, "echo", /*session=*/"", token) ==
            recept::PolicyVerdict::Allow);
    REQUIRE(token.empty());
    REQUIRE(eng.pending_count() == 0);
}

TEST_CASE("check_approval: requires_user_approval mints token",
          "[policy][approval]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "mcp.call";
    e.policy.requires_user_approval = true;
    e.policy.present = true;
    std::string token;
    REQUIRE(eng.check_approval(e, "mcp.call", /*session=*/"", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);
    REQUIRE(!token.empty());
    REQUIRE(eng.pending_count() == 1);

    // Second pass: resubmit with reply_to == token → allowed, token consumed.
    recept::Envelope re = e;
    re.reply_to = token;
    std::string token2;
    REQUIRE(eng.check_approval(re, "mcp.call", /*session=*/"", token2) ==
            recept::PolicyVerdict::Allow);
    REQUIRE(token2.empty());
    REQUIRE(eng.pending_count() == 0);
}

TEST_CASE("check_approval: minted tokens are non-placeholder and distinct",
          "[policy][approval]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "mcp.call";
    e.policy.requires_user_approval = true;

    std::vector<std::string> tokens;
    for (int i = 0; i < 8; ++i)
    {
        std::string token;
        REQUIRE(eng.check_approval(e, "mcp.call", /*session=*/"", token) ==
                recept::PolicyVerdict::DenyApprovalNeeded);
        REQUIRE(token != "A1B2C3");
        REQUIRE(token.size() == 64);
        REQUIRE(std::all_of(token.begin(), token.end(), [](char c)
                            { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }));
        REQUIRE(std::find(tokens.begin(), tokens.end(), token) == tokens.end());
        tokens.push_back(std::move(token));
    }
}

TEST_CASE("check_approval: always-required capability gates implicitly",
          "[policy][approval]")
{
    recept::PolicyEngine::Config cfg;
    cfg.always_require_approval = {"shell.request"};
    recept::PolicyEngine eng(cfg);

    recept::Envelope e;
    e.capability = "shell.request"; // no explicit flag in envelope
    std::string token;
    REQUIRE(eng.check_approval(e, "shell.request", /*session=*/"", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);
    REQUIRE(!token.empty());
}

TEST_CASE("check_approval: reused token rejected",
          "[policy][approval]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "mcp.call";
    e.policy.requires_user_approval = true;
    std::string token;
    REQUIRE(eng.check_approval(e, "mcp.call", /*session=*/"", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);

    recept::Envelope re = e;
    re.reply_to = token;
    std::string t2;
    REQUIRE(eng.check_approval(re, "mcp.call", /*session=*/"", t2) ==
            recept::PolicyVerdict::Allow);

    // Replay — token already consumed.
    std::string t3;
    REQUIRE(eng.check_approval(re, "mcp.call", /*session=*/"", t3) ==
            recept::PolicyVerdict::DenyMalformedApproval);
}

TEST_CASE("check_approval: token issued for X cannot authorise Y",
          "[policy][approval]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "shell.request";
    e.policy.requires_user_approval = true;
    std::string token;
    REQUIRE(eng.check_approval(e, "shell.request", /*session=*/"", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);

    recept::Envelope crossed = e;
    crossed.capability = "payment.intent";
    crossed.reply_to = token;
    std::string t2;
    REQUIRE(eng.check_approval(crossed, "payment.intent", /*session=*/"", t2) ==
            recept::PolicyVerdict::DenyMalformedApproval);
}

TEST_CASE("check_approval: token expires after TTL",
          "[policy][approval]")
{
    recept::PolicyEngine::Config cfg;
    cfg.approval_ttl = std::chrono::milliseconds(50);
    recept::PolicyEngine eng(cfg);

    recept::Envelope e;
    e.capability = "mcp.call";
    e.policy.requires_user_approval = true;
    std::string token;
    REQUIRE(eng.check_approval(e, "mcp.call", /*session=*/"", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);

    std::this_thread::sleep_for(std::chrono::milliseconds(80));

    recept::Envelope re = e;
    re.reply_to = token;
    std::string t2;
    REQUIRE(eng.check_approval(re, "mcp.call", /*session=*/"", t2) ==
            recept::PolicyVerdict::DenyMalformedApproval);
}

TEST_CASE("check_approval: payload change between pending and confirm refused",
          "[policy][approval][bind]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "custom.watch";
    e.policy.requires_user_approval = true;
    e.payload.assign({'{', '"', 'a', '"', ':', '1', '}'});
    std::string token;
    REQUIRE(eng.check_approval(e, "custom.watch", "sess-A", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);

    recept::Envelope re = e;
    re.reply_to = token;
    re.payload.assign({'{', '"', 'a', '"', ':', '2', '}'}); // mutated body
    std::string t2;
    REQUIRE(eng.check_approval(re, "custom.watch", "sess-A", t2) ==
            recept::PolicyVerdict::DenyMalformedApproval);
}

TEST_CASE("check_approval: session change between pending and confirm refused",
          "[policy][approval][bind]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "custom.watch";
    e.policy.requires_user_approval = true;
    e.payload.assign({'{', '}'});
    std::string token;
    REQUIRE(eng.check_approval(e, "custom.watch", "sess-A", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);

    recept::Envelope re = e;
    re.reply_to = token;
    std::string t2;
    REQUIRE(eng.check_approval(re, "custom.watch", "sess-B", t2) ==
            recept::PolicyVerdict::DenyMalformedApproval);
}

// Regression — the real approval round-trip, which the tests above never
// modelled because they resubmitted a byte-identical envelope.
//
// The peer CANNOT send the confirm token on pass 1: the receptacle mints it in
// response to that very envelope. The handler contract (WatchRegisterHandler)
// then requires payload.confirm_token == envelope.reply_to on pass 2. So the
// body legitimately differs by exactly that one field, and the fingerprint must
// tolerate it — otherwise no approval-gated capability can ever execute
// (observed live as detail=approval_token_payload_mismatch on custom.watch).
TEST_CASE("check_approval: confirm_token rewrite between passes is allowed",
          "[policy][approval][bind]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "custom.watch";
    e.policy.requires_user_approval = true;
    const std::string pass1 =
        R"({"symbol":"BTC-USD","condition":{"kind":"volatility_spike","sigma":3},)"
        R"("confirm_token":"local-approve-tok"})";
    e.payload.assign(pass1.begin(), pass1.end());
    std::string token;
    REQUIRE(eng.check_approval(e, "custom.watch", "sess-A", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);
    REQUIRE(!token.empty());

    recept::Envelope re = e;
    re.reply_to = token;
    // What the bridge actually resubmits: same body, confirm_token replaced with
    // the minted token, and re-serialised (nlohmann sorts object keys, so the
    // field order differs from pass 1 too).
    const std::string pass2 =
        R"({"condition":{"kind":"volatility_spike","sigma":3},)"
        R"("confirm_token":")" +
        token + R"(","symbol":"BTC-USD"})";
    re.payload.assign(pass2.begin(), pass2.end());
    std::string t2;
    REQUIRE(eng.check_approval(re, "custom.watch", "sess-A", t2) ==
            recept::PolicyVerdict::Allow);
}

TEST_CASE("check_approval: a non-token field change is still refused",
          "[policy][approval][bind]")
{
    recept::PolicyEngine eng;
    recept::Envelope e;
    e.capability = "custom.watch";
    e.policy.requires_user_approval = true;
    const std::string pass1 =
        R"({"symbol":"BTC-USD","confirm_token":"local-approve-tok"})";
    e.payload.assign(pass1.begin(), pass1.end());
    std::string token;
    REQUIRE(eng.check_approval(e, "custom.watch", "sess-A", token) ==
            recept::PolicyVerdict::DenyApprovalNeeded);

    recept::Envelope re = e;
    re.reply_to = token;
    // Token rewritten legitimately, but `symbol` swapped under cover of it.
    const std::string pass2 =
        R"({"symbol":"DOGE-USD","confirm_token":")" + token + R"("})";
    re.payload.assign(pass2.begin(), pass2.end());
    std::string t2;
    REQUIRE(eng.check_approval(re, "custom.watch", "sess-A", t2) ==
            recept::PolicyVerdict::DenyMalformedApproval);
}
