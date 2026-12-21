// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Envelope codec — see include/y_agent_receptacle/envelope.h for the wire
// contract. This file implements the JSON + CBOR encoders/decoders; the
// base64 the JSON side needs comes from the shared SDK
// (agent/plugin_util.h), re-exported by envelope.h for handler authors.
//
// CBOR subset: identical to plugin_proto.cpp — major types 0 (uint),
// 2 (bytes), 3 (text), 4 (array), 5 (map), 7 (bool). The writer never
// emits indefinite-length items and the reader rejects them, so the wire
// stays canonical between honest peers.
#include "y_agent_receptacle/envelope.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <utility>

namespace y_agent_receptacle
{
    namespace
    {
        using json = nlohmann::json;

        // ---------------------------------------------------------------------------
        // CBOR writer / reader — same shape as the one in plugin_proto.cpp. We keep
        // it private to this file rather than sharing the daemon-side helpers to
        // avoid taking a link-time dependency on agent_core.
        // ---------------------------------------------------------------------------

        class CborWriter
        {
        public:
            std::vector<std::uint8_t> &buffer() { return buf_; }
            void put_uint(std::uint64_t v) { put_typed(0, v); }
            void put_bool(bool b) { buf_.push_back(b ? 0xF5 : 0xF4); }
            void put_bytes(const std::uint8_t *p, std::size_t n)
            {
                put_typed(2, n);
                buf_.insert(buf_.end(), p, p + n);
            }
            void put_text(std::string_view s)
            {
                put_typed(3, s.size());
                buf_.insert(buf_.end(),
                            reinterpret_cast<const std::uint8_t *>(s.data()),
                            reinterpret_cast<const std::uint8_t *>(s.data()) + s.size());
            }
            void put_map_header(std::size_t pair_count) { put_typed(5, pair_count); }
            void put_array_header(std::size_t item_count) { put_typed(4, item_count); }

        private:
            void put_typed(std::uint8_t major, std::uint64_t arg)
            {
                const std::uint8_t mt = static_cast<std::uint8_t>(major << 5);
                if (arg <= 23)
                {
                    buf_.push_back(mt | static_cast<std::uint8_t>(arg));
                }
                else if (arg <= 0xFF)
                {
                    buf_.push_back(mt | 24);
                    buf_.push_back(static_cast<std::uint8_t>(arg));
                }
                else if (arg <= 0xFFFF)
                {
                    buf_.push_back(mt | 25);
                    buf_.push_back(static_cast<std::uint8_t>((arg >> 8) & 0xFF));
                    buf_.push_back(static_cast<std::uint8_t>(arg & 0xFF));
                }
                else if (arg <= 0xFFFFFFFFull)
                {
                    buf_.push_back(mt | 26);
                    for (int i = 3; i >= 0; --i)
                        buf_.push_back(static_cast<std::uint8_t>((arg >> (i * 8)) & 0xFF));
                }
                else
                {
                    buf_.push_back(mt | 27);
                    for (int i = 7; i >= 0; --i)
                        buf_.push_back(static_cast<std::uint8_t>((arg >> (i * 8)) & 0xFF));
                }
            }

            std::vector<std::uint8_t> buf_;
        };

        class CborReader
        {
        public:
            CborReader(const std::uint8_t *data, std::size_t len) : data_(data), len_(len) {}
            std::size_t remaining() const { return pos_ >= len_ ? 0 : len_ - pos_; }

