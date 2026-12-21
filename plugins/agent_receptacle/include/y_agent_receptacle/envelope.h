// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-agent/1 capability envelope.
//
// The envelope is the unit any agent capability rides on. Y itself stays
// payload-agnostic — it carries the envelope as opaque bytes inside the
// existing Deliver/ReplyText frames. Only the receptacle (this plugin)
// understands envelopes; the daemon never parses one.
//
// Wire formats:
//
//   1. JSON  (default; human-debuggable). `payload` is base64-encoded so
//      JSON's string rules don't mangle binary bytes.
//
//        {
//          "protocol":"y-agent/1",
//          "message_id":"…","reply_to":"…",
//          "capability":"echo","content_type":"application/json",
//          "payload":"<base64>","ttl":300,
//          "policy":{"requires_user_approval":false,
//                    "max_cost":"0.50usd",
//                    "allowed_tools":["read_file","search"]}
//        }
//
//   2. CBOR  (wire-efficient). `payload` is a CBOR byte string.
//
// Either form is acceptable on the Y session wire (Deliver.text). Receivers
// MUST autodetect from the first byte: '{' (0x7B) → JSON, 0xA0–0xBB
// (major-type 5 map header) → CBOR. Senders SHOULD use JSON unless a peer
// explicitly negotiates CBOR; CBOR support is provided so this plugin can
// emit it when binary payloads make base64 inflation expensive.
//
// Forward compatibility: both codecs MUST ignore unknown map keys, matching
// the discipline of agent::plugin::decode(). A v1.x sender that adds a
// `trace_id` field MUST NOT break a v1.0 receiver.
#pragma once

#include "agent/plugin_util.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace y_agent_receptacle
{
    inline constexpr std::string_view kProtocol = "y-agent/1";

    // Canonical content-type strings. Senders MAY use other values; the
    // receptacle's handlers decide what they can interpret.
    inline constexpr std::string_view kContentTypeJson = "application/json";
    inline constexpr std::string_view kContentTypeCbor = "application/cbor";
    inline constexpr std::string_view kContentTypeOctets = "application/octet-stream";
    inline constexpr std::string_view kContentTypeText = "text/plain";

    // Policy hints carried by the envelope. The receptacle's local config is the
    // ceiling — these fields can only NARROW it. A peer cannot grant itself
    // tools the host hasn't allowed.
    struct EnvelopePolicy
    {
        // Whether the receptacle should hold the request and emit a
        // `pending_approval` envelope back to the peer before dispatching to a
        // handler. Defaults to false; some capabilities (e.g. shell.request)
        // override that default at the handler level.
        bool requires_user_approval = false;
        // Free-form budget hint interpreted by cost-bearing handlers
        // (llm.query, payment.intent). Receptacle does not interpret beyond
        // forwarding it to the handler.
        std::string max_cost;
        // Per-call tool narrowing. Intersected with the handler's local
        // allowlist; never widened.
        std::vector<std::string> allowed_tools;
        // Set when the policy object was present on the wire. Distinguishes
        // "no policy block at all" from "policy block with defaults"; mostly a
        // round-trip aid for tests.
        bool present = false;
    };

    struct Envelope
    {
        std::string protocol = std::string(kProtocol);
        std::string message_id;
        std::string reply_to;
        std::string capability;
        std::string content_type = std::string(kContentTypeJson);
        std::vector<std::uint8_t> payload;
        // Advisory end-to-end deadline in seconds from envelope creation. The
        // receptacle compares this against the Deliver's wall-clock-derived
        // expires_at to decide whether to short-circuit with `expired`.
        // 0 = no envelope-level deadline (Y's own expires_at still applies).
        std::uint64_t ttl_seconds = 0;
        EnvelopePolicy policy;
    };

    // JSON codec. `encode_json` produces canonical-order keys so test fixtures
    // stay reproducible; `decode_json` accepts any key order and ignores unknown
    // keys. Returns std::nullopt on malformed JSON, missing protocol/capability,
    // or wrong protocol value.
    std::string encode_json(const Envelope &e);
    std::optional<Envelope> decode_json(std::string_view text);

    // CBOR codec. `encode_cbor` always emits a definite-length map; `decode_cbor`
    // tolerates definite-length maps with unknown keys. Returns std::nullopt on
    // malformed CBOR or protocol mismatch.
    std::vector<std::uint8_t> encode_cbor(const Envelope &e);
    std::optional<Envelope> decode_cbor(const std::uint8_t *data,
                                        std::size_t len);

    // Wire-format autodetect. Looks at the first byte: '{' (0x7B) selects JSON,
    // 0xA0–0xBB (CBOR major-type 5 map header, definite-length) selects CBOR.
    // Anything else returns std::nullopt without attempting either codec. This
    // keeps the dispatch path from emitting double-error logs for malformed
    // non-envelope traffic (e.g. a peer accidentally sending plain text).
    enum class WireFormat
    {
        Unknown,
        Json,
        Cbor
    };
    WireFormat detect_wire_format(const std::uint8_t *data,
                                  std::size_t len);

    // One-shot decoder that calls detect_wire_format() and then the right inner
    // decoder. The std::string overload reuses the same dispatch — strings can
    // carry either JSON text or raw CBOR bytes (CBOR is binary-safe inside an
    // std::string buffer).
    std::optional<Envelope> decode(const std::uint8_t *data, std::size_t len);
    std::optional<Envelope> decode(std::string_view buf);

    // Nesting limit for a JSON payload. nlohmann::json parses and frees deep
    // input without recursing, but dump() recurses once per level, and the
    // policy fingerprint and several handlers re-dump the peer's payload: a
    // 16 KB {"a":[[[...]]]} overflowed a worker thread's stack. The router
    // refuses deeper payloads before any of that runs.
    inline constexpr std::size_t kMaxPayloadJsonDepth = 64;

    // True when `data` is JSON text whose arrays/objects nest deeper than
    // `max_depth`. Anything that is not JSON returns false (it is never
    // re-dumped). Parses without building a document.
    bool json_nesting_exceeds(const std::uint8_t *data, std::size_t len,
                              std::size_t max_depth = kMaxPayloadJsonDepth);

    // Base64 encode/decode used by the JSON codec for the `payload` field.
    // Standard alphabet (RFC 4648), with padding on encode and tolerated on
    // decode.
    //
    // These are re-exports of the shared SDK codec in agent/plugin_util.h, not a
    // second implementation: handlers include this header for the envelope, and
    // binary results that ride inside a JSON-formatted reply payload need the
    // same codec the envelope itself uses. There is exactly one implementation
    // in the tree and both the receptacle and llm_bridge link it.
    inline std::string base64_encode(const std::uint8_t *data, std::size_t len)
    {
        return agent::plugin::util::base64_encode(data, len);
    }
    inline std::optional<std::vector<std::uint8_t>>
    base64_decode(std::string_view encoded)
    {
        return agent::plugin::util::base64_decode(encoded);
    }
} // namespace y_agent_receptacle
