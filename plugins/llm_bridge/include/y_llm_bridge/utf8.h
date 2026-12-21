// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// UTF-8 helpers for text that ends up inside a JSON document.
//
// nlohmann::json::dump() throws type_error.316 on a string that is not valid
// UTF-8, and every request to the LLM server is a dump(). Two things produce
// such strings: cutting text to a byte budget in the middle of a multi-byte
// character, and passing through bytes fetched from the web in some other
// charset (ISO-8859-1, windows-1251, ...). Either one used to fail the whole
// turn with "internal error". Clamp with utf8_clamp/utf8_prefix, and run
// sanitize over anything that did not come out of a JSON parser.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace y_llm_bridge
{
    // `text` with every byte that is not part of a well-formed UTF-8 sequence
    // replaced by U+FFFD (one per maximal ill-formed subpart). Well-formed
    // input comes back unchanged.
    std::string utf8_sanitize(std::string_view text);

    // The longest prefix of `text` that is at most `max_bytes` long and does
    // not end inside a multi-byte sequence. `text` must be valid UTF-8 for the
    // result to be.
    std::string utf8_prefix(std::string_view text, std::size_t max_bytes);

    // `text` unchanged when it fits in `max_bytes`; otherwise its utf8_prefix
    // followed by `marker` (the marker is not counted against `max_bytes`).
    std::string utf8_clamp(std::string_view text, std::size_t max_bytes,
                           std::string_view marker);
} // namespace y_llm_bridge
