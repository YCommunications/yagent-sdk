// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Plugin IPC codec — CBOR encode/decode for the plugin protocol (v1).
//
// The CBOR subset, framing strategy, and "tolerate unknown keys" policy are
// identical to agent::ipc::ipc_proto.cpp. Helpers (CborWriter / CborReader)
// are intentionally duplicated rather than shared, to keep each codec
// auditable in isolation — the IPC codec is shipping v1, and we'd rather not
// risk a refactor that touches both surfaces at once.
#include "agent/plugin_proto.h"

#include <cstring>
#include <utility>

namespace agent::plugin
{
    namespace
    {
        // ---------------------------------------------------------------------------
        // CBOR writer — major types 0 (uint), 2 (bytes), 3 (text), 4 (array),
        // 5 (map), 7 (bool / null). Mirrors agent::ipc::ipc_proto.cpp.
        // ---------------------------------------------------------------------------

        class CborWriter
        {
        public:
            std::vector<std::uint8_t> &buffer() { return buf_; }

            void put_uint(std::uint64_t v) { put_typed(0, v); }
            void put_bool(bool b) { buf_.push_back(b ? 0xF5 : 0xF4); }
            void put_null() { buf_.push_back(0xF6); }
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

        // ---------------------------------------------------------------------------
        // CBOR reader
        // ---------------------------------------------------------------------------

        class CborReader
        {
        public:
            CborReader(const std::uint8_t *data, std::size_t len)
                : data_(data), len_(len) {}

            bool at_end() const { return pos_ >= len_; }
            std::size_t pos() const { return pos_; }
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
                // Audit C6: write the bounds check as `len > len_ - pos_`. The
                // naive `pos_ + len > len_` form wraps unsigned arithmetic on a
                // wire-supplied 64-bit length and lets a crafted frame pass the
                // guard, then pos_ += len wraps the cursor. read_head leaves
                // pos_ <= len_, so len_ - pos_ never wraps.
                if (major != 3 || len > len_ - pos_)
                    return false;
                out.assign(reinterpret_cast<const char *>(data_ + pos_), len);
                pos_ += len;
                return true;
            }

            // Collection headers charge their declared count against the
            // frame's kMaxFrameItems budget before any caller reserves or
            // decodes elements, so a declared count cannot drive allocation.
            bool read_map_header(std::uint64_t &pair_count)
            {
                std::uint8_t major = 0;
                if (!read_head(major, pair_count))
                    return false;
                return major == 5 && pair_count <= remaining() / 2 && take_items(pair_count);
            }

            bool read_array_header(std::uint64_t &item_count)
            {
                std::uint8_t major = 0;
                if (!read_head(major, item_count))
                    return false;
                return major == 4 && item_count <= remaining() && take_items(item_count);
            }

            // Skip the next CBOR item — used to tolerate unknown map keys.
            // Bounded recursion: a 10 MiB frame can encode ~10M nesting levels at
            // 1 byte each, which would blow the C stack. Cap at 64; real plugin
            // payloads are flat (top-level map of leaf values, occasionally one
            // sub-array of skill descriptors).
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
                    return true; // no signed in this codec
                case 2:
                case 3:
                    // Audit C6: overflow-safe bounds check; see read_text.
                    if (arg > len_ - pos_)
                        return false;
                    pos_ += arg;
                    return true;
                case 4:
                    for (std::uint64_t i = 0; i < arg; ++i)
                    {
                        if (!skip_item(depth + 1))
                            return false;
                    }
                    return true;
                case 5:
                    for (std::uint64_t i = 0; i < arg; ++i)
                    {
                        if (!skip_item(depth + 1))
                            return false; // key
                        if (!skip_item(depth + 1))
                            return false; // value
                    }
                    return true;
                case 7:
                    return true; // simple value
                default:
                    return false;
                }
            }

