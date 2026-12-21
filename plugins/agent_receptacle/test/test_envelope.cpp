// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// E1 — envelope codec round-trip tests. Verify:
//   * JSON encode → decode_json yields the same Envelope.
//   * CBOR encode → decode_cbor yields the same Envelope.
//   * detect_wire_format / decode autodetect both forms.
//   * Forward compatibility: unknown JSON / CBOR keys are skipped.
//   * Protocol mismatch is rejected.
//   * base64 round-trip handles empty, 1-byte, 2-byte, and large inputs.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/envelope.h"

#include <cstring>
#include <string>
#include <vector>

namespace recept = y_agent_receptacle;

namespace
{

    recept::Envelope make_sample()
    {
        recept::Envelope e;
        e.protocol = std::string(recept::kProtocol);
        e.message_id = "a1b2c3d4-e5f6-7890-abcd-ef0123456789";
        e.reply_to = "00000000-0000-0000-0000-000000000000";
        e.capability = "mcp.call";
        e.content_type = std::string(recept::kContentTypeJson);
        const char *body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list"})";
        e.payload.assign(reinterpret_cast<const std::uint8_t *>(body),
                         reinterpret_cast<const std::uint8_t *>(body) + std::strlen(body));
        e.ttl_seconds = 300;
        e.policy.present = true;
        e.policy.requires_user_approval = false;
        e.policy.max_cost = "0.50usd";
        e.policy.allowed_tools = {"read_file", "search"};
        return e;
    }

    bool envelopes_equal(const recept::Envelope &a, const recept::Envelope &b)
    {
        return a.protocol == b.protocol &&
               a.message_id == b.message_id &&
               a.reply_to == b.reply_to &&
               a.capability == b.capability &&
               a.content_type == b.content_type &&
               a.payload == b.payload &&
               a.ttl_seconds == b.ttl_seconds &&
               a.policy.requires_user_approval == b.policy.requires_user_approval &&
               a.policy.max_cost == b.policy.max_cost &&
               a.policy.allowed_tools == b.policy.allowed_tools;
    }

} // namespace

TEST_CASE("base64 round-trip handles edge cases", "[envelope][base64]")
{
    SECTION("empty")
    {
        REQUIRE(recept::base64_encode(nullptr, 0) == "");
        auto r = recept::base64_decode("");
        REQUIRE(r);
        REQUIRE(r->empty());
    }
    SECTION("one byte")
    {
        const std::uint8_t b[] = {'a'};
        const auto enc = recept::base64_encode(b, 1);
        REQUIRE(enc == "YQ==");
        auto dec = recept::base64_decode(enc);
        REQUIRE(dec);
        REQUIRE(*dec == std::vector<std::uint8_t>{'a'});
    }
    SECTION("two bytes")
    {
        const std::uint8_t b[] = {'a', 'b'};
        const auto enc = recept::base64_encode(b, 2);
        REQUIRE(enc == "YWI=");
        auto dec = recept::base64_decode(enc);
        REQUIRE(dec);
        REQUIRE(*dec == std::vector<std::uint8_t>{'a', 'b'});
    }
    SECTION("256 distinct bytes")
    {
        std::vector<std::uint8_t> in(256);
        for (int i = 0; i < 256; ++i)
            in[i] = static_cast<std::uint8_t>(i);
        const auto enc = recept::base64_encode(in.data(), in.size());
        auto dec = recept::base64_decode(enc);
        REQUIRE(dec);
        REQUIRE(*dec == in);
    }
    SECTION("rejects bogus character")
    {
        auto dec = recept::base64_decode("!!!!");
        REQUIRE_FALSE(dec);
    }
    SECTION("tolerates internal whitespace")
    {
        auto dec = recept::base64_decode("YQ ==");
        REQUIRE(dec);
        REQUIRE(*dec == std::vector<std::uint8_t>{'a'});
    }
}

