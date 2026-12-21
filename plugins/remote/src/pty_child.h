// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The wrapped child on a pseudo-terminal. argv is exec'd directly — a shell runs only when it IS the
// command — in the caller's working directory (HOME, with a warning, if it was
// deleted) and environment, as the invoking user, in its own session and
// process group so /stop and /kill reach every process it started and
// nothing else.
//
// Windows: a pseudo console (ConPTY) and a Job Object take the place of the
// pseudo-terminal and the process group. The program is found on PATH (with
// PATHEXT; a .cmd or .bat runs through cmd.exe). Its output and input are
// bridged to a socket, so master_fd() is something the caller can poll and
// read like the POSIX master. See platform/win/pty_child.cpp.
//
// The input queue (queue_input … clear_input) is shared: pty_child.cpp. The
// rest is per platform: platform/{posix,win}/pty_child.cpp.
#pragma once

#include "common.h"
#include "platform/platform.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace yrun
{
    class PtyChild
    {
    public:
        PtyChild();
        ~PtyChild();
        PtyChild(const PtyChild &) = delete;
        PtyChild &operator=(const PtyChild &) = delete;

        // forkpty + execvp (Windows: CreatePseudoConsole + CreateProcess).
        // `extra_env` is set in the child only.
        bool spawn(const std::vector<std::string> &argv,
                   const os::TermSize &size,
                   const std::vector<std::pair<std::string, std::string>> &extra_env,
                   std::string *err);

        // What to poll for output (and, for input, POLLOUT) and read it from
        // with ipc::read_some. End of stream (or EIO) once the child is gone.
        int master_fd() const { return master_; }
        bool running() const { return spawned_ && !exit_code_; }

        void resize(const os::TermSize &size);

        // Input for the program, typed as fast as its terminal takes it and
        // never blocking the caller. The terminal holds about 1 KB (macOS); a
        // program that is busy, or blocked writing output while the caller
        // waits instead of reading it, takes the rest later — the caller's
        // loop writes it on POLLOUT (wants_write, flush_input). `chunks` are
        // separate reads for the program, `gap_ms` apart (a submit key on its
        // own, separate key presses). All or nothing: false when more than
        // kMaxQueuedInput would be waiting, or the terminal is gone.
        // Chunks pass through terminal_keys() first, unless `as_typed`
        // (bytes from the local terminal, already as its keyboard sends them).
        bool queue_input(std::vector<std::string> chunks, int gap_ms = 0, bool as_typed = false);
        // Write what the terminal takes now. Once it is full, only a call
        // with `writable` (POLLOUT reported) tries again.
        void flush_input(std::uint64_t now_ms, bool writable = false);
        // Drop the input not typed yet, except the rest of a chunk the
        // terminal already took part of; returns how much was dropped.
        std::size_t clear_input();
        std::size_t queued_input() const { return input_bytes_; }
        // Input waits and may be written now: worth polling for POLLOUT.
        bool wants_write(std::uint64_t now_ms) const { return !input_.empty() && now_ms >= input_at_; }
        // A time still ahead when waiting input may be written (a gap, or a
        // pause after the terminal refused it), or 0: none waits, or it waits
        // for POLLOUT.
        std::uint64_t input_wait_until(std::uint64_t now_ms) const
        {
            return !input_.empty() && input_at_ > now_ms ? input_at_ : 0;
        }
        static constexpr std::size_t kMaxQueuedInput = 1u << 20;

        // Input is hidden — the shape of a password prompt — so remote text
        // is refused. POSIX: the terminal is in canonical mode and not
        // echoing (sudo, ssh). Windows: the console echoes nothing and does
        // not take VT input (Read-Host -AsSecureString, getpass, runas — and
        // pause or choice too); a console whose mode cannot be read counts as
        // hidden.
        bool echo_off() const;
        // The terminal's echo and input mode, for guessing what is asked
        // there (asks.secret). A mode that cannot be read is `No`.
        HiddenInput hidden_input() const;
        // Windows: programs (as `os::program_name` names them) trusted to read
        // raw console input without VT input mode — while one of them is the
        // console's front process, echo off and no VT input is not hidden
        // input. The profile's input.raw_console_programs; ignored on POSIX.
        void trust_raw_console(std::vector<std::string> programs)
        {
            raw_console_programs_ = std::move(programs);
        }
        // The terminal reads whole lines (canonical mode; the console's line
        // input): an answer needs Enter. A full-screen program reads single
        // keys instead.
        bool line_input() const;

        // Ask every process the child started to end (SIGTERM to the group,
        // after SIGHUP with `hangup`, as when its terminal closes; Windows:
        // the pseudo console closes, which sends each attached program the
        // console's close event), or end them at once (SIGKILL; Windows: the
        // Job Object is terminated).
        void end_group(bool hangup = false);
        void kill_group();

        // Non-blocking reap. Returns the exit code once the child is gone
        // (128 + signal for a signal death). On Windows also once every byte
        // the pseudo console rendered has reached master_fd().
        std::optional<int> poll_exit();
        std::optional<int> exit_code() const { return exit_code_; }

        // Best-effort cleanup on the way out: end the group, then kill it.
        void terminate(int grace_ms = 2000);

        // The program's current directory: the foreground process of its
        // terminal (a shell at its prompt is that process itself; Windows:
        // the program that attached to the console last), else the child's.
        // "" when neither can be read.
        std::string program_cwd() const;

    private:
        // A chunk of keys as this terminal must get them (per platform).
        // POSIX: unchanged. Windows: once the pseudo console has asked for
        // win32-input-mode (ESC [ ? 9001 h, which it asks the terminal for at
        // start), it reads a lone ESC at the end of its input as the start of
        // a sequence and holds it — Esc would never arrive (Claude's /usage
        // stayed open). A chunk's trailing Esc (or Alt+Esc, ESC ESC) is sent
        // as that mode's key record instead, as a local terminal sends it.
        std::string terminal_keys(std::string chunk) const;

        struct Input
        {
            std::string bytes;
            int gap_ms = 0; // pause after the previous chunk was written
        };

        struct Impl; // per platform
        Impl *impl_ = nullptr;

        int master_ = -1;
        bool spawned_ = false;
        std::optional<int> exit_code_;
        std::deque<Input> input_;
        std::size_t input_written_ = 0; // of input_.front()
        std::size_t input_bytes_ = 0;   // waiting, not yet written
        std::uint64_t input_at_ = 0;    // the front may be written from then on
        bool input_blocked_ = false;    // the terminal refused it: POLLOUT tries again
        std::vector<std::string> raw_console_programs_;
    };

} // namespace yrun
