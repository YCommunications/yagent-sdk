// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Small, dependency-free helpers that every non-trivial Y Agent plugin ends
// up needing, and that the tree previously carried in five hand-rolled
// copies.
//
// Scope rule for this file: the standard library and the operating system's
// own API, nothing else. No libcurl, no nlohmann::json, no daemon headers.
// Anything that would drag a third-party dependency into the SDK stays in the
// plugin that needs it, because the template plugin must keep building with
// nothing but a C++20 compiler and pthreads (on Windows: the Win32 system
// libraries). That is why the MCP HTTP client's curl glue lives in llm_bridge
// and agent_receptacle rather than here, while `extract_jsonrpc_body` —
// which is pure string work — does live here.
//
// The second half of the file ("Operating system") is where the things that
// differ between macOS, Linux and Windows are written once: random bytes,
// owner-only files, replacing a file atomically, default directories, stop
// requests, and running as a Windows service. Call sites need no #ifdef.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace agent::plugin::util
{
    // ---------------------------------------------------------------------------
    // base64 — RFC 4648 standard alphabet
    // ---------------------------------------------------------------------------
    //
    // Padded on encode; padding, spaces, tabs, CR and LF are tolerated on decode.
    // This is the codec the `y-agent/1` envelope's JSON form uses for its
    // `payload` field, and the one the mobile clients' `*_b64` message fields
    // use, so binary that crosses the Y wire in either direction round-trips
    // through one implementation.
    //
    // The reverse table is built at static-init time, not lazily: decode runs on
    // every per-session worker lane, and a lazy `static bool init` guard here was
    // a real data race (review finding B2).

    std::string base64_encode(const std::uint8_t *data, std::size_t len);

    // std::nullopt if `encoded` contains a byte outside the alphabet and the
    // tolerated whitespace/padding set. Truncated-but-valid input decodes to the
    // bytes it does carry rather than failing.
    std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view encoded);

    // ---------------------------------------------------------------------------
    // Server-Sent Events
    // ---------------------------------------------------------------------------

    // Incremental SSE reassembly for a streaming response body.
    //
    // Append `chunk` to `buffer`, then pop every complete event from the front of
    // it and return the `data:` payload of each. Events are delimited by a blank
    // line ("\n\n" or "\r\n\r\n"); multiple `data:` lines inside one event are
    // joined with "\n", per the SSE spec. Non-`data:` fields (`event:`, `id:`,
    // `retry:`, `:` comments) are ignored, and events with no data are dropped.
    //
    // `buffer` keeps whatever bytes did not yet form a complete event, so the
    // caller feeds arbitrary transport-sized chunks. Returns an empty vector
    // when nothing completed. Null `buffer` returns empty.
    std::vector<std::string> feed_sse(std::string *buffer, std::string_view chunk);

    // One-shot variant for a fully buffered response body: if it looks like an
    // SSE stream, concatenate its `data:` lines into the underlying JSON-RPC
    // text; otherwise return `body` unchanged. This is what a Streamable-HTTP MCP
    // server needs, because it may answer the same POST with either
    // `application/json` or `text/event-stream` and the caller only wants the
    // JSON-RPC message either way.
    //
    // Unlike feed_sse this does not join multi-line data with "\n" — a JSON-RPC
    // body split across `data:` lines is concatenated directly, which is what
    // the MCP servers in this tree emit.
    std::string extract_jsonrpc_body(const std::string &body);

    // ===========================================================================
    // Operating system
    // ===========================================================================
    //
    // Paths are UTF-8 std::strings on every platform. On Windows these helpers
    // convert to UTF-16 themselves, so they do not depend on the process code
    // page (the SDK's executables set it to UTF-8 with a manifest anyway).

    // ---------------------------------------------------------------------------
    // Random bytes
    // ---------------------------------------------------------------------------

    // Fill `out` from the system's cryptographic random source: arc4random on
    // macOS, /dev/urandom on Linux, BCryptGenRandom on Windows. Returns false
    // if the source is unavailable — never a weaker substitute, so a caller
    // minting a token or an id must fail closed.
    bool random_bytes(void *out, std::size_t len);

    // ---------------------------------------------------------------------------
    // Time
    // ---------------------------------------------------------------------------

    // Thread-safe calendar time: gmtime_r / localtime_r on macOS and Linux,
    // gmtime_s / localtime_s on Windows. False (with `out` unspecified) when
    // the system cannot represent `t`.
    bool utc_time(std::time_t t, std::tm &out);
    bool local_time(std::time_t t, std::tm &out);

    // ---------------------------------------------------------------------------
    // Files
    // ---------------------------------------------------------------------------

    // Make `path` accessible to its owner only: mode 0700 for a directory,
    // 0600 for anything else. On Windows this does nothing and returns true:
    // there a file takes the access-control list of the directory it is
    // created in, and the installer restricts that directory.
    bool restrict_to_owner(const std::string &path);

    // Create `path` and any missing parents, then restrict_to_owner() it.
    // True if the directory exists afterwards.
    bool make_private_dir(const std::string &path, std::string *error = nullptr);

    struct AtomicWriteOptions
    {
        // POSIX permission bits of the new file (ignored on Windows, see
        // restrict_to_owner). Applied when the file is created, before any
        // byte is written.
        unsigned mode = 0600;
        // Flush the file to stable storage before the replace, and the
        // directory entry after it. Without this a power cut can lose the
        // update (but still never leaves a half-written file).
        bool sync = false;
    };

    // Replace the contents of `path` atomically: write "<path>.tmp" beside it,
    // then rename it over `path`. A reader sees the old file or the new one,
    // never a mixture, and a failure leaves the old file untouched.
    //
    // On Windows the replace can fail for a moment while another process has
    // the target open (a reader, a virus scanner); it is retried for about
    // half a second before giving up.
    //
    // Returns false with `error` describing the step that failed
    // ("open <file>: <reason>"). On success `error` is left empty, except that
    // with `sync` a failed directory flush is reported there as a warning: the
    // write itself stands.
    bool atomic_write_file(const std::string &path, std::string_view contents,
                           const AtomicWriteOptions &options = {},
                           std::string *error = nullptr);

    // ---------------------------------------------------------------------------
    // Locations
    // ---------------------------------------------------------------------------

    // What separates the entries of $PATH, and what an executable's file name
    // ends in: ':' and "" on macOS and Linux, ';' and ".exe" on Windows.
