// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Files between the phone and the wrapped program (the profile's
// `multimedia` block): /put saves what the phone attached, /get reads a file
// for the phone. Size limits come from media/1 (agent/plugin_proto.h).
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace yrun
{
    // (The program's current directory is PtyChild::program_cwd().)

    // Where /put saves, from the profile's `multimedia.dir`: "cwd" → `cwd`;
    // "tmp" → /tmp/y-run-files-<uid> (created 0700, refused unless it is a
    // real directory of ours that nobody else can read; on Windows
    // y-run-files in the user's temp directory); "~/..." or an absolute path
    // → that directory, which must exist. "" with *err set on failure.
    std::string put_directory(const std::string &spec, const std::string &cwd, std::string *err);

    // A file name for an attachment that is safe to create in a directory:
    // the phone's name without any path, control characters or "."/"..",
    // at most 200 bytes with its extension kept; with no usable name,
    // "image-YYYYMMDD-HHMMSS.jpg" (or "file-…", "audio-…") from the type.
    std::string safe_file_name(std::string_view name, const std::string &mime, std::uint64_t unix_time);

    struct SavedFile
    {
        std::string path; // where it went
        std::string name; // its file name there (may differ: "a (2).txt")
        std::size_t bytes = 0;
    };

    // Create `name` in `dir` — never replacing a file: an existing name gets
    // " (2)", " (3)", … before its extension. `private_file` → 0600, else
    // 0666 less the umask, like any new file.
    std::optional<SavedFile> save_new_file(const std::string &dir, const std::string &name,
                                           const std::string &bytes, bool private_file,
                                           std::string *err);

    // /get's argument → a path: "~" and "~/..." from $HOME (Windows: also
    // "~\..." from %USERPROFILE%), relative to `cwd`.
    std::string resolve_path(const std::string &arg, const std::string &cwd);

    // Read a regular file of at most `max_bytes`. On failure nullopt and *err
    // is a sentence for the phone ("README.md is a directory").
    std::optional<std::string> read_file_for_phone(const std::string &path, const std::string &shown,
                                                   std::size_t max_bytes, std::string *err);

    // MIME type from the file name's extension (application/octet-stream when
    // unknown). Images the apps show inline get image/*.
    std::string mime_for_name(std::string_view name);

    // The profile's `multimedia.prompt` with {files} (the saved paths, space
    // separated, quoted when needed as `quote` says: "shell", literal shell
    // arguments; "double", in double quotes with nothing escaped, as aider
    // splits its commands' arguments) and {text} (the message's text) filled
    // in, trimmed. Leave {files} unquoted in tmpl. nullopt: a path "double"
    // cannot write (one with a double quote that needs quoting).
    std::optional<std::string> expand_put_prompt(const std::string &tmpl, const std::string &text,
                                                 const std::vector<std::string> &paths,
                                                 const std::string &quote = "shell");

} // namespace yrun
