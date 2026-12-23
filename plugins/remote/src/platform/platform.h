// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// What y-run needs from the operating system, behind one interface: the
// local terminal, the event pipe the wrapper's loop wakes on, files the phone
// sends and reads, the ask socket's peer check, and starting other programs.
// The pseudo-terminal itself is PtyChild (pty_child.h).
//
// Two implementations, one per family, and nothing else in y-run calls the
// system for these:
//
//   platform/posix/   macOS and Linux (forkpty, termios, signals)
//   platform/win/     Windows (ConPTY, the console API, Job Objects)
//
// Sockets, byte I/O and poll() come from the shared plugin SDK
// (agent/plugin_ipc.h), as for every other component. Every descriptor the
// wrapper's loop polls is one ipc::poll_sockets accepts and ipc::read_some
// reads: on Windows that means a socket, so what is not one there (the
// console, the pseudo console's pipes) is bridged into a socket by a thread.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace yrun::os
{
    // Columns and rows of a terminal.
    struct TermSize
    {
        int cols = 0;
        int rows = 0;
    };

    // ---------------------------------------------------------------------
    // Events for the wrapper's loop
    // ---------------------------------------------------------------------

    // One byte each, written to the event pipe's write end:
    //   kEventStop    SIGINT, SIGTERM, SIGHUP; on Windows Ctrl+C / Ctrl+Break
    //                 (when the console is not in raw mode), the console
    //                 closing, logoff and shutdown
    //   kEventResize  the local terminal changed size (SIGWINCH)
    //   kEventChild   a child process changed state (SIGCHLD; not sent on
    //                 Windows, where the pseudo console's output ends instead)
    inline constexpr char kEventStop = 's';
    inline constexpr char kEventResize = 'w';
    inline constexpr char kEventChild = 'c';

    // A pipe the loop polls: [0] to poll and read, [1] to write. Both ends
    // are non-blocking and never inherited. A pipe on macOS/Linux, a socket
    // pair on Windows.
    bool make_event_pipe(int fds[2]);
    // Write one byte (a full pipe already wakes the reader: dropping it is
    // fine) / read and discard everything waiting.
    void post_event(int write_fd, char event);
    void drain_events(int read_fd);
    // Read what is waiting, up to `max`.
    std::string read_events(int read_fd, std::size_t max = 64);

    // Route the process's stop / resize / child events to `write_fd` for the
    // rest of its life, and ignore SIGPIPE.
    void forward_events(int write_fd);

    // ---------------------------------------------------------------------
    // The program's terminal
    // ---------------------------------------------------------------------

    // The pseudo-terminal renders the program's output instead of passing
    // its bytes through: false for a POSIX pty, true for Windows' pseudo
    // console, which redraws a screen (cursor moves stand for line feeds;
    // see TermSanitizer::set_rendered).
    bool pty_renders_output();

    // ---------------------------------------------------------------------
    // The local terminal
    // ---------------------------------------------------------------------

    bool stdin_is_terminal();
    bool stdout_is_terminal();

    // Standard input/output while y-run mirrors the program in the terminal
    // it was started from.
    class LocalTerminal
    {
    public:
        LocalTerminal() = default;
        ~LocalTerminal();
        LocalTerminal(const LocalTerminal &) = delete;
        LocalTerminal &operator=(const LocalTerminal &) = delete;

        // The size of the terminal on standard input (macOS/Linux) or of the
        // console window (Windows). False when there is none.
        bool size(TermSize &out) const;

        // Raw mode: every key goes to the program as it is typed, Ctrl+C
        // included; nothing is echoed. `event_fd` receives kEventResize on
        // Windows, where the console reports a resize as input. Restored by
        // restore() and by the destructor.
        bool enter_raw(int event_fd);
        void restore();

        // Where typed input is read from (poll it, then ipc::read_some):
        // standard input on macOS/Linux, a socket fed from the console on
        // Windows. Valid after enter_raw(); -1 before.
        int input_fd() const;

        // All of `data` to standard output (unbuffered).
        void write_out(const char *data, std::size_t len);

    private:
        struct State;
        State *state_ = nullptr;
    };

    // ---------------------------------------------------------------------
    // Users, files and directories
    // ---------------------------------------------------------------------

    // The account's name, for "can execute commands as <name>".
    std::string user_name();

    // $HOME; on Windows %USERPROFILE%. "" when unset.
    std::string home_dir();

    // "/x"; on Windows also "C:\x", "C:/x" and "\\server\share".
    bool is_absolute_path(std::string_view path);
    // The separator to put between a directory and a name: '/' or '\'.
    char path_separator();
    // The last component of a path: after the last '/'; on Windows also
    // after '\' (and a drive's "C:").
    std::string base_name(const std::string &path);
    // A program as a launch rule names it: base_name(), and on Windows
    // lower-cased without a .exe / .cmd / .bat / .com extension, so
    // `C:\...\Claude.exe` and `opencode.cmd` are `claude` and `opencode`.
    std::string program_name(const std::string &path);
    // This OS as profiles' "os" lists name it: "macos", "linux" or "windows".
    std::string platform_id();

    bool is_dir(const std::string &path);
    bool is_regular_file(const std::string &path);

    // y-run's per-user directories (see common.h); not created here.
    std::string runtime_base_dir(); // ask sockets
    std::string state_base_dir();   // logs and audit
    std::string config_base_dir();  // local profile overrides

    // `path` (and missing parents) as a directory only this account can use.
    // macOS/Linux: mode 0700, owned by us, not a symlink — refused otherwise.
    // Windows: the directory's ACL; under the user's profile (where y-run's
    // directories are) only the account, SYSTEM and Administrators have one.
    bool ensure_private_dir(const std::string &path);

    // /put's "tmp" directory: on macOS/Linux /tmp/y-run-files-<uid> (0700,
    // ours, a real directory — never one somebody else created first); on
    // Windows y-run-files in the user's own temp directory. "" + *err.
    std::string private_files_dir(std::string *err);

    // A new, empty, private directory under `parent` named prefix + random
    // characters (mkdtemp). "" on failure, errno set.
    std::string make_temp_dir(const std::string &parent, const std::string &prefix);

    // Create `path` — never replacing or following anything already there —
    // and write `bytes`. `private_file`: 0600 (Windows: the directory's ACL
    // either way). On failure the partial file is removed.
    enum class NewFile
    {
        Created,
        Exists, // something is there: try another name
        Failed, // *error holds errno
    };
    NewFile write_new_file(const std::string &path, std::string_view bytes, bool private_file, int *error);

    // Read a regular file of at most `max_bytes` without blocking on what is
    // not one (a FIFO swapped in after a check). The type and size are taken
    // from the open file.
    enum class ReadFile
    {
        Ok,
        Missing,
        Directory,
        NotRegular,
        TooBig, // `size` says how big
        Empty,
        Failed, // *error holds errno
    };
    ReadFile read_regular_file(const std::string &path, std::size_t max_bytes, std::string &out,
                               std::uint64_t &size, int *error);

    bool remove_file(const std::string &path);
    bool remove_dir(const std::string &path);

    // Open `path` for appending, created 0600 if missing. nullptr on failure.
    std::FILE *open_append_private(const std::string &path);

    // ---------------------------------------------------------------------
    // Processes
    // ---------------------------------------------------------------------

    // Everything readable from an inherited descriptor (macOS/Linux) or
    // handle (Windows) named by its number, then close it — the token pipe
    // yagent hands over (--token-fd).
    std::string read_inherited(long long fd_or_handle);

    // Standard input, for `y-run hook` (the event on a pipe). Returns bytes
    // read, 0 at end, -1 with errno set.
    std::ptrdiff_t read_stdin(void *buf, std::size_t len);

    // Run `args` (args[0]: a path, or a name looked up on PATH) in place of
    // this process: execv/execvp on macOS/Linux, which returns only on
    // failure (-1, errno). Windows cannot replace a process: the program runs
    // as a child on the same console and standard handles, this process
    // ignores Ctrl+C until it ends, and its exit code is returned (-1 with
    // errno if it could not start).
    int run_in_place(const std::vector<std::string> &args);

    // A program started with its standard input and output as pipes to this
    // process (`y-run mcp` asking through a one-off agent). Standard error is
    // this process's own. No other pipe of this process reaches it, so
    // closing its input is always seen as end of file.
    class PipedChild
    {
    public:
        PipedChild();
        ~PipedChild(); // closes both pipes and waits for the program to exit
        PipedChild(const PipedChild &) = delete;
        PipedChild &operator=(const PipedChild &) = delete;

        // `args` as for run_in_place. False with errno set; on macOS/Linux a
        // missing program shows as output that ends at once.
        bool start(const std::vector<std::string> &args);
        // All of `data` to its input. Not after close_input().
        bool write(const std::string &data);
        // End of file on its input. From any thread; again is fine.
        void close_input();
        // Everything it writes until it closes its output, at most `max` bytes.
        std::string read_all(std::size_t max);

    private:
        struct State;
        State *state_ = nullptr;
    };

    // y-run's own helper processes, started as `y-run <internal name> ...`:
    // when argv names one, run it, set `exit_code` and return true. Windows
    // has one, the console-mode probe that PtyChild starts inside the pseudo
    // console; macOS and Linux have none.
    bool run_internal_command(int argc, char **argv, int &exit_code);

    // ---------------------------------------------------------------------
    // The ask socket
    // ---------------------------------------------------------------------

    // The process at the other end of the connected AF_UNIX socket `fd` runs
    // as this account (getpeereid / SO_PEERCRED; on Windows the user SID of
    // the peer process's token). False when it cannot be told.
    bool peer_is_same_user(int fd);

    // The process at the other end of the connected AF_UNIX socket `fd` (for
    // a client: the one that listens). 0 when it cannot be told.
    unsigned long peer_process_id(int fd);

} // namespace yrun::os
