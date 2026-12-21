// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// E2 — CapabilityRouter dispatch tests. Covers:
//   * Echo handler round-trip: Deliver(envelope) → handler → reply envelope.
//   * Unknown capability → status=UnknownCapability + ".error" reply.
//   * Malformed envelope → status=MalformedEnvelope.
//   * Expired Deliver → status=Expired.
//   * Cancelled before dispatch → status=Cancelled.
//   * Policy-driven approval round-trip via PolicyEngine.
//   * Audit sink fires once per dispatch.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/capability_handler.h"
#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/policy.h"
#include "y_agent_receptacle/router.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <vector>

namespace recept = y_agent_receptacle;

namespace
{

    recept::Envelope make_envelope(const std::string &capability,
                                   const std::string &payload_text,
                                   bool requires_approval = false,
                                   const std::string &message_id = "m1")
    {
        recept::Envelope e;
        e.protocol = std::string(recept::kProtocol);
        e.message_id = message_id;
        e.capability = capability;
        e.content_type = std::string(recept::kContentTypeJson);
        e.payload.assign(payload_text.begin(), payload_text.end());
        if (requires_approval)
        {
            e.policy.present = true;
            e.policy.requires_user_approval = true;
        }
        return e;
    }

    std::string text_of(const std::vector<std::uint8_t> &bytes)
    {
        return std::string(bytes.begin(), bytes.end());
    }

} // namespace

TEST_CASE("router dispatches echo capability successfully",
          "[router][echo]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("echo", R"({"hello":"world"})");
    const auto wire = recept::encode_json(env);

    recept::CallContext ctx;
    ctx.session_id = "deadbeef";
    auto out = router->dispatch(wire, ctx);

    REQUIRE(out.status == recept::DispatchStatus::Ok);
    REQUIRE(out.reply.capability == "echo");
    REQUIRE(out.reply.reply_to == "m1");
    REQUIRE(text_of(out.reply.payload) == R"({"hello":"world"})");
    REQUIRE_FALSE(out.reply_wire.empty());

    // Reply must itself be a decodable y-agent/1 envelope.
    auto round = recept::decode(out.reply_wire.data(), out.reply_wire.size());
    REQUIRE(round);
    REQUIRE(round->capability == "echo");
    REQUIRE(round->reply_to == "m1");
}

TEST_CASE("router rejects unknown capability with structured error",
          "[router][unknown]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("not.registered", R"({})");
    const auto wire = recept::encode_json(env);
    recept::CallContext ctx;
    auto out = router->dispatch(wire, ctx);

    REQUIRE(out.status == recept::DispatchStatus::UnknownCapability);
    REQUIRE(out.reply.capability == "not.registered.error");
    REQUIRE(text_of(out.reply.payload).find("unknown_capability") !=
            std::string::npos);
}

TEST_CASE("router rejects malformed envelope wire",
          "[router][malformed]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const std::string junk = "not an envelope";
    recept::CallContext ctx;
    auto out = router->dispatch(junk, ctx);

    REQUIRE(out.status == recept::DispatchStatus::MalformedEnvelope);
    // Even on malformed input the reply is itself a valid envelope so the
    // peer's request correlates.
    auto round = recept::decode(out.reply_wire.data(), out.reply_wire.size());
    REQUIRE(round);
    REQUIRE(round->capability == "receptacle.error");
}

TEST_CASE("router treats expired Deliver as DenyExpired",
          "[router][expired]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("echo", "");
    const auto wire = recept::encode_json(env);

    recept::CallContext ctx;
    // expires_at is in the past — router must short-circuit.
    ctx.expires_at_ms = 1;
    auto out = router->dispatch(wire, ctx);

    REQUIRE(out.status == recept::DispatchStatus::Expired);
    REQUIRE(out.reply.capability == "echo.error");
}

TEST_CASE("router honours cancellation before dispatch",
          "[router][cancel]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("echo", "");
    const auto wire = recept::encode_json(env);

    recept::CallContext ctx;
    ctx.cancel = std::make_shared<std::atomic<bool>>(true);
    auto out = router->dispatch(wire, ctx);
    REQUIRE(out.status == recept::DispatchStatus::Cancelled);
}

TEST_CASE("router enforces approval round-trip via PolicyEngine",
          "[router][approval]")
{
    auto engine = std::make_shared<recept::PolicyEngine>();
    recept::CapabilityRouter::Config rcfg;
    rcfg.policy_engine = engine;
    auto router = std::make_shared<recept::CapabilityRouter>(std::move(rcfg));
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("echo", R"({"x":1})", /*approval*/ true);
    const auto wire = recept::encode_json(env);

    recept::CallContext ctx;
    auto first = router->dispatch(wire, ctx);
    REQUIRE(first.status == recept::DispatchStatus::PendingApproval);

    // The reply carries a confirm_token; peer is expected to extract it
    // and resubmit. Fish it out by hand since we don't have an MCP-style
    // JSON-RPC parser in this test.
    const auto body = text_of(first.reply.payload);
    const auto needle = std::string(R"("confirm_token":")");
    const auto p = body.find(needle);
    REQUIRE(p != std::string::npos);
    const auto q = body.find('"', p + needle.size());
    REQUIRE(q != std::string::npos);
    const std::string token = body.substr(p + needle.size(),
                                          q - (p + needle.size()));
    REQUIRE(!token.empty());

    auto env2 = env;
    env2.reply_to = token;
    const auto wire2 = recept::encode_json(env2);
    auto second = router->dispatch(wire2, ctx);
    REQUIRE(second.status == recept::DispatchStatus::Ok);
}