            bool read_uint(std::uint64_t &out)
            {
                std::uint8_t major = 0;
                std::uint64_t arg = 0;
                if (!read_head(major, arg))
                    return false;
                if (major != 0)
                    return false;
                out = arg;
                return true;
            }
            bool read_bool(bool &out)
            {
                if (pos_ >= len_)
                    return false;
                const std::uint8_t b = data_[pos_];
                if (b == 0xF4)
                {
                    out = false;
                    ++pos_;
                    return true;
                }
                if (b == 0xF5)
                {
                    out = true;
                    ++pos_;
                    return true;
                }
                return false;
            }
            bool read_text(std::string &out)
            {
                std::uint8_t major = 0;
                std::uint64_t len = 0;
                if (!read_head(major, len))
                    return false;
                // The bounds check is `len > len_ - pos_`, as in the SDK's
                // plugin_proto.cpp (Audit C6): `pos_ + len` wraps on a
                // peer-supplied 64-bit length and lets it past the guard.
                // read_head leaves pos_ <= len_, so len_ - pos_ never wraps.
                if (major != 3 || len > len_ - pos_)
                    return false;
                out.assign(reinterpret_cast<const char *>(data_ + pos_), len);
                pos_ += len;
                return true;
            }
            bool read_bytes(std::vector<std::uint8_t> &out)
            {
                std::uint8_t major = 0;
                std::uint64_t len = 0;
                if (!read_head(major, len))
                    return false;
                // Tolerate either bytes (major 2) or text (major 3) here — some
                // senders may have base64-decoded text and re-emitted it as a text
                // string. Decoder accepts both; encoder always emits bytes.
                if ((major != 2 && major != 3) || len > len_ - pos_)
                    return false; // overflow-safe: see read_text
                out.assign(data_ + pos_, data_ + pos_ + len);
                pos_ += len;
                return true;
            }
            bool read_map_header(std::uint64_t &pair_count)
            {
                std::uint8_t major = 0;
                if (!read_head(major, pair_count))
                    return false;
                return major == 5 && pair_count <= remaining() / 2;
            }
            bool read_array_header(std::uint64_t &item_count)
            {
                std::uint8_t major = 0;
                if (!read_head(major, item_count))
                    return false;
                return major == 4 && item_count <= remaining();
            }
            // Skip any one item, used to tolerate unknown keys. Bounded
            // recursion, as in the SDK's reader: a message of 1-byte array
            // heads nests deep enough to overflow the stack. Real envelopes
            // are a few levels deep.
            bool skip_item(std::size_t depth = 0)
            {
                constexpr std::size_t kMaxSkipDepth = 64;
                if (depth >= kMaxSkipDepth)
                    return false;
                std::uint8_t major = 0;
                std::uint64_t arg = 0;
                if (!read_head(major, arg))
                    return false;
                switch (major)
                {
                case 0:
                case 1:
                    return true;
                case 2:
                case 3:
                    if (arg > len_ - pos_)
                        return false; // overflow-safe: see read_text
                    pos_ += arg;
                    return true;
                case 4:
                    for (std::uint64_t i = 0; i < arg; ++i)
                        if (!skip_item(depth + 1))
                            return false;
                    return true;
                case 5:
                    for (std::uint64_t i = 0; i < arg; ++i)
                    {
                        if (!skip_item(depth + 1))
                            return false;
                        if (!skip_item(depth + 1))
                            return false;
                    }
                    return true;
                case 7:
                    return true;
                default:
                    return false;
                }
            }

        private:
            bool read_head(std::uint8_t &major, std::uint64_t &arg)
            {
                if (pos_ >= len_)
                    return false;
                const std::uint8_t b = data_[pos_++];
                major = static_cast<std::uint8_t>(b >> 5);
                const std::uint8_t info = b & 0x1F;
                if (info < 24)
                {
                    arg = info;
                    return true;
                }
                std::size_t extra = 0;
                switch (info)
                {
                case 24:
                    extra = 1;
                    break;
                case 25:
                    extra = 2;
                    break;
                case 26:
                    extra = 4;
                    break;
                case 27:
                    extra = 8;
                    break;
                default:
                    return false;
                }
                if (pos_ + extra > len_)
                    return false;
                arg = 0;
                for (std::size_t i = 0; i < extra; ++i)
                    arg = (arg << 8) | data_[pos_++];
                return true;
            }

            const std::uint8_t *data_;
            std::size_t len_;
            std::size_t pos_ = 0;
        };

        // ---------------------------------------------------------------------------
        // Policy ↔ JSON / CBOR
        // ---------------------------------------------------------------------------

