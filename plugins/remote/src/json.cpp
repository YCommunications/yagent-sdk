// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Minimal JSON — see json.h.
#include "json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace yrun::json
{
    namespace
    {
        const std::string kEmpty;

        class Parser
        {
        public:
            explicit Parser(std::string_view s) : s_(s) {}

            std::optional<Value> run(std::string *err)
            {
                skip_ws();
                auto v = value(0);
                if (v)
                {
                    skip_ws();
                    if (pos_ != s_.size())
                        fail("trailing characters");
                }
                if (!error_.empty())
                {
                    if (err)
                        *err = error_ + " at offset " + std::to_string(pos_);
                    return std::nullopt;
                }
                return v;
            }

        private:
            static constexpr int kMaxDepth = 64;

            void fail(const char *what)
            {
                if (error_.empty())
                    error_ = what;
            }

            void skip_ws()
            {
                while (pos_ < s_.size() &&
                       (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\n' || s_[pos_] == '\r'))
                    ++pos_;
            }

            bool literal(std::string_view word)
            {
                if (s_.substr(pos_, word.size()) != word)
                    return false;
                pos_ += word.size();
                return true;
            }

            std::optional<Value> value(int depth)
            {
                if (depth > kMaxDepth)
                {
                    fail("nesting too deep");
                    return std::nullopt;
                }
                if (pos_ >= s_.size())
                {
                    fail("unexpected end");
                    return std::nullopt;
                }
                const char c = s_[pos_];
                if (c == '{')
                    return object(depth);
                if (c == '[')
                    return array(depth);
                if (c == '"')
                {
                    auto str = string();
                    if (!str)
                        return std::nullopt;
                    return Value(std::move(*str));
                }
                if (literal("true"))
                    return Value(true);
                if (literal("false"))
                    return Value(false);
                if (literal("null"))
                    return Value(nullptr);
                if (c == '-' || (c >= '0' && c <= '9'))
                    return number();
                fail("unexpected character");
                return std::nullopt;
            }

            std::optional<Value> number()
            {
                const std::size_t start = pos_;
                if (s_[pos_] == '-')
                    ++pos_;
                auto digits = [&]
                {
                    const std::size_t d0 = pos_;
                    while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9')
                        ++pos_;
                    return pos_ > d0;
                };
                if (!digits())
                {
                    fail("bad number");
                    return std::nullopt;
                }
                if (pos_ < s_.size() && s_[pos_] == '.')
                {
                    ++pos_;
                    if (!digits())
                    {
                        fail("bad fraction");
                        return std::nullopt;
                    }
                }
                if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E'))
                {
                    ++pos_;
                    if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-'))
                        ++pos_;
                    if (!digits())
                    {
                        fail("bad exponent");
                        return std::nullopt;
                    }
                }
                const std::string text(s_.substr(start, pos_ - start));
                return Value(std::strtod(text.c_str(), nullptr));
            }

            static void append_utf8(std::string &out, std::uint32_t cp)
            {
                if (cp < 0x80)
                    out.push_back(static_cast<char>(cp));
                else if (cp < 0x800)
                {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                else if (cp < 0x10000)
                {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                else
                {
                    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
            }

            bool hex4(std::uint32_t &out)
            {
                if (pos_ + 4 > s_.size())
                    return false;
                out = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char h = s_[pos_++];
                    out <<= 4;
                    if (h >= '0' && h <= '9')
                        out |= static_cast<std::uint32_t>(h - '0');
                    else if (h >= 'a' && h <= 'f')
                        out |= static_cast<std::uint32_t>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F')
                        out |= static_cast<std::uint32_t>(h - 'A' + 10);
                    else
                        return false;
                }
                return true;
            }

            std::optional<std::string> string()
            {
                ++pos_; // opening quote
                std::string out;
                while (pos_ < s_.size())
                {
                    const char c = s_[pos_++];
                    if (c == '"')
                        return out;
                    if (static_cast<unsigned char>(c) < 0x20)
                    {
                        fail("control character in string");
                        return std::nullopt;
                    }
                    if (c != '\\')
                    {
                        out.push_back(c);
                        continue;
                    }
                    if (pos_ >= s_.size())
                        break;
                    const char e = s_[pos_++];
                    switch (e)
                    {
                    case '"':
                        out.push_back('"');
                        break;
                    case '\\':
                        out.push_back('\\');
                        break;
                    case '/':
                        out.push_back('/');
                        break;
                    case 'b':
                        out.push_back('\b');
                        break;
                    case 'f':
                        out.push_back('\f');
                        break;
                    case 'n':
                        out.push_back('\n');
                        break;
                    case 'r':
                        out.push_back('\r');
                        break;
                    case 't':
                        out.push_back('\t');
                        break;
                    case 'u':
                    {
                        std::uint32_t cp = 0;
                        if (!hex4(cp))
                        {
                            fail("bad \\u escape");
                            return std::nullopt;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF)
                        {
                            std::uint32_t lo = 0;
                            if (pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u')
                            {
                                pos_ += 2;
                                if (!hex4(lo) || lo < 0xDC00 || lo > 0xDFFF)
                                {
                                    fail("bad surrogate pair");
                                    return std::nullopt;
                                }
                                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            }
                            else
                            {
                                fail("lone surrogate");
                                return std::nullopt;
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        fail("bad escape");
                        return std::nullopt;
                    }
                }
                fail("unterminated string");
                return std::nullopt;
            }

            std::optional<Value> array(int depth)
            {
                ++pos_;
                Value out = Value::array();
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == ']')
                {
                    ++pos_;
                    return out;
                }
                while (true)
                {
                    skip_ws();
                    auto v = value(depth + 1);
                    if (!v)
                        return std::nullopt;
                    out.push_back(std::move(*v));
                    skip_ws();
                    if (pos_ < s_.size() && s_[pos_] == ',')
                    {
                        ++pos_;
                        continue;
                    }
                    if (pos_ < s_.size() && s_[pos_] == ']')
                    {
                        ++pos_;
                        return out;
                    }
                    fail("expected , or ]");
                    return std::nullopt;
                }
            }

            std::optional<Value> object(int depth)
            {
                ++pos_;
                Value out = Value::object();
                skip_ws();
                if (pos_ < s_.size() && s_[pos_] == '}')
                {
                    ++pos_;
                    return out;
                }
                while (true)
                {
                    skip_ws();
                    if (pos_ >= s_.size() || s_[pos_] != '"')
                    {
                        fail("expected key");
                        return std::nullopt;
                    }
                    auto key = string();
                    if (!key)
                        return std::nullopt;
                    skip_ws();
                    if (pos_ >= s_.size() || s_[pos_] != ':')
                    {
                        fail("expected :");
                        return std::nullopt;
                    }
                    ++pos_;
                    skip_ws();
                    auto v = value(depth + 1);
                    if (!v)
                        return std::nullopt;
                    out.set(*key, std::move(*v));
                    skip_ws();
                    if (pos_ < s_.size() && s_[pos_] == ',')
                    {
                        ++pos_;
                        continue;
                    }
                    if (pos_ < s_.size() && s_[pos_] == '}')
                    {
                        ++pos_;
                        return out;
                    }
                    fail("expected , or }");
                    return std::nullopt;
                }
            }

            std::string_view s_;
            std::size_t pos_ = 0;
            std::string error_;
        };
    } // namespace

    const std::string &Value::as_string() const
    {
        return is_string() ? str_ : kEmpty;
    }

    void Value::push_back(Value v)
    {
        if (type_ == Type::Null)
            type_ = Type::Array;
        arr_.push_back(std::move(v));
    }

    void Value::set(const std::string &key, Value v)
    {
        if (type_ == Type::Null)
            type_ = Type::Object;
        for (auto &[k, existing] : obj_)
        {
            if (k == key)
            {
                existing = std::move(v);
                return;
            }
        }
        obj_.emplace_back(key, std::move(v));
    }

    const Value *Value::find(std::string_view key) const
    {
        if (!is_object())
            return nullptr;
        for (const auto &[k, v] : obj_)
        {
            if (k == key)
                return &v;
        }
        return nullptr;
    }

    std::string Value::get_string(std::string_view key, const std::string &fallback) const
    {
        const Value *v = find(key);
        return (v && v->is_string()) ? v->str_ : fallback;
    }

    long long Value::get_int(std::string_view key, long long fallback) const
    {
        const Value *v = find(key);
        return (v && v->is_number()) ? to_int(v->num_, fallback) : fallback;
    }

    long long Value::to_int(double v, long long fallback)
    {
        if (std::isnan(v))
            return fallback;
        constexpr double kTwo63 = 9223372036854775808.0; // 2^63, exact
        if (v >= kTwo63)
            return std::numeric_limits<long long>::max();
        if (v <= -kTwo63)
            return std::numeric_limits<long long>::min();
        return static_cast<long long>(v);
    }

    bool Value::get_bool(std::string_view key, bool fallback) const
    {
        const Value *v = find(key);
        return (v && v->is_bool()) ? v->bool_ : fallback;
    }

    std::string quote(std::string_view s)
    {
        std::string out;
        out.reserve(s.size() + 2);
        out.push_back('"');
        for (const char c : s)
        {
            switch (c)
            {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    out += buf;
                }
                else
                {
                    out.push_back(c);
                }
            }
        }
        out.push_back('"');
        return out;
    }

    void Value::dump_to(std::string &out) const
    {
        switch (type_)
        {
        case Type::Null:
            out += "null";
            return;
        case Type::Bool:
            out += bool_ ? "true" : "false";
            return;
        case Type::Number:
        {
            if (std::isfinite(num_) && num_ == std::floor(num_) && std::fabs(num_) < 9.0e15)
            {
                out += std::to_string(static_cast<long long>(num_));
            }
            else
            {
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.17g", std::isfinite(num_) ? num_ : 0.0);
                out += buf;
            }
            return;
        }
        case Type::String:
            out += quote(str_);
            return;
        case Type::Array:
        {
            out.push_back('[');
            bool first = true;
            for (const auto &v : arr_)
            {
                if (!first)
                    out.push_back(',');
                first = false;
                v.dump_to(out);
            }
            out.push_back(']');
            return;
        }
        case Type::Object:
        {
            out.push_back('{');
            bool first = true;
            for (const auto &[k, v] : obj_)
            {
                if (!first)
                    out.push_back(',');
                first = false;
                out += quote(k);
                out.push_back(':');
                v.dump_to(out);
            }
            out.push_back('}');
            return;
        }
        }
    }

    std::string Value::dump() const
    {
        std::string out;
        dump_to(out);
        return out;
    }

    std::optional<Value> Value::parse(std::string_view text, std::string *err)
    {
        return Parser(text).run(err);
    }

} // namespace yrun::json
