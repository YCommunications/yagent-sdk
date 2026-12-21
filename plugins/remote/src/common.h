// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Small shared helpers for y-run: clocks, random handles, per-user
// directories, UTF-8 hygiene and the log/audit writers.
#pragma once

#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace yrun
{
    inline constexpr const char *kVersion = "1.0.10";

    // How the terminal hides what is typed. `Line`: it reads whole lines and
    // echoes nothing — a password prompt (sudo, ssh, getpass). `Keys`: it
    // reads single keys and echoes nothing — a sudo that shows "*", a remote
    // one behind ssh, but every line editor and full-screen program too.
    enum class HiddenInput
    {
        No,
        Line,
        Keys,
    };

    // Wall clock (unix seconds) and a monotonic millisecond clock. Deadlines
    // always use the monotonic one; wall time is advisory (phone clocks skew).
    std::uint64_t unix_now();
    std::uint64_t mono_ms();

    // `n` characters of unambiguous base32 (no 0/O/1/I/L/U) from the OS CSPRNG.
    // Used for run handles and ask ids: unpredictable, not secret.
    std::string random_code(std::size_t n);

    // Per-user directories, created 0700 on first use (platform/platform.h).
    //   runtime : ask/1 sockets   (macOS ~/Library/Caches/com.ycomm.y-run,
    //                              Linux $XDG_RUNTIME_DIR/y-run or /tmp/y-run-<uid>,
    //                              Windows %LOCALAPPDATA%\Y-agent\y-run\run)
    //   state   : logs and audit  (macOS ~/Library/Logs/com.ycomm.y-run,
    //                              Linux $XDG_STATE_HOME/y-run or ~/.local/state/y-run,
    //                              Windows %LOCALAPPDATA%\Y-agent\y-run\logs)
    //   config  : local overrides (macOS ~/Library/Application Support/com.ycomm.y-run,
    //                              Linux $XDG_CONFIG_HOME/y-run or ~/.config/y-run,
    //                              Windows %LOCALAPPDATA%\Y-agent\y-run)
    std::string runtime_dir();
    std::string state_dir();
    std::string config_dir();
    bool ensure_private_dir(const std::string &path);

    // ask/1 socket for a named agent: <runtime>/<name>.sock
    std::string agent_socket_path(const std::string &agent_name);

    // This executable (resolved), or "", and the directory holding it.
    std::string self_exe_path();
    std::string self_exe_dir();

    // --- strings ---
    std::string trim(std::string_view s);
    std::vector<std::string> split(std::string_view s, char sep);
    bool starts_with(std::string_view s, std::string_view prefix);
    std::string lower(std::string_view s);

    // Longest prefix of `s` that is at most `max_bytes` long and does not end
    // inside a UTF-8 sequence.
    std::size_t utf8_safe_cut(std::string_view s, std::size_t max_bytes);
    // Number of bytes in `s` that are not part of a well-formed UTF-8 sequence.
    std::size_t utf8_invalid_bytes(std::string_view s);
    // `s` with malformed UTF-8 replaced by U+FFFD.
    std::string utf8_sanitize(std::string_view s);

    // Shell-ish tokenizer for the phone's command text: whitespace splits,
    // "double" and 'single' quotes group (phone keyboards' curly “ ” ‘ ’ count
    // too), backslash escapes inside double quotes.
    std::vector<std::string> tokenize(std::string_view s);

    // Phone keyboards turn "--" into an em dash: "—select" → "--select".
    std::string option_dashes(std::string_view tok);
    // "“ls”" / "'ls'" / "\"ls\"" → "ls" (one matching outer pair only).
    std::string strip_outer_quotes(std::string_view s);
    // Smart punctuation back to ASCII: “ ” „ → ", ‘ ’ → ', — → --, – → -, … → ...
    std::string ascii_punctuation(std::string_view s);

    // A chunk read from the local terminal that is only the terminal's own
    // reports — answers to queries (cursor position, device attributes,
    // colours), focus in/out and mouse events (a program that turns mouse
    // tracking on, like Claude Code, gets every move and wheel turn) — not
    // someone typing. Those must not count as local input: a focus-out when
    // you walk away, or scrolling, would withdraw every card.
    bool is_terminal_report(std::string_view chunk);

    // Append-only writer used for the diagnostic log and the audit trail.
    // Lines go to `path` (0600); with `echo_stderr` also to stderr — only safe
    // when y-run does not own the terminal (no child, or headless).
    class LineLog
    {
    public:
        LineLog() = default;
        ~LineLog();
        bool open(const std::string &path, bool echo_stderr);
        void write(const std::string &line);
        const std::string &path() const { return path_; }

    private:
        std::mutex mu_;
        std::FILE *fp_ = nullptr;
        bool echo_ = false;
        std::string path_;
    };

    LineLog &diag();                // diagnostic log
    void logf(const char *fmt, ...) // printf-style into diag(), timestamped
#if defined(__GNUC__)
        __attribute__((format(printf, 1, 2)))
#endif
        ;

} // namespace yrun
