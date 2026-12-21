// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// UTF-8 helpers — see include/y_llm_bridge/utf8.h.
#include "y_llm_bridge/utf8.h"

namespace y_llm_bridge
{
    namespace
    {
        constexpr std::string_view kReplacement = "\xEF\xBF\xBD"; // U+FFFD

        bool is_continuation(unsigned char c) { return (c & 0xC0) == 0x80; }

        // Length of the well-formed sequence starting at text[i], or 0. Same
        // rules as nlohmann's validator (RFC 3629 table 3-7): no overlongs,
        // no surrogates, nothing above U+10FFFF. On failure `*consumed` is the
        // maximal ill-formed subpart to replace with one U+FFFD.
        std::size_t sequence_length(std::string_view text, std::size_t i,
                                    std::size_t *consumed)
        {
            const auto lead = static_cast<unsigned char>(text[i]);
            std::size_t len = 0;
            unsigned char lo = 0x80, hi = 0xBF; // valid range of the 2nd byte
            if (lead < 0x80)
            {
                len = 1;
            }
            else if (lead >= 0xC2 && lead <= 0xDF)
            {
                len = 2;
            }
            else if (lead >= 0xE0 && lead <= 0xEF)
            {
                len = 3;
                if (lead == 0xE0)
                    lo = 0xA0; // overlong
                else if (lead == 0xED)
                    hi = 0x9F; // UTF-16 surrogates
            }
            else if (lead >= 0xF0 && lead <= 0xF4)
            {
                len = 4;
                if (lead == 0xF0)
                    lo = 0x90; // overlong
                else if (lead == 0xF4)
                    hi = 0x8F; // above U+10FFFF
            }
            *consumed = 1;
            if (len == 0)
                return 0;
            for (std::size_t k = 1; k < len; ++k)
            {
                if (i + k >= text.size())
                    return 0;
                const auto c = static_cast<unsigned char>(text[i + k]);
                if (k == 1 ? (c < lo || c > hi) : !is_continuation(c))
                    return 0;
                *consumed = k + 1;
            }
            return len;
        }
    } // namespace

    std::string utf8_sanitize(std::string_view text)
    {
        std::string out;
        out.reserve(text.size());
        std::size_t i = 0;
        while (i < text.size())
        {
            std::size_t consumed = 1;
            const std::size_t len = sequence_length(text, i, &consumed);
            if (len > 0)
            {
                out.append(text.substr(i, len));
                i += len;
            }
            else
            {
                out.append(kReplacement);
                i += consumed;
            }
        }
        return out;
    }

    std::string utf8_prefix(std::string_view text, std::size_t max_bytes)
    {
        if (text.size() <= max_bytes)
            return std::string(text);
        std::size_t cut = max_bytes;
        // Back up to the first byte of the sequence the budget splits, so the
        // prefix ends on the boundary before it.
        while (cut > 0 && is_continuation(static_cast<unsigned char>(text[cut])))
            --cut;
        return std::string(text.substr(0, cut));
    }

    std::string utf8_clamp(std::string_view text, std::size_t max_bytes,
                           std::string_view marker)
    {
        if (text.size() <= max_bytes)
            return std::string(text);
        std::string out = utf8_prefix(text, max_bytes);
        out.append(marker);
        return out;
    }
} // namespace y_llm_bridge