        json policy_to_json(const EnvelopePolicy &p)
        {
            json out = json::object();
            out["requires_user_approval"] = p.requires_user_approval;
            if (!p.max_cost.empty())
                out["max_cost"] = p.max_cost;
            if (!p.allowed_tools.empty())
                out["allowed_tools"] = p.allowed_tools;
            return out;
        }

        EnvelopePolicy policy_from_json(const json &j)
        {
            EnvelopePolicy out;
            out.present = true;
            if (j.contains("requires_user_approval") &&
                j["requires_user_approval"].is_boolean())
            {
                out.requires_user_approval = j["requires_user_approval"].get<bool>();
            }
            if (j.contains("max_cost") && j["max_cost"].is_string())
            {
                out.max_cost = j["max_cost"].get<std::string>();
            }
            if (j.contains("allowed_tools") && j["allowed_tools"].is_array())
            {
                for (const auto &v : j["allowed_tools"])
                {
                    if (v.is_string())
                        out.allowed_tools.push_back(v.get<std::string>());
                }
            }
            return out;
        }

        void write_policy_cbor(CborWriter &w, const EnvelopePolicy &p)
        {
            std::size_t pairs = 1; // always emit the flag
            if (!p.max_cost.empty())
                ++pairs;
            if (!p.allowed_tools.empty())
                ++pairs;
            w.put_map_header(pairs);
            w.put_text("requires_user_approval");
            w.put_bool(p.requires_user_approval);
            if (!p.max_cost.empty())
            {
                w.put_text("max_cost");
                w.put_text(p.max_cost);
            }
            if (!p.allowed_tools.empty())
            {
                w.put_text("allowed_tools");
                w.put_array_header(p.allowed_tools.size());
                for (const auto &s : p.allowed_tools)
                    w.put_text(s);
            }
        }

        bool read_policy_cbor(CborReader &r, EnvelopePolicy &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            out.present = true;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "requires_user_approval")
                {
                    if (!r.read_bool(out.requires_user_approval))
                        return false;
                }
                else if (key == "max_cost")
                {
                    if (!r.read_text(out.max_cost))
                        return false;
                }
                else if (key == "allowed_tools")
                {
                    std::uint64_t count = 0;
                    if (!r.read_array_header(count))
                        return false;
                    out.allowed_tools.clear();
                    // count is bounded by the bytes left, not by memory: a
                    // header claiming millions of names must not reserve them.
                    out.allowed_tools.reserve(std::min<std::uint64_t>(count, 64));
                    for (std::uint64_t j = 0; j < count; ++j)
                    {
                        std::string s;
                        if (!r.read_text(s))
                            return false;
                        out.allowed_tools.push_back(std::move(s));
                    }
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

    } // namespace

    // ---------------------------------------------------------------------------
    // JSON codec
    // ---------------------------------------------------------------------------

    std::string encode_json(const Envelope &e)
    {
        json j = json::object();
        j["protocol"] = e.protocol;
        j["message_id"] = e.message_id;
        if (!e.reply_to.empty())
            j["reply_to"] = e.reply_to;
        j["capability"] = e.capability;
        j["content_type"] = e.content_type;
        j["payload"] = base64_encode(e.payload.data(), e.payload.size());
        if (e.ttl_seconds > 0)
            j["ttl"] = e.ttl_seconds;
        if (e.policy.present || e.policy.requires_user_approval ||
            !e.policy.max_cost.empty() || !e.policy.allowed_tools.empty())
        {
            j["policy"] = policy_to_json(e.policy);
        }
        // dump() picks an implementation-defined key order; nlohmann::json sorts
        // alphabetically by default which is fine for our round-trip tests.
        return j.dump();
    }

    namespace
    {
        // SAX consumer that only tracks the depth. It reads to the end, so
        // only a payload that is valid JSON counts as too deep: the parser
        // itself is iterative, and builds nothing here.
        struct DepthProbe
        {
            std::size_t max_depth;
            std::size_t depth = 0;
            bool too_deep = false;