#ifdef _WIN32
    inline constexpr char kPathListSeparator = ';';
    inline constexpr const char *kExecutableSuffix = ".exe";
#else
    inline constexpr char kPathListSeparator = ':';
    inline constexpr const char *kExecutableSuffix = "";
#endif

    // Absolute path of the running executable, symlinks resolved. Empty if the
    // system will not say.
    std::string executable_path();

    // The directory part of `path`: everything before the last separator ('/';
    // on Windows '\' as well). Empty when `path` has no separator.
    std::string parent_dir(const std::string &path);

    // True if `path` names a regular file this process may execute (the
    // execute permission on macOS and Linux; on Windows any regular file —
    // whether it runs is decided by its contents, not by a mode bit).
    bool is_executable_file(const std::string &path);

    // The directory for short-lived files: $TMPDIR or /tmp; on Windows the
    // user's temp directory. No trailing separator.
    std::string temp_dir();

    // The per-user directory a program keeps its files in when nothing is
    // configured. Each platform has its own convention, hence one name each:
    //
    //   macOS    $HOME/Library/Application Support/<mac>
    //   Linux    $XDG_DATA_HOME/<xdg>, else $HOME/.local/share/<xdg>
    //   Windows  %LOCALAPPDATA%\Y-agent\<windows>   ("" → the Y-agent folder)
    //   no home directory at all: /tmp/<xdg>-<uid>  (Windows: the temp dir)
    //
    // Nothing is created.
    struct AppDirNames
    {
        std::string xdg;
        std::string mac;
        std::string windows;
    };
    std::string user_data_dir(const AppDirNames &names);

    // ---------------------------------------------------------------------------
    // Environment
    // ---------------------------------------------------------------------------

    // setenv(name, value, overwrite = 1) / unsetenv. std::getenv sees the
    // change. On Windows an empty value cannot be stored: setting one removes
    // the variable.
    bool set_env(const std::string &name, const std::string &value);
    bool unset_env(const std::string &name);

    // ---------------------------------------------------------------------------
    // Terminal
    // ---------------------------------------------------------------------------

    struct Terminal
    {
        bool is_terminal = false; // standard output is an interactive terminal
        bool ansi = false;        // ...and it interprets ANSI escape sequences
        // Whether the terminal displays UTF-8. Windows knows (the console's
        // code page); a POSIX terminal does not say, so there `utf8_known` is
        // false and the caller consults the locale.
        bool utf8_known = false;
        bool utf8 = false;
    };

    // Describe standard output and, on Windows, make the console ready for
    // what the SDK's programs print: UTF-8 text (its output code page becomes
    // 65001) and ANSI escape sequences (virtual-terminal processing). The
    // console outlives the process, so the previous code page is put back
    // when the process exits. On macOS and Linux nothing is changed. Call it
    // first thing in main(); safe to call again.
    Terminal prepare_terminal();

    // Columns and rows of the terminal on standard output. False, with both
    // left untouched, when standard output is not a terminal.
    bool terminal_size(int &cols, int &rows);

    // ---------------------------------------------------------------------------
    // Stop and reload requests
    // ---------------------------------------------------------------------------
    //
    // One way to learn that the process should exit, whatever asked for it:
    //
    //   macOS / Linux  SIGINT, SIGTERM (and SIGPIPE is ignored)
    //   Windows        Ctrl+C, Ctrl+Break, the console closing, logoff and
    //                  shutdown; and the "stop" control when the process runs
    //                  as a service (run_service below)
    //
    // A main() calls install_stop_handlers() once and then polls
    // stop_requested() — or blocks in wait_for_stop() — instead of writing its
    // own sigaction block.

    // `restart_syscalls` is a POSIX detail: whether a blocking system call that
    // the signal interrupts is resumed (SA_RESTART) or fails with EINTR. A
    // plugin blocked in a read wants the EINTR (the default); yagentd, whose
    // main thread polls, keeps its calls running.
    void install_stop_handlers(bool restart_syscalls = false);

    bool stop_requested();
    void request_stop();

    // Sleep until a stop is requested or `timeout` has passed. Returns
    // stop_requested().
    bool wait_for_stop(std::chrono::milliseconds timeout);

    // Opt in to "re-read your configuration" requests: SIGHUP on macOS and
    // Linux (which would otherwise end the process), the service control
    // "parameters changed" on Windows (`sc control <name> paramchange`).
    // take_reload_request() returns true once per request.
    void install_reload_handler();
    bool take_reload_request();

    // ---------------------------------------------------------------------------
    // Running as a service
    // ---------------------------------------------------------------------------

    // Run `body` as the Windows service `name`. Call it from main() when the
    // process was started by the Service Control Manager — the installers
    // register the service with a `--service` argument for that purpose. It
    // reports "running" to the SCM, turns its stop and shutdown controls into
    // request_stop(), and when `body` returns reports "stopped" with that
    // value as the exit code (non-zero lets the service's recovery settings
    // restart it). Returns what `body` returned, or -1 — without having run
    // `body` — if the process was not started by the SCM at all.
    //
    // On macOS and Linux there is nothing to do — launchd and systemd run an
    // ordinary process — so this simply returns body().
    int run_service(const std::string &name, const std::function<int()> &body);

    // Append this process's standard error and standard output to
    // "<dir>/<name>.err.log" and "<dir>/<name>.out.log", creating `dir` if
    // needed. A Windows service needs this — the Service Control Manager
    // discards both streams — and it gives the logs the same names and shape
    // the systemd unit and the LaunchAgent produce. Console runs do not call
    // it and are unchanged.
    bool redirect_output_to_logs(const std::string &dir, const std::string &name,
                                 std::string *error = nullptr);

    // From here on, start every line this process writes to std::cerr the way
    // syslog files do, with the date, the host and the program:
    //
    //   2026-12-21T10:22:33.123-05:00 myhost yagentd[4321]: [yagentd] version …
    //
    // Lines are also written whole, so two threads logging at once do not mix.
    // Does nothing when standard error is the systemd journal, which records
    // the same itself. Call it once, before other threads start, when the
    // program begins its real work (not for --help or usage errors). Text a
    // child process writes to the inherited stream is not touched.
    void stamp_log_lines(const std::string &program);

#ifdef _WIN32
    // ---------------------------------------------------------------------------
    // Windows only: UTF-8 <-> UTF-16, for calling the wide Win32 API with the
    // UTF-8 strings the rest of the SDK uses.
    // ---------------------------------------------------------------------------
    std::wstring utf8_to_wide(std::string_view utf8);
    std::string wide_to_utf8(std::wstring_view wide);

    // The command line CreateProcess takes for `args` (args[0] is the
    // program): each argument quoted the way the C runtime's argv parser
    // (and CommandLineToArgvW) splits it back — spaces, tabs, quotes and the
    // backslashes before them. What cmd.exe itself does with ^ & | < > in a
    // .cmd file's arguments is cmd's business, not this function's.
    std::wstring command_line(const std::vector<std::string> &args);
#endif

} // namespace agent::plugin::util