        private:
            bool take_items(std::uint64_t n)
            {
                if (n > items_left_)
                    return false;
                items_left_ -= n;
                return true;
            }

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
                // Audit C6: overflow-safe bounds check; see read_text.
                if (extra > len_ - pos_)
                    return false;
                arg = 0;
                for (std::size_t i = 0; i < extra; ++i)
                {
                    arg = (arg << 8) | data_[pos_++];
                }
                return true;
            }

            const std::uint8_t *data_;
            std::size_t len_;
            std::size_t pos_ = 0;
            std::uint64_t items_left_ = kMaxFrameItems;
        };

        // ---------------------------------------------------------------------------
        // Sub-structure encoders / decoders
        // ---------------------------------------------------------------------------

        void write_str_pairs(CborWriter &w,
                             const std::vector<std::pair<std::string, std::string>> &kv)
        {
            w.put_map_header(kv.size());
            for (const auto &p : kv)
            {
                w.put_text(p.first);
                w.put_text(p.second);
            }
        }

        bool read_str_pairs(CborReader &r,
                            std::vector<std::pair<std::string, std::string>> &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            out.clear();
            out.reserve(n);
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::pair<std::string, std::string> p;
                if (!r.read_text(p.first))
                    return false;
                if (!r.read_text(p.second))
                    return false;
                out.push_back(std::move(p));
            }
            return true;
        }

        void write_str_array(CborWriter &w, const std::vector<std::string> &v)
        {
            w.put_array_header(v.size());
            for (const auto &s : v)
                w.put_text(s);
        }

        bool read_str_array(CborReader &r, std::vector<std::string> &out)
        {
            std::uint64_t count = 0;
            if (!r.read_array_header(count))
                return false;
            out.clear();
            out.reserve(count);
            for (std::uint64_t j = 0; j < count; ++j)
            {
                std::string s;
                if (!r.read_text(s))
                    return false;
                out.push_back(std::move(s));
            }
            return true;
        }

        // stream/1 attachment array: [{mime, data, name?}]. `name` is omitted
        // when empty.
        void write_attachments(CborWriter &w, const std::vector<Attachment> &v)
        {
            w.put_array_header(v.size());
            for (const auto &a : v)
            {
                w.put_map_header(a.name.empty() ? 2 : 3);
                w.put_text("mime");
                w.put_text(a.mime);
                w.put_text("data");
                w.put_text(a.data);
                if (!a.name.empty())
                {
                    w.put_text("name");
                    w.put_text(a.name);
                }
            }
        }

        bool read_attachments(CborReader &r, std::vector<Attachment> &out)
        {
            std::uint64_t count = 0;
            if (!r.read_array_header(count))
                return false;
            out.clear();
            out.reserve(count);
            for (std::uint64_t j = 0; j < count; ++j)
            {
                std::uint64_t n = 0;
                if (!r.read_map_header(n))
                    return false;
                Attachment a;
                for (std::uint64_t i = 0; i < n; ++i)
                {
                    std::string key;
                    if (!r.read_text(key))
                        return false;
                    if (key == "mime")
                    {
                        if (!r.read_text(a.mime))
                            return false;
                    }
                    else if (key == "data")
                    {
                        if (!r.read_text(a.data))
                            return false;
                    }
                    else if (key == "name")
                    {
                        if (!r.read_text(a.name))
                            return false;
                    }
                    else if (!r.skip_item())
                    {
                        return false;
                    }
                }
                out.push_back(std::move(a));
            }
            return true;
        }

        void write_capabilities(CborWriter &w, const PluginCapabilities &c)
        {
            // `features` is stream/1-era and omitted when empty, so a v1
            // plugin's capabilities map stays the historic three keys.
            w.put_map_header(c.features.empty() ? 3 : 4);
            w.put_text("max_inbound_bytes");
            w.put_uint(c.max_inbound_bytes);
            w.put_text("max_in_flight");
            w.put_uint(c.max_in_flight);
            w.put_text("languages");
            w.put_array_header(c.languages.size());
            for (const auto &lang : c.languages)
                w.put_text(lang);
            if (!c.features.empty())
            {
                w.put_text("features");
                write_str_array(w, c.features);
            }
        }

        bool read_capabilities(CborReader &r, PluginCapabilities &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "max_inbound_bytes")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v))
                        return false;
                    out.max_inbound_bytes = static_cast<std::uint32_t>(v);
                }
                else if (key == "max_in_flight")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v))
                        return false;
                    out.max_in_flight = static_cast<std::uint32_t>(v);
                }
                else if (key == "languages")
                {
                    std::uint64_t count = 0;
                    if (!r.read_array_header(count))
                        return false;
                    out.languages.clear();
                    out.languages.reserve(count);
                    for (std::uint64_t j = 0; j < count; ++j)
                    {
                        std::string s;
                        if (!r.read_text(s))
                            return false;
                        out.languages.push_back(std::move(s));
                    }
                }
                else if (key == "features")
                {
                    if (!read_str_array(r, out.features))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        void write_server_capabilities(CborWriter &w, const ServerCapabilities &c)
        {
            w.put_map_header(c.features.empty() ? 1 : 2);
            w.put_text("max_message_bytes");
            w.put_uint(c.max_message_bytes);
            if (!c.features.empty())
            {
                w.put_text("features");
                write_str_array(w, c.features);
            }
        }

        bool read_server_capabilities(CborReader &r, ServerCapabilities &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "max_message_bytes")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v))
                        return false;
                    out.max_message_bytes = static_cast<std::uint32_t>(v);
                }
                else if (key == "features")
                {
                    if (!read_str_array(r, out.features))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        void write_skill(CborWriter &w, const Skill &s)
        {
            w.put_map_header(7);
            w.put_text("name");
            w.put_text(s.name);
            w.put_text("description");
            w.put_text(s.description);
            w.put_text("pattern");
            w.put_text(s.pattern);
            w.put_text("args_help");
            w.put_text(s.args_help);
            w.put_text("needs_text");
            w.put_bool(s.needs_text);
            w.put_text("needs_session_history");
            w.put_bool(s.needs_session_history);
            w.put_text("capabilities");
            write_str_pairs(w, s.capabilities);
        }

        bool read_skill(CborReader &r, Skill &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "name")
                {
                    if (!r.read_text(out.name))
                        return false;
                }
                else if (key == "description")
                {
                    if (!r.read_text(out.description))
                        return false;
                }
                else if (key == "pattern")
                {
                    if (!r.read_text(out.pattern))
                        return false;
                }
                else if (key == "args_help")
                {
                    if (!r.read_text(out.args_help))
                        return false;
                }
                else if (key == "needs_text")
                {
                    if (!r.read_bool(out.needs_text))
                        return false;
                }
                else if (key == "needs_session_history")
                {
                    if (!r.read_bool(out.needs_session_history))
                        return false;
                }
                else if (key == "capabilities")
                {
                    if (!read_str_pairs(r, out.capabilities))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        void write_skill_array(CborWriter &w, const std::vector<Skill> &skills)
        {
            w.put_array_header(skills.size());
            for (const auto &s : skills)
                write_skill(w, s);
        }

        bool read_skill_array(CborReader &r, std::vector<Skill> &out)
        {
            std::uint64_t count = 0;
            if (!r.read_array_header(count))
                return false;
            out.clear();
            out.reserve(count);
            for (std::uint64_t i = 0; i < count; ++i)
            {
                Skill s;
                if (!read_skill(r, s))
                    return false;
                out.push_back(std::move(s));
            }
            return true;
        }

        void write_session_info(CborWriter &w, const SessionInfo &s)
        {
            w.put_map_header(3);
            w.put_text("session_id");
            w.put_text(s.session_id);
            w.put_text("peer_device_hash");
            w.put_text(s.peer_device_hash);
            w.put_text("bound_skill");
            w.put_text(s.bound_skill);
        }

        bool read_session_info(CborReader &r, SessionInfo &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "peer_device_hash")
                {
                    if (!r.read_text(out.peer_device_hash))
                        return false;
                }
                else if (key == "bound_skill")
                {
                    if (!r.read_text(out.bound_skill))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_stream_sessions(CborReader &r, std::vector<StreamSessionInfo> &out)
        {
            std::uint64_t count = 0;
            if (!r.read_array_header(count))
                return false;
            out.clear();
            out.reserve(count);
            for (std::uint64_t j = 0; j < count; ++j)
            {
                std::uint64_t n = 0;
                if (!r.read_map_header(n))
                    return false;
                StreamSessionInfo s;
                for (std::uint64_t i = 0; i < n; ++i)
                {
                    std::string key;
                    if (!r.read_text(key))
                        return false;
                    bool ok = true;
                    if (key == "session_id")
                        ok = r.read_text(s.session_id);
                    else if (key == "peer_device_hash")
                        ok = r.read_text(s.peer_device_hash);
                    else if (key == "stream_epoch")
                        ok = r.read_uint(s.stream_epoch);
                    else if (key == "next_seq")
                        ok = r.read_uint(s.next_seq);
                    else if (key == "selected")
                        ok = r.read_bool(s.selected);
                    else
                        ok = r.skip_item();
                    if (!ok)
                        return false;
                }
                out.push_back(std::move(s));
            }
            return true;
        }

        bool read_stream_rejected(CborReader &r, std::vector<StreamSessionRejection> &out)
        {
            std::uint64_t count = 0;
            if (!r.read_array_header(count))
                return false;
            out.clear();
            out.reserve(count);
            for (std::uint64_t j = 0; j < count; ++j)
            {
                std::uint64_t n = 0;
                if (!r.read_map_header(n))
                    return false;
                StreamSessionRejection s;
                for (std::uint64_t i = 0; i < n; ++i)
                {
                    std::string key;
                    if (!r.read_text(key))
                        return false;
                    bool ok = true;
                    if (key == "session_id")
                        ok = r.read_text(s.session_id);
                    else if (key == "reason")
                        ok = r.read_text(s.reason);
                    else
                        ok = r.skip_item();
                    if (!ok)
                        return false;
                }
                out.push_back(std::move(s));
            }
            return true;
        }

        // ---------------------------------------------------------------------------
        // Per-kind payload encoders
        // ---------------------------------------------------------------------------

        void write_payload(CborWriter &w, const RegisterRequest &p)
        {
            w.put_map_header(8);
            w.put_text("plugin_id");
            w.put_text(p.plugin_id);
            w.put_text("plugin_token");
            w.put_text(p.plugin_token);
            w.put_text("protocol_v");
            w.put_uint(p.protocol_v);
            w.put_text("sdk_name");
            w.put_text(p.sdk_name);
            w.put_text("sdk_version");
            w.put_text(p.sdk_version);
            w.put_text("capabilities");
            write_capabilities(w, p.capabilities);
            w.put_text("skills");
            write_skill_array(w, p.skills);
            w.put_text("bind_sessions");
            w.put_array_header(p.bind_sessions.size());
            for (const auto &s : p.bind_sessions)
                w.put_text(s);
        }

        void write_payload(CborWriter &w, const UnregisterRequest &p)
        {
            w.put_map_header(1);
            w.put_text("reason");
            w.put_text(p.reason);
        }

        void write_payload(CborWriter &w, const ReplyTextRequest &p)
        {
            // image_b64/image_type are optional on the wire — omitted when empty so a
            // text-only reply encodes to exactly the historic 5-field map (older
            // daemons that never saw the keys keep parsing unchanged). When an image
            // is present both keys are written together.
            const bool has_image = !p.image_b64.empty();
            w.put_map_header(has_image ? 7 : 5);
            w.put_text("message_id");
            w.put_text(p.message_id);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("text");
            w.put_text(p.text);
            w.put_text("expires_at");
            w.put_uint(p.expires_at);
            w.put_text("acknowledged");
            w.put_bool(p.acknowledged);
            if (has_image)
            {
                w.put_text("image_b64");
                w.put_text(p.image_b64);
                w.put_text("image_type");
                w.put_text(p.image_type);
            }
        }

        void write_payload(CborWriter &w, const SendTextRequest &p)
        {
            // suppress_push and image_b64/image_type are all optional on the wire —
            // omitted when unset so existing pre-flag daemons see exactly the 4-field
            // map they're built to parse. New daemons read either shape (read_payload
            // defaults absent fields).
            const bool has_image = !p.image_b64.empty();
            std::uint64_t n = 4;
            if (p.suppress_push)
                ++n;
            if (has_image)
                n += 2;
            // stream/1 keys, likewise omitted when unset.
            if (!p.replace.empty())
                ++n;
            if (!p.attachments.empty())
                ++n;
            if (p.resend)
                ++n;
            if (p.retry)
                ++n;
            w.put_map_header(n);
            w.put_text("message_id");
            w.put_text(p.message_id);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("text");
            w.put_text(p.text);
            w.put_text("expires_at");
            w.put_uint(p.expires_at);
            if (p.suppress_push)
            {
                w.put_text("suppress_push");
                w.put_bool(p.suppress_push);
            }
            if (has_image)
            {
                w.put_text("image_b64");
                w.put_text(p.image_b64);
                w.put_text("image_type");
                w.put_text(p.image_type);
            }
            if (!p.replace.empty())
            {
                w.put_text("replace");
                w.put_text(p.replace);
            }
            if (!p.attachments.empty())
            {
                w.put_text("attachments");
                write_attachments(w, p.attachments);
            }
            if (p.resend)
            {
                w.put_text("resend");
                w.put_bool(true);
            }
            if (p.retry)
            {
                w.put_text("retry");
                w.put_bool(true);
            }
        }

        void write_payload(CborWriter &w, const SendTextAck &p)
        {
            // wire_id/rev are stream/1-only and omitted for v1 acks.
            const bool stream = !p.wire_id.empty();
            w.put_map_header(stream ? 6 : 4);
            w.put_text("message_id");
            w.put_text(p.message_id);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("delivered");
            w.put_bool(p.delivered);
            w.put_text("error");
            w.put_text(p.error);
            if (stream)
            {
                w.put_text("wire_id");
                w.put_text(p.wire_id);
                w.put_text("rev");
                w.put_uint(p.rev);
            }
        }

        void write_payload(CborWriter &w, const PluginEvent &p)
        {
            w.put_map_header(3);
            w.put_text("level");
            w.put_uint(p.level);
            w.put_text("message");
            w.put_text(p.message);
            w.put_text("fields");
            write_str_pairs(w, p.fields);
        }

        void write_payload(CborWriter &w, const SkillUpdateRequest &p)
        {
            w.put_map_header(1);
            w.put_text("skills");
            write_skill_array(w, p.skills);
        }

        void write_payload(CborWriter &w, const RegisterAck &p)
        {
            std::uint64_t n = 4;
            if (!p.stream_sessions.empty())
                ++n;
            if (!p.stream_rejected.empty())
                ++n;
            w.put_map_header(n);
            w.put_text("plugin_id");
            w.put_text(p.plugin_id);
            w.put_text("agent_version");
            w.put_text(p.agent_version);
            w.put_text("server_capabilities");
            write_server_capabilities(w, p.server_capabilities);
            w.put_text("bound_sessions");
            w.put_array_header(p.bound_sessions.size());
            for (const auto &s : p.bound_sessions)
                write_session_info(w, s);
            if (!p.stream_sessions.empty())
            {
                w.put_text("stream_sessions");
                w.put_array_header(p.stream_sessions.size());
                for (const auto &s : p.stream_sessions)
                {
                    w.put_map_header(5);
                    w.put_text("session_id");
                    w.put_text(s.session_id);
                    w.put_text("peer_device_hash");
                    w.put_text(s.peer_device_hash);
                    w.put_text("stream_epoch");
                    w.put_uint(s.stream_epoch);
                    w.put_text("next_seq");
                    w.put_uint(s.next_seq);
                    w.put_text("selected");
                    w.put_bool(s.selected);
                }
            }
            if (!p.stream_rejected.empty())
            {
                w.put_text("stream_rejected");
                w.put_array_header(p.stream_rejected.size());
                for (const auto &s : p.stream_rejected)
                {
                    w.put_map_header(2);
                    w.put_text("session_id");
                    w.put_text(s.session_id);
                    w.put_text("reason");
                    w.put_text(s.reason);
                }
            }
        }

        void write_payload(CborWriter &w, const ReplyAck &p)
        {
            w.put_map_header(2);
            w.put_text("message_id");
            w.put_text(p.message_id);
            w.put_text("session_id");
            w.put_text(p.session_id);
        }

        void write_payload(CborWriter &w, const DeliverEvent &p)
        {
            // The stream/1 block rides only on stream deliveries (epoch != 0);
            // a v1 Deliver stays the historic nine keys.
            const bool stream = p.stream_epoch != 0;
            std::uint64_t n = 9;
            if (stream)
            {
                n += 4; // stream_epoch, seq, sent_at, late
                if (!p.reply_to.empty())
                    ++n;
                if (!p.attachments.empty())
                    ++n;
            }
            w.put_map_header(n);
            w.put_text("message_id");
            w.put_text(p.message_id);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("peer_device_hash");
            w.put_text(p.peer_device_hash);
            w.put_text("text");
            w.put_text(p.text);
            w.put_text("is_command");
            w.put_bool(p.is_command);
            w.put_text("command_name");
            w.put_text(p.command_name);
            w.put_text("command_args");
            w.put_text(p.command_args);
            w.put_text("received_at");
            w.put_uint(p.received_at);
            w.put_text("expires_at");
            w.put_uint(p.expires_at);
            if (stream)
            {
                w.put_text("stream_epoch");
                w.put_uint(p.stream_epoch);
                w.put_text("seq");
                w.put_uint(p.seq);
                w.put_text("sent_at");
                w.put_uint(p.sent_at);
                w.put_text("late");
                w.put_bool(p.late);
                if (!p.reply_to.empty())
                {
                    w.put_text("reply_to");
                    w.put_text(p.reply_to);
                }
                if (!p.attachments.empty())
                {
                    w.put_text("attachments");
                    write_attachments(w, p.attachments);
                }
            }
        }

        void write_payload(CborWriter &w, const DeliverCancelEvent &p)
        {
            w.put_map_header(3);
            w.put_text("message_id");
            w.put_text(p.message_id);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("reason");
            w.put_text(p.reason);
        }

        void write_payload(CborWriter &w, const BindNoticeEvent &p)
        {
            w.put_map_header(4);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("peer_device_hash");
            w.put_text(p.peer_device_hash);
            w.put_text("bound_skill");
            w.put_text(p.bound_skill);
            w.put_text("cause");
            w.put_text(p.cause);
        }

        void write_payload(CborWriter &w, const UnbindNoticeEvent &p)
        {
            w.put_map_header(4);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("peer_device_hash");
            w.put_text(p.peer_device_hash);
            w.put_text("bound_skill");
            w.put_text(p.bound_skill);
            w.put_text("cause");
            w.put_text(p.cause);
        }

        void write_payload(CborWriter &w, const DeliveryNoticeEvent &p)
        {
            w.put_map_header(2);
            w.put_text("session_id");
            w.put_text(p.session_id);
            w.put_text("message_id");
            w.put_text(p.message_id);
        }

        void write_payload(CborWriter &w, const ErrorResponse &p)
        {
            w.put_map_header(2);
            w.put_text("code");
            w.put_uint(p.code);
            w.put_text("message");
            w.put_text(p.message);
        }

        // ---------------------------------------------------------------------------
        // Per-kind payload decoders
        // ---------------------------------------------------------------------------

        bool read_payload(CborReader &r, RegisterRequest &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "plugin_id")
                {
                    if (!r.read_text(out.plugin_id))
                        return false;
                }
                else if (key == "plugin_token")
                {
                    if (!r.read_text(out.plugin_token))
                        return false;
                }
                else if (key == "protocol_v")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v) || v > 0xFF)
                        return false;
                    out.protocol_v = static_cast<std::uint8_t>(v);
                }
                else if (key == "sdk_name")
                {
                    if (!r.read_text(out.sdk_name))
                        return false;
                }
                else if (key == "sdk_version")
                {
                    if (!r.read_text(out.sdk_version))
                        return false;
                }
                else if (key == "capabilities")
                {
                    if (!read_capabilities(r, out.capabilities))
                        return false;
                }
                else if (key == "skills")
                {
                    if (!read_skill_array(r, out.skills))
                        return false;
                }
                else if (key == "bind_sessions")
                {
                    std::uint64_t count = 0;
                    if (!r.read_array_header(count))
                        return false;
                    out.bind_sessions.clear();
                    out.bind_sessions.reserve(count);
                    for (std::uint64_t j = 0; j < count; ++j)
                    {
                        std::string s;
                        if (!r.read_text(s))
                            return false;
                        out.bind_sessions.push_back(std::move(s));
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

        bool read_payload(CborReader &r, UnregisterRequest &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "reason")
                {
                    if (!r.read_text(out.reason))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, ReplyTextRequest &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "text")
                {
                    if (!r.read_text(out.text))
                        return false;
                }
                else if (key == "expires_at")
                {
                    if (!r.read_uint(out.expires_at))
                        return false;
                }
                else if (key == "acknowledged")
                {
                    if (!r.read_bool(out.acknowledged))
                        return false;
                }
                else if (key == "image_b64")
                {
                    if (!r.read_text(out.image_b64))
                        return false;
                }
                else if (key == "image_type")
                {
                    if (!r.read_text(out.image_type))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, SendTextRequest &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            // suppress_push is optional on the wire (see write_payload). Default to
            // false so an old plugin that doesn't know about the flag keeps getting
            // pushes for everything, exactly as it did before.
            out.suppress_push = false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "text")
                {
                    if (!r.read_text(out.text))
                        return false;
                }
                else if (key == "expires_at")
                {
                    if (!r.read_uint(out.expires_at))
                        return false;
                }
                else if (key == "suppress_push")
                {
                    if (!r.read_bool(out.suppress_push))
                        return false;
                }
                else if (key == "image_b64")
                {
                    if (!r.read_text(out.image_b64))
                        return false;
                }
                else if (key == "image_type")
                {
                    if (!r.read_text(out.image_type))
                        return false;
                }
                else if (key == "replace")
                {
                    if (!r.read_text(out.replace))
                        return false;
                }
                else if (key == "attachments")
                {
                    if (!read_attachments(r, out.attachments))
                        return false;
                }
                else if (key == "resend")
                {
                    if (!r.read_bool(out.resend))
                        return false;
                }
                else if (key == "retry")
                {
                    if (!r.read_bool(out.retry))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, SendTextAck &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "delivered")
                {
                    if (!r.read_bool(out.delivered))
                        return false;
                }
                else if (key == "error")
                {
                    if (!r.read_text(out.error))
                        return false;
                }
                else if (key == "wire_id")
                {
                    if (!r.read_text(out.wire_id))
                        return false;
                }
                else if (key == "rev")
                {
                    if (!r.read_uint(out.rev))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, PluginEvent &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "level")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v) || v > 0xFF)
                        return false;
                    out.level = static_cast<std::uint8_t>(v);
                }
                else if (key == "message")
                {
                    if (!r.read_text(out.message))
                        return false;
                }
                else if (key == "fields")
                {
                    if (!read_str_pairs(r, out.fields))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, SkillUpdateRequest &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "skills")
                {
                    if (!read_skill_array(r, out.skills))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, RegisterAck &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "plugin_id")
                {
                    if (!r.read_text(out.plugin_id))
                        return false;
                }
                else if (key == "agent_version")
                {
                    if (!r.read_text(out.agent_version))
                        return false;
                }
                else if (key == "server_capabilities")
                {
                    if (!read_server_capabilities(r, out.server_capabilities))
                        return false;
                }
                else if (key == "bound_sessions")
                {
                    std::uint64_t count = 0;
                    if (!r.read_array_header(count))
                        return false;
                    out.bound_sessions.clear();
                    out.bound_sessions.reserve(count);
                    for (std::uint64_t j = 0; j < count; ++j)
                    {
                        SessionInfo si;
                        if (!read_session_info(r, si))
                            return false;
                        out.bound_sessions.push_back(std::move(si));
                    }
                }
                else if (key == "stream_sessions")
                {
                    if (!read_stream_sessions(r, out.stream_sessions))
                        return false;
                }
                else if (key == "stream_rejected")
                {
                    if (!read_stream_rejected(r, out.stream_rejected))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, ReplyAck &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, DeliverEvent &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "peer_device_hash")
                {
                    if (!r.read_text(out.peer_device_hash))
                        return false;
                }
                else if (key == "text")
                {
                    if (!r.read_text(out.text))
                        return false;
                }
                else if (key == "is_command")
                {
                    if (!r.read_bool(out.is_command))
                        return false;
                }
                else if (key == "command_name")
                {
                    if (!r.read_text(out.command_name))
                        return false;
                }
                else if (key == "command_args")
                {
                    if (!r.read_text(out.command_args))
                        return false;
                }
                else if (key == "received_at")
                {
                    if (!r.read_uint(out.received_at))
                        return false;
                }
                else if (key == "expires_at")
                {
                    if (!r.read_uint(out.expires_at))
                        return false;
                }
                else if (key == "stream_epoch")
                {
                    if (!r.read_uint(out.stream_epoch))
                        return false;
                }
                else if (key == "seq")
                {
                    if (!r.read_uint(out.seq))
                        return false;
                }
                else if (key == "sent_at")
                {
                    if (!r.read_uint(out.sent_at))
                        return false;
                }
                else if (key == "reply_to")
                {
                    if (!r.read_text(out.reply_to))
                        return false;
                }
                else if (key == "late")
                {
                    if (!r.read_bool(out.late))
                        return false;
                }
                else if (key == "attachments")
                {
                    if (!read_attachments(r, out.attachments))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, DeliverCancelEvent &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "reason")
                {
                    if (!r.read_text(out.reason))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, BindNoticeEvent &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "peer_device_hash")
                {
                    if (!r.read_text(out.peer_device_hash))
                        return false;
                }
                else if (key == "bound_skill")
                {
                    if (!r.read_text(out.bound_skill))
                        return false;
                }
                else if (key == "cause")
                {
                    if (!r.read_text(out.cause))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, UnbindNoticeEvent &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "peer_device_hash")
                {
                    if (!r.read_text(out.peer_device_hash))
                        return false;
                }
                else if (key == "bound_skill")
                {
                    if (!r.read_text(out.bound_skill))
                        return false;
                }
                else if (key == "cause")
                {
                    if (!r.read_text(out.cause))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, DeliveryNoticeEvent &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "session_id")
                {
                    if (!r.read_text(out.session_id))
                        return false;
                }
                else if (key == "message_id")
                {
                    if (!r.read_text(out.message_id))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        bool read_payload(CborReader &r, ErrorResponse &out)
        {
            std::uint64_t n = 0;
            if (!r.read_map_header(n))
                return false;
            for (std::uint64_t i = 0; i < n; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "code")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v))
                        return false;
                    out.code = static_cast<std::uint32_t>(v);
                }
                else if (key == "message")
                {
                    if (!r.read_text(out.message))
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return true;
        }

        // ---------------------------------------------------------------------------
        // Envelope
        // ---------------------------------------------------------------------------

        struct Envelope
        {
            std::uint8_t version = 0;
            std::uint8_t kind = 0;
            std::uint64_t correlation_id = 0;
            std::size_t payload_offset = 0; // first byte of "p" value, or 0 if absent
        };

        bool read_envelope(CborReader &r, Envelope &env, bool &has_payload)
        {
            std::uint64_t pair_count = 0;
            if (!r.read_map_header(pair_count))
                return false;
            has_payload = false;
            bool seen_v = false, seen_k = false, seen_id = false;
            for (std::uint64_t i = 0; i < pair_count; ++i)
            {
                std::string key;
                if (!r.read_text(key))
                    return false;
                if (key == "v")
                {
                    std::uint64_t v = 0;
                    if (!r.read_uint(v) || v > 0xFF)
                        return false;
                    env.version = static_cast<std::uint8_t>(v);
                    seen_v = true;
                }
                else if (key == "k")
                {
                    std::uint64_t k = 0;
                    if (!r.read_uint(k) || k > 0xFF)
                        return false;
                    env.kind = static_cast<std::uint8_t>(k);
                    seen_k = true;
                }
                else if (key == "id")
                {
                    if (!r.read_uint(env.correlation_id))
                        return false;
                    seen_id = true;
                }
                else if (key == "p")
                {
                    env.payload_offset = r.pos();
                    has_payload = true;
                    if (!r.skip_item())
                        return false;
                }
                else
                {
                    if (!r.skip_item())
                        return false;
                }
            }
            return seen_v && seen_k && seen_id;
        }

        void write_envelope_header(CborWriter &w, std::uint8_t version,
                                   std::uint8_t kind, std::uint64_t correlation_id,
                                   bool has_payload)
        {
            w.put_map_header(has_payload ? 4 : 3);
            w.put_text("v");
            w.put_uint(version);
            w.put_text("k");
            w.put_uint(kind);
            w.put_text("id");
            w.put_uint(correlation_id);
            if (has_payload)
            {
                w.put_text("p");
            }
        }

        bool has_payload(const Frame &f)
        {
            // The three payload-less kinds collapse to a 3-key envelope.
            return !std::holds_alternative<std::monostate>(f.payload) &&
                   !std::holds_alternative<HeartbeatRequest>(f.payload) &&
                   !std::holds_alternative<UnregisterAck>(f.payload) &&
                   !std::holds_alternative<HeartbeatAck>(f.payload);
        }

        // Audit H19: refuse to emit a frame larger than the wire length field can
        // represent. The 10 MiB upstream cap means we should never see one in
        // practice, but a future writer that skips the cap check would silently
        // truncate the header here and desync the framing.
        bool prepend_length_prefix(std::vector<std::uint8_t> &v)
        {
            if (v.size() > 0xFFFFFFFFu)
                return false;
            const std::uint32_t n = static_cast<std::uint32_t>(v.size());
            std::uint8_t hdr[4] = {
                static_cast<std::uint8_t>((n >> 24) & 0xFF),
                static_cast<std::uint8_t>((n >> 16) & 0xFF),
                static_cast<std::uint8_t>((n >> 8) & 0xFF),
                static_cast<std::uint8_t>(n & 0xFF),
            };
            v.insert(v.begin(), hdr, hdr + 4);
            return true;
        }

    } // namespace

    // ---------------------------------------------------------------------------
    // Public API
    // ---------------------------------------------------------------------------

    std::vector<std::uint8_t> encode(const Frame &f)
    {
        CborWriter w;
        const bool with_payload = has_payload(f);
        write_envelope_header(w, f.version, static_cast<std::uint8_t>(f.kind),
                              f.correlation_id, with_payload);
        if (with_payload)
        {
            if (auto *p = std::get_if<RegisterRequest>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<UnregisterRequest>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<ReplyTextRequest>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<PluginEvent>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<SkillUpdateRequest>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<SendTextRequest>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<RegisterAck>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<ReplyAck>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<SendTextAck>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<DeliverEvent>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<DeliverCancelEvent>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<BindNoticeEvent>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<UnbindNoticeEvent>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<DeliveryNoticeEvent>(&f.payload))
                write_payload(w, *p);
            else if (auto *p = std::get_if<ErrorResponse>(&f.payload))
                write_payload(w, *p);
        }
        return std::move(w.buffer());
    }

    std::vector<std::uint8_t> encode_framed(const Frame &f)
    {
        auto v = encode(f);
        // Audit H19: if the encoded body somehow exceeds UINT32_MAX, return
        // an empty buffer so the caller treats it as a 0-length frame and
        // refuses to ship a truncated header.
        if (!prepend_length_prefix(v))
            return {};
        return v;
    }

    std::optional<Frame> decode(const std::uint8_t *data, std::size_t len)
    {
        if (len > kMaxMediaFrameBytes)
            return std::nullopt;

        CborReader r(data, len);
        Envelope env{};
        bool with_payload = false;
        if (!read_envelope(r, env, with_payload))
            return std::nullopt;
        if (env.version != kProtocolVersion)
            return std::nullopt;

        Frame f;
        f.version = env.version;
        f.correlation_id = env.correlation_id;

        // Helper to read a payload by constructing a fresh sub-reader at the
        // recorded offset. Keeps the dispatch readable below.
        auto sub = [&](auto &target) -> bool
        {
            if (!with_payload)
                return true; // absent payload → default-constructed
            CborReader pr(data + env.payload_offset, len - env.payload_offset);
            return read_payload(pr, target);
        };

        switch (env.kind)
        {
        case static_cast<std::uint8_t>(Kind::Register):
        {
            f.kind = Kind::Register;
            RegisterRequest p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::Unregister):
        {
            f.kind = Kind::Unregister;
            UnregisterRequest p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::Heartbeat):
            f.kind = Kind::Heartbeat;
            f.payload = HeartbeatRequest{};
            return f;
        case static_cast<std::uint8_t>(Kind::ReplyText):
        {
            f.kind = Kind::ReplyText;
            ReplyTextRequest p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::Event):
        {
            f.kind = Kind::Event;
            PluginEvent p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::SkillUpdate):
        {
            f.kind = Kind::SkillUpdate;
            SkillUpdateRequest p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::SendText):
        {
            f.kind = Kind::SendText;
            SendTextRequest p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::RegisterAck):
        {
            f.kind = Kind::RegisterAck;
            RegisterAck p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::UnregisterAck):
            f.kind = Kind::UnregisterAck;
            f.payload = UnregisterAck{};
            return f;
        case static_cast<std::uint8_t>(Kind::HeartbeatAck):
            f.kind = Kind::HeartbeatAck;
            f.payload = HeartbeatAck{};
            return f;
        case static_cast<std::uint8_t>(Kind::ReplyAck):
        {
            f.kind = Kind::ReplyAck;
            ReplyAck p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::SendTextAck):
        {
            f.kind = Kind::SendTextAck;
            SendTextAck p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::Deliver):
        {
            f.kind = Kind::Deliver;
            DeliverEvent p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::DeliverCancel):
        {
            f.kind = Kind::DeliverCancel;
            DeliverCancelEvent p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::BindNotice):
        {
            f.kind = Kind::BindNotice;
            BindNoticeEvent p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::UnbindNotice):
        {
            f.kind = Kind::UnbindNotice;
            UnbindNoticeEvent p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::DeliveryNotice):
        {
            f.kind = Kind::DeliveryNotice;
            DeliveryNoticeEvent p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        case static_cast<std::uint8_t>(Kind::Error):
        {
            f.kind = Kind::Error;
            ErrorResponse p;
            if (!sub(p))
                return std::nullopt;
            f.payload = std::move(p);
            return f;
        }
        default:
            // A kind this build does not know: a newer peer's, or one of the
            // reserved ranges. The frame itself is well formed, so it goes up
            // with an empty payload — the receiver must ignore it
            // (PLUGIN_PROTOCOL.md §7), and only the receiver can. 0x00 is the
            // reserved value that never appears on the wire.
            if (env.kind == 0)
                return std::nullopt;
            f.kind = static_cast<Kind>(env.kind);
            f.payload = std::monostate{};
            return f;
        }
    }
} // namespace agent::plugin
