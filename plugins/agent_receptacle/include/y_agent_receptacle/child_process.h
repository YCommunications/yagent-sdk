// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// ChildProcess — a program started with its standard input and output as
// pipes to this process: what a stdio MCP server is.
//
// The receptacle's one piece of process control, kept out of mcp_client.cpp
// so that file stays the same on every platform. Each member is one function
// with the POSIX and the Windows body side by side (child_process.cpp), the
// convention the shared plugin SDK uses:
//
//   macOS / Linux  fork + execvp, two pipes, poll(); stop = SIGTERM, then
//                  SIGKILL after a short grace period.
//   Windows        CreateProcess inside a Job Object (everything the program
//                  starts dies with it), two named pipes whose parent ends
//                  are overlapped so a read or write can time out; stop =
//                  close its stdin, then end the job after the same grace
//                  period. The program is looked up on PATH with PATHEXT,
//                  and a .cmd / .bat (npm's `npx` shim, for one) runs
//                  through cmd.exe. It gets no console window.
//
// Standard error is the receptacle's own on every platform, so a server's
// diagnostics land in the receptacle's log.
//
// Not thread-safe: the owner serialises every call except is_open(), which
// may be called from any thread.
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace y_agent_receptacle
{
    class ChildProcess
    {
    public:
        ChildProcess();
        ~ChildProcess(); // stop()s a running program
        ChildProcess(const ChildProcess &) = delete;
        ChildProcess &operator=(const ChildProcess &) = delete;

        // Start `argv` (argv[0] is looked up on PATH unless it names a path)
        // with `env` ("KEY=VALUE" entries) laid over this process's
        // environment. Stops whatever was running first. False with `err`
        // when the program could not be started; on macOS and Linux a missing
        // program is only noticed after the fork (the child exits 127 and the
        // first read sees end of file).
        bool start(const std::vector<std::string> &argv,
                   const std::vector<std::string> &env,
                   std::string *err);

        // Both pipes are open and the program was started. Cheap, atomic.
        bool is_open() const { return open_.load(); }

        // Is the program still running? Reaps it (and closes the pipes) when
        // it has exited.
        bool running();

        enum class Io
        {
            Ok,      // `done` bytes were transferred (> 0)
            Timeout, // nothing (read) or not everything (write) in time
            Eof,     // read only: the program closed its standard output
            Error,   // `err` says what; the pipe is unusable
        };

        // Wait up to `timeout_ms` for output and read what is there, at most
        // `len` bytes.
        Io read(char *buf, std::size_t len, int timeout_ms, std::size_t *done,
                std::string *err);

        // Write up to `len` bytes, waiting up to `timeout_ms` for room. A
        // Timeout may still have written part of it: `done` says how much.
        Io write(const char *buf, std::size_t len, int timeout_ms,
                 std::size_t *done, std::string *err);

        // Close both pipes and end the program: ask (SIGTERM; on Windows the
        // closed stdin), wait about 100 ms, then force it. Idempotent.
        void stop();

    private:
        struct Impl;
        std::unique_ptr<Impl> impl_;
        std::atomic<bool> open_{false};
    };
} // namespace y_agent_receptacle
