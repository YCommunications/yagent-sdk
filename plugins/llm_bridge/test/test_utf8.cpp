// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// utf8_{sanitize,prefix,clamp} — the guards that keep tool results and fetched
// pages serializable. nlohmann::json::dump() throws type_error.316 on invalid
// UTF-8, and every LLM request is a dump(), so each case below also checks
// the result survives one.
#include "y_llm_bridge/url_fetcher.h"
#include "y_llm_bridge/utf8.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <string>

using namespace y_llm_bridge;

namespace
{
    bool dumps(const std::string &text)
    {
        try
        {
            (void)nlohmann::json{{"content", text}}.dump();
            return true;
        }
        catch (const nlohmann::json::exception &)
        {
            return false;
        }
    }

    const std::string kFffd = "\xEF\xBF\xBD";
} // namespace

TEST_CASE("utf8_sanitize: well-formed text is returned unchanged", "[utf8]")
{
    const std::string text = "plain, Grüße, Привет, 日本語, 🔎";
    REQUIRE(utf8_sanitize(text) == text);
}

TEST_CASE("utf8_sanitize: replaces bytes from other charsets", "[utf8]")
{
    // ISO-8859-1 "Café crème": é and è are lone high bytes, not UTF-8.
    const std::string latin1 = "Caf\xE9 cr\xE8me";
    REQUIRE_FALSE(dumps(latin1));
    const std::string clean = utf8_sanitize(latin1);
    REQUIRE(clean == "Caf" + kFffd + " cr" + kFffd + "me");
    REQUIRE(dumps(clean));
}

TEST_CASE("utf8_sanitize: rejects what nlohmann rejects", "[utf8]")
{
    // Overlong '/', a UTF-16 surrogate, above U+10FFFF, and a sequence cut
    // off by the end of input: one U+FFFD per maximal ill-formed subpart.
    REQUIRE(utf8_sanitize("\xC0\xAF") == kFffd + kFffd);
    REQUIRE(utf8_sanitize("\xED\xA0\x80") == kFffd + kFffd + kFffd);
    REQUIRE(utf8_sanitize("\xF4\x90\x80\x80") == kFffd + kFffd + kFffd + kFffd);
    REQUIRE(utf8_sanitize("ab\xE2\x82") == "ab" + kFffd);
    for (const char *bad : {"\xC0\xAF", "\xED\xA0\x80", "\xF4\x90\x80\x80", "ab\xE2\x82"})
        REQUIRE(dumps(utf8_sanitize(bad)));
}

TEST_CASE("utf8_prefix: never ends inside a multi-byte sequence", "[utf8]")
{
    const std::string text = "Путин"; // 2 bytes per letter
    for (std::size_t max = 0; max <= text.size() + 1; ++max)
    {
        const std::string cut = utf8_prefix(text, max);
        REQUIRE(cut.size() <= max);
        REQUIRE(cut.size() % 2 == 0);
        REQUIRE(dumps(cut));
    }
    REQUIRE(utf8_prefix("🔎x", 3).empty()); // 4-byte emoji does not fit
    REQUIRE(utf8_prefix("🔎x", 4) == "🔎");
}

TEST_CASE("utf8_clamp: marker only when cut", "[utf8]")
{
    REQUIRE(utf8_clamp("short", 10, "…") == "short");
    REQUIRE(utf8_clamp("Grüße", 3, "…") == "Gr…"); // ü would be split at 3
}

TEST_CASE("html_to_text: a cut or non-UTF-8 page stays serializable", "[utf8]")
{
    std::string cyrillic;
    for (int i = 0; i < 6000; ++i)
        cyrillic += "Привет ";
    // An odd budget lands inside a 2-byte letter.
    const std::string cut =
        UrlFetcher::html_to_text("<p>" + cyrillic + "</p>", 8193);
    REQUIRE(cut.find("[truncated]") != std::string::npos);
    REQUIRE(dumps(cut));

    const std::string latin1 =
        UrlFetcher::html_to_text("<p>Caf\xE9 cr\xE8me</p>", 8192);
    REQUIRE(dumps(latin1));
    REQUIRE(latin1.find("Caf") != std::string::npos);
}