            bool open()
            {
                if (++depth > max_depth)
                    too_deep = true;
                return true;
            }
            bool null() { return true; }
            bool boolean(bool) { return true; }
            bool number_integer(json::number_integer_t) { return true; }
            bool number_unsigned(json::number_unsigned_t) { return true; }
            bool number_float(json::number_float_t, const json::string_t &) { return true; }
            bool string(json::string_t &) { return true; }
            bool binary(json::binary_t &) { return true; }
            bool start_object(std::size_t) { return open(); }
            bool key(json::string_t &) { return true; }
            bool end_object()
            {
                --depth;
                return true;
            }
            bool start_array(std::size_t) { return open(); }
            bool end_array()
            {
                --depth;
                return true;
            }
            bool parse_error(std::size_t, const std::string &, const nlohmann::detail::exception &)
            {
                return false;
            }
        };
    } // namespace

    bool json_nesting_exceeds(const std::uint8_t *data, std::size_t len,
                              std::size_t max_depth)
    {
        DepthProbe probe{max_depth};
        return json::sax_parse(data, data + len, &probe) && probe.too_deep;
    }

    std::optional<Envelope> decode_json(std::string_view text)
    {
        json j;
        try
        {
            j = json::parse(text);
        }
        catch (const std::exception &)
        {
            return std::nullopt;
        }
        if (!j.is_object())
            return std::nullopt;
        if (!j.contains("protocol") || !j["protocol"].is_string())
            return std::nullopt;
        if (j["protocol"].get<std::string>() != std::string(kProtocol))
        {
            return std::nullopt;
        }

        Envelope e;
        e.protocol = j["protocol"].get<std::string>();
        if (j.contains("message_id") && j["message_id"].is_string())
            e.message_id = j["message_id"].get<std::string>();
        if (j.contains("reply_to") && j["reply_to"].is_string())
            e.reply_to = j["reply_to"].get<std::string>();
        if (j.contains("capability") && j["capability"].is_string())
            e.capability = j["capability"].get<std::string>();
        if (j.contains("content_type") && j["content_type"].is_string())
            e.content_type = j["content_type"].get<std::string>();
        if (j.contains("payload") && j["payload"].is_string())
        {
            auto bytes = base64_decode(j["payload"].get<std::string>());
            if (!bytes)
                return std::nullopt;
            e.payload = std::move(*bytes);
        }
        if (j.contains("ttl") && j["ttl"].is_number_unsigned())
        {
            e.ttl_seconds = j["ttl"].get<std::uint64_t>();
        }
        else if (j.contains("ttl") && j["ttl"].is_number_integer())
        {
            const auto v = j["ttl"].get<long long>();
            e.ttl_seconds = v < 0 ? 0u : static_cast<std::uint64_t>(v);
        }
        if (j.contains("policy") && j["policy"].is_object())
        {
            e.policy = policy_from_json(j["policy"]);
        }
        if (e.capability.empty())
            return std::nullopt;
        return e;
    }

    // ---------------------------------------------------------------------------
    // CBOR codec
    // ---------------------------------------------------------------------------

    std::vector<std::uint8_t> encode_cbor(const Envelope &e)
    {
        CborWriter w;
        // Count emitted keys up front so we can write a definite-length map.
        std::size_t pairs = 4; // protocol, message_id, capability, content_type
        if (!e.reply_to.empty())
            ++pairs;
        ++pairs; // payload always present (may be empty bytes)
        if (e.ttl_seconds > 0)
            ++pairs;
        if (e.policy.present || e.policy.requires_user_approval ||
            !e.policy.max_cost.empty() || !e.policy.allowed_tools.empty())
            ++pairs;

        w.put_map_header(pairs);
        w.put_text("protocol");
        w.put_text(e.protocol);
        w.put_text("message_id");
        w.put_text(e.message_id);
        if (!e.reply_to.empty())
        {
            w.put_text("reply_to");
            w.put_text(e.reply_to);
        }
        w.put_text("capability");
        w.put_text(e.capability);
        w.put_text("content_type");
        w.put_text(e.content_type);
        w.put_text("payload");
        w.put_bytes(e.payload.data(), e.payload.size());
        if (e.ttl_seconds > 0)
        {
            w.put_text("ttl");
            w.put_uint(e.ttl_seconds);
        }
        if (e.policy.present || e.policy.requires_user_approval ||
            !e.policy.max_cost.empty() || !e.policy.allowed_tools.empty())
        {
            w.put_text("policy");
            write_policy_cbor(w, e.policy);
        }
        return std::move(w.buffer());
    }

