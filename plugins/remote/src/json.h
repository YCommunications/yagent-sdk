// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Minimal JSON value for y-run: profiles, the ask/1 socket protocol, card and
// status attachments, and `yagent ask` results.
//
// Deliberately tiny and dependency-free so y-run builds from the SDK archive
// with nothing but a C++20 compiler. Objects keep insertion order, which keeps
// what y-run prints and sends stable and readable. Numbers are doubles, with
// integral values printed without a fraction.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace yrun::json
{
    class Value
    {
    public:
        enum class Type
        {
            Null,
            Bool,
            Number,
            String,
            Array,
            Object
        };

        Value() = default;
        Value(std::nullptr_t) {}
        Value(bool b) : type_(Type::Bool), bool_(b) {}
        Value(int n) : type_(Type::Number), num_(n) {}
        Value(long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
        Value(long long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
        Value(unsigned n) : type_(Type::Number), num_(n) {}
        Value(unsigned long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
        Value(unsigned long long n) : type_(Type::Number), num_(static_cast<double>(n)) {}
        Value(double n) : type_(Type::Number), num_(n) {}
        Value(const char *s) : type_(Type::String), str_(s) {}
        Value(std::string s) : type_(Type::String), str_(std::move(s)) {}

        static Value array()
        {
            Value v;
            v.type_ = Type::Array;
            return v;
        }
        static Value object()
        {
            Value v;
            v.type_ = Type::Object;
            return v;
        }

        Type type() const { return type_; }
        bool is_null() const { return type_ == Type::Null; }
        bool is_bool() const { return type_ == Type::Bool; }
        bool is_number() const { return type_ == Type::Number; }
        bool is_string() const { return type_ == Type::String; }
        bool is_array() const { return type_ == Type::Array; }
        bool is_object() const { return type_ == Type::Object; }

        bool as_bool(bool fallback = false) const { return is_bool() ? bool_ : fallback; }
        double as_number(double fallback = 0) const { return is_number() ? num_ : fallback; }
        long long as_int(long long fallback = 0) const
        {
            return is_number() ? to_int(num_, fallback) : fallback;
        }
        // Truncated toward zero and clamped to long long; NaN → fallback
        // (a bare cast of 1e999 or NaN is undefined behaviour).
        static long long to_int(double v, long long fallback);
        const std::string &as_string() const;

        // Arrays.
        const std::vector<Value> &items() const { return arr_; }
        void push_back(Value v);

        // Objects. `set` replaces an existing key in place.
        const std::vector<std::pair<std::string, Value>> &members() const { return obj_; }
        void set(const std::string &key, Value v);
        const Value *find(std::string_view key) const;
        bool contains(std::string_view key) const { return find(key) != nullptr; }

        // Convenience lookups with defaults (wrong type → default).
        std::string get_string(std::string_view key, const std::string &fallback = {}) const;
        long long get_int(std::string_view key, long long fallback = 0) const;
        bool get_bool(std::string_view key, bool fallback = false) const;

        std::string dump() const;

        // Strict RFC 8259 parse of one value (surrounding whitespace allowed).
        static std::optional<Value> parse(std::string_view text, std::string *err = nullptr);

    private:
        void dump_to(std::string &out) const;

        Type type_ = Type::Null;
        bool bool_ = false;
        double num_ = 0;
        std::string str_;
        std::vector<Value> arr_;
        std::vector<std::pair<std::string, Value>> obj_;
    };

    // JSON string literal for `s`, quotes included.
    std::string quote(std::string_view s);

} // namespace yrun::json