TEST_CASE("router refuses a payload nested too deep to re-dump",
          "[router][policy]")
{
    // The approval fingerprint re-dumps the payload, and dump() recurses once
    // per level: 6000 levels overflowed a worker thread's stack.
    auto engine = std::make_shared<recept::PolicyEngine>();
    recept::CapabilityRouter::Config rcfg;
    rcfg.policy_engine = engine;
    auto router = std::make_shared<recept::CapabilityRouter>(std::move(rcfg));
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const std::string deep = R"({"a":)" + std::string(6000, '[') + std::string(6000, ']') + "}";
    recept::CallContext ctx;
    ctx.session_id = "deadbeef";
    auto out = router->dispatch(recept::encode_json(make_envelope("echo", deep)), ctx);
    REQUIRE(out.status == recept::DispatchStatus::PolicyDenied);
    REQUIRE(out.reply.reply_to == "m1");

    // At the limit it still goes through; brackets inside strings don't count.
    const std::string ok = std::string(recept::kMaxPayloadJsonDepth, '[') +
                           std::string(recept::kMaxPayloadJsonDepth, ']');
    REQUIRE(router->dispatch(recept::encode_json(make_envelope("echo", ok)), ctx).status ==
            recept::DispatchStatus::Ok);
    const std::string quoted = R"({"s":")" + std::string(500, '[') + R"("})";
    REQUIRE(router->dispatch(recept::encode_json(make_envelope("echo", quoted)), ctx).status ==
            recept::DispatchStatus::Ok);
    // Not JSON at all: never re-dumped, so not this check's business.
    REQUIRE_FALSE(recept::json_nesting_exceeds(
        reinterpret_cast<const std::uint8_t *>("[[[[ not json"), 12, 2));
}

TEST_CASE("router refuses approval when no engine wired",
          "[router][approval]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());
    const auto env = make_envelope("echo", "", /*approval*/ true);
    const auto wire = recept::encode_json(env);
    recept::CallContext ctx;
    auto out = router->dispatch(wire, ctx);
    REQUIRE(out.status == recept::DispatchStatus::PolicyDenied);
}

TEST_CASE("router emits an audit record per dispatch",
          "[router][audit]")
{
    std::vector<recept::AuditRecord> seen;
    recept::CapabilityRouter::Config rcfg;
    rcfg.audit = [&](const recept::AuditRecord &rec)
    { seen.push_back(rec); };
    auto router = std::make_shared<recept::CapabilityRouter>(std::move(rcfg));
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("echo", "");
    const auto wire = recept::encode_json(env);

    recept::CallContext ctx;
    ctx.session_id = "s1";
    router->dispatch(wire, ctx);
    router->dispatch(wire, ctx);
    REQUIRE(seen.size() == 2);
    REQUIRE(seen[0].status == recept::DispatchStatus::Ok);
    REQUIRE(seen[0].capability == "echo");
    REQUIRE(seen[0].session_id == "s1");
}

TEST_CASE("router accepts CBOR-form envelopes and replies in CBOR",
          "[router][cbor]")
{
    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<recept::EchoHandler>());

    const auto env = make_envelope("echo", "hello");
    const auto wire = recept::encode_cbor(env);
    recept::CallContext ctx;
    auto out = router->dispatch(wire.data(), wire.size(), ctx);
    REQUIRE(out.status == recept::DispatchStatus::Ok);
    REQUIRE(out.reply_format == recept::WireFormat::Cbor);

    auto round = recept::decode_cbor(out.reply_wire.data(),
                                     out.reply_wire.size());
    REQUIRE(round);
    REQUIRE(round->capability == "echo");
}

TEST_CASE("router rejects tool-narrowing into the empty set",
          "[router][tools]")
{
    // Build a handler whose ceiling is {read_file} and have the envelope
    // ask for {delete_file} — the intersection is empty and the router
    // must reject before dispatching.
    class FileHandler : public recept::CapabilityHandler
    {
    public:
        std::string capability() const override { return "file.read"; }
        const std::vector<std::string> &allowed_tools_ceiling() const override
        {
            static const std::vector<std::string> kCeiling = {"read_file"};
            return kCeiling;
        }
        recept::CapabilityResult handle(const recept::Envelope &,
                                        const recept::CallContext &) override
        {
            return recept::make_json_result(R"({"ok":true})");
        }
    };

    auto router = std::make_shared<recept::CapabilityRouter>();
    router->register_handler(std::make_shared<FileHandler>());

    auto env = make_envelope("file.read", "");
    env.policy.present = true;
    env.policy.allowed_tools = {"delete_file"};
    const auto wire = recept::encode_json(env);
    recept::CallContext ctx;
    auto out = router->dispatch(wire, ctx);
    REQUIRE(out.status == recept::DispatchStatus::PolicyDenied);
}