    std::optional<Envelope> decode_cbor(const std::uint8_t *data, std::size_t len)
    {
        if (!data || len == 0)
            return std::nullopt;
        CborReader r(data, len);
        std::uint64_t n = 0;
        if (!r.read_map_header(n))
            return std::nullopt;

        Envelope e;
        e.protocol.clear();
        e.content_type.clear();
        for (std::uint64_t i = 0; i < n; ++i)
        {
            std::string key;
            if (!r.read_text(key))
                return std::nullopt;
            if (key == "protocol")
            {
                if (!r.read_text(e.protocol))
                    return std::nullopt;
            }
            else if (key == "message_id")
            {
                if (!r.read_text(e.message_id))
                    return std::nullopt;
            }
            else if (key == "reply_to")
            {
                if (!r.read_text(e.reply_to))
                    return std::nullopt;
            }
            else if (key == "capability")
            {
                if (!r.read_text(e.capability))
                    return std::nullopt;
            }
            else if (key == "content_type")
            {
                if (!r.read_text(e.content_type))
                    return std::nullopt;
            }
            else if (key == "payload")
            {
                if (!r.read_bytes(e.payload))
                    return std::nullopt;
            }
            else if (key == "ttl")
            {
                if (!r.read_uint(e.ttl_seconds))
                    return std::nullopt;
            }
            else if (key == "policy")
            {
                if (!read_policy_cbor(r, e.policy))
                    return std::nullopt;
            }
            else
            {
                if (!r.skip_item())
                    return std::nullopt;
            }
        }
        if (e.protocol != std::string(kProtocol))
            return std::nullopt;
        if (e.capability.empty())
            return std::nullopt;
        if (e.content_type.empty())
            e.content_type = std::string(kContentTypeJson);
        return e;
    }

    // ---------------------------------------------------------------------------
    // Wire-format autodetect + unified decode
    // ---------------------------------------------------------------------------

    WireFormat detect_wire_format(const std::uint8_t *data, std::size_t len)
    {
        if (!data || len == 0)
            return WireFormat::Unknown;
        // Skip up to a handful of leading whitespace bytes so a peer that pretty-
        // printed the JSON envelope still autodetects correctly.
        std::size_t i = 0;
        while (i < len && i < 4 &&
               (data[i] == ' ' || data[i] == '\t' || data[i] == '\n' || data[i] == '\r'))
        {
            ++i;
        }
        if (i >= len)
            return WireFormat::Unknown;
        const std::uint8_t b = data[i];
        if (b == '{')
            return WireFormat::Json;
        // CBOR major-type 5 = map. Single-byte arg: 0xA0..0xB7. Followed-arg:
        // 0xB8 (uint8), 0xB9 (uint16), 0xBA (uint32), 0xBB (uint64). 0xBC..0xBF
        // are reserved/indefinite and rejected by the decoder.
        if (b >= 0xA0 && b <= 0xBB)
            return WireFormat::Cbor;
        return WireFormat::Unknown;
    }

    std::optional<Envelope> decode(const std::uint8_t *data, std::size_t len)
    {
        const auto fmt = detect_wire_format(data, len);
        switch (fmt)
        {
        case WireFormat::Json:
            return decode_json(std::string_view(
                reinterpret_cast<const char *>(data), len));
        case WireFormat::Cbor:
            return decode_cbor(data, len);
        case WireFormat::Unknown:
        default:
            return std::nullopt;
        }
    }

    std::optional<Envelope> decode(std::string_view buf)
    {
        return decode(reinterpret_cast<const std::uint8_t *>(buf.data()),
                      buf.size());
    }
} // namespace y_agent_receptacle