TEST_CASE("JSON envelope round-trip preserves all fields",
          "[envelope][json]")
{
    const auto src = make_sample();
    const auto text = recept::encode_json(src);
    INFO("JSON envelope text: " << text);
    REQUIRE(text.find(R"("protocol":")") != std::string::npos);

    auto decoded = recept::decode_json(text);
    REQUIRE(decoded);
    REQUIRE(envelopes_equal(src, *decoded));
}

TEST_CASE("CBOR envelope round-trip preserves all fields",
          "[envelope][cbor]")
{
    const auto src = make_sample();
    const auto bytes = recept::encode_cbor(src);
    REQUIRE(!bytes.empty());

    auto decoded = recept::decode_cbor(bytes.data(), bytes.size());
    REQUIRE(decoded);
    REQUIRE(envelopes_equal(src, *decoded));
}

TEST_CASE("detect_wire_format picks the right codec",
          "[envelope][autodetect]")
{
    const auto src = make_sample();
    const auto json_text = recept::encode_json(src);
    const auto cbor_bytes = recept::encode_cbor(src);

    REQUIRE(recept::detect_wire_format(
                reinterpret_cast<const std::uint8_t *>(json_text.data()),
                json_text.size()) == recept::WireFormat::Json);
    REQUIRE(recept::detect_wire_format(
                cbor_bytes.data(), cbor_bytes.size()) ==
            recept::WireFormat::Cbor);

    SECTION("JSON with leading whitespace")
    {
        const std::string padded = "  " + json_text;
        REQUIRE(recept::detect_wire_format(
                    reinterpret_cast<const std::uint8_t *>(padded.data()),
                    padded.size()) == recept::WireFormat::Json);
    }
    SECTION("garbage bytes return Unknown")
    {
        const std::uint8_t junk[] = {0x00, 0x01, 0x02};
        REQUIRE(recept::detect_wire_format(junk, sizeof(junk)) ==
                recept::WireFormat::Unknown);
    }
    SECTION("decode() autodetects both")
    {
        auto from_json = recept::decode(
            reinterpret_cast<const std::uint8_t *>(json_text.data()),
            json_text.size());
        auto from_cbor = recept::decode(cbor_bytes.data(), cbor_bytes.size());
        REQUIRE(from_json);
        REQUIRE(from_cbor);
        REQUIRE(envelopes_equal(*from_json, *from_cbor));
    }
}

TEST_CASE("JSON decoder ignores unknown top-level keys",
          "[envelope][forward-compat]")
{
    const std::string text = R"({
        "protocol": "y-agent/1",
        "message_id": "m1",
        "capability": "echo",
        "content_type": "application/json",
        "payload": "",
        "future_field": "ignored",
        "another": {"nested": [1,2,3]}
    })";
    auto e = recept::decode_json(text);
    REQUIRE(e);
    REQUIRE(e->message_id == "m1");
    REQUIRE(e->capability == "echo");
}

TEST_CASE("CBOR decoder ignores unknown top-level keys",
          "[envelope][forward-compat]")
{
    // Hand-build a CBOR map: 5 pairs — protocol, message_id, capability,
    // content_type, payload — plus a future_field (text -> uint).
    std::vector<std::uint8_t> bytes;
    auto put = [&](std::initializer_list<std::uint8_t> bs)
    {
        bytes.insert(bytes.end(), bs.begin(), bs.end());
    };
    auto put_text = [&](const std::string &s)
    {
        if (s.size() < 24)
        {
            bytes.push_back(static_cast<std::uint8_t>(0x60 | s.size()));
        }
        else
        {
            bytes.push_back(0x78);
            bytes.push_back(static_cast<std::uint8_t>(s.size()));
        }
        bytes.insert(bytes.end(), s.begin(), s.end());
    };
    auto put_bytes_empty = [&]
    {
        bytes.push_back(0x40); // bytes(0)
    };
    auto put_uint_small = [&](std::uint8_t v)
    {
        if (v <= 23)
            bytes.push_back(v);
        else
        {
            bytes.push_back(0x18);
            bytes.push_back(v);
        }
    };

    put({0xA6}); // map(6)
    put_text("protocol");
    put_text("y-agent/1");
    put_text("message_id");
    put_text("m1");
    put_text("capability");
    put_text("echo");
    put_text("content_type");
    put_text("application/json");
    put_text("payload");
    put_bytes_empty();
    put_text("future_field");
    put_uint_small(42);

    auto e = recept::decode_cbor(bytes.data(), bytes.size());
    REQUIRE(e);
    REQUIRE(e->capability == "echo");
}

TEST_CASE("CBOR decoder rejects a length that wraps the bounds check",
          "[envelope][error]")
{
    // map(1) { "protocol": text(2^64 - 1) "x" } — `pos + len` wraps to a
    // small value; the reader must refuse it, not assign 2^64 bytes.
    std::vector<std::uint8_t> bytes = {0xA1, 0x68, 'p', 'r', 'o', 't', 'o', 'c', 'o', 'l', 0x7B};
    bytes.insert(bytes.end(), 8, 0xFF);
    bytes.push_back('x');
    REQUIRE(bytes.size() == 20);
    REQUIRE_FALSE(recept::decode_cbor(bytes.data(), bytes.size()));

    // The same length on a skipped (unknown) key and in the payload bytes.
    std::vector<std::uint8_t> skipped = {0xA1, 0x61, 'z', 0x7B};
    skipped.insert(skipped.end(), 8, 0xFF);
    skipped.push_back('x');
    REQUIRE_FALSE(recept::decode_cbor(skipped.data(), skipped.size()));
    std::vector<std::uint8_t> payload = {0xA1, 0x67, 'p', 'a', 'y', 'l', 'o', 'a', 'd', 0x5B};
    payload.insert(payload.end(), 8, 0xFF);
    payload.push_back('x');
    REQUIRE_FALSE(recept::decode_cbor(payload.data(), payload.size()));
}

TEST_CASE("CBOR decoder bounds the nesting of a skipped item",
          "[envelope][error]")
{
    // map(1) { "z": [[[[ ... 200000 deep ... 0 ]]]] }: skipping it must not
    // recurse once per level (that overflowed the stack).
    std::vector<std::uint8_t> bytes = {0xA1, 0x61, 'z'};
    bytes.insert(bytes.end(), 200000, 0x81); // array(1)
    bytes.push_back(0x00);
    REQUIRE_FALSE(recept::decode_cbor(bytes.data(), bytes.size()));
}

TEST_CASE("decoder rejects wrong protocol", "[envelope][error]")
{
    const std::string text = R"({
        "protocol": "y-future/2",
        "message_id": "m1",
        "capability": "echo",
        "content_type": "application/json",
        "payload": ""
    })";
    REQUIRE_FALSE(recept::decode_json(text));
}

TEST_CASE("decoder rejects missing capability", "[envelope][error]")
{
    const std::string text = R"({
        "protocol": "y-agent/1",
        "message_id": "m1",
        "content_type": "application/json",
        "payload": ""
    })";
    REQUIRE_FALSE(recept::decode_json(text));
}

TEST_CASE("policy block is optional", "[envelope][policy]")
{
    auto src = make_sample();
    src.policy = recept::EnvelopePolicy{}; // reset to defaults, not present
    const auto text = recept::encode_json(src);
    INFO(text);
    REQUIRE(text.find("policy") == std::string::npos);
    auto decoded = recept::decode_json(text);
    REQUIRE(decoded);
    REQUIRE_FALSE(decoded->policy.present);
}

TEST_CASE("binary payload round-trips through CBOR cleanly",
          "[envelope][cbor][binary]")
{
    recept::Envelope src;
    src.protocol = std::string(recept::kProtocol);
    src.message_id = "bin1";
    src.capability = "file.read";
    src.content_type = std::string(recept::kContentTypeOctets);
    src.payload.resize(2048);
    for (std::size_t i = 0; i < src.payload.size(); ++i)
    {
        src.payload[i] = static_cast<std::uint8_t>(i & 0xFF);
    }
    const auto bytes = recept::encode_cbor(src);
    auto decoded = recept::decode_cbor(bytes.data(), bytes.size());
    REQUIRE(decoded);
    REQUIRE(decoded->payload == src.payload);
}

// B1 regression — the `custom.alert` push wire shape.
//
// watch_eval_mcp hand-builds its alert envelope rather than going through a
// codec, so nothing else in the build pins its shape. It emitted `payload` as
// a nested JSON OBJECT, which decode_json does not read: the envelope decodes
// *successfully* with an empty payload, so the Analyst's routing fields
// (notify_session_id, watch_id) vanish with no error and no log. These two
// cases pin both halves of that: base64 carries the body, an object does not.
TEST_CASE("alert envelope: base64 payload survives the reference decoder",
          "[envelope][alert]")
{
    const std::string body =
        R"({"watch_id":"w1","notify_session_id":"aaaa","symbol":"BTC"})";
    const std::string wire =
        R"({"protocol":"y-agent/1","capability":"custom.alert",)"
        R"("content_type":"application/json","payload":")" +
        recept::base64_encode(
            reinterpret_cast<const std::uint8_t *>(body.data()), body.size()) +
        R"("})";

    auto env = recept::decode(wire);
    REQUIRE(env);
    CHECK(env->capability == "custom.alert");
    REQUIRE_FALSE(env->payload.empty());
    CHECK(std::string(env->payload.begin(), env->payload.end()) == body);
}

TEST_CASE("alert envelope: an object payload decodes to an empty body",
          "[envelope][alert]")
{
    // The pre-fix shape. Documented here so the failure mode stays visible:
    // this is not an error, which is exactly what made it hard to notice.
    const std::string wire =
        R"({"protocol":"y-agent/1","capability":"custom.alert",)"
        R"("content_type":"application/json",)"
        R"("payload":{"watch_id":"w1","notify_session_id":"aaaa"}})";

    auto env = recept::decode(wire);
    REQUIRE(env);
    CHECK(env->capability == "custom.alert");
    CHECK(env->payload.empty());
}
