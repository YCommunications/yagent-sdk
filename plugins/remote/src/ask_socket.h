// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The local ask/1 socket.
//
// Each running wrapper listens on a 0600 Unix socket in a 0700 per-user
// directory; the wrapped child inherits its path as $YRUN_SOCKET, and scripts
// outside it reach a named agent with `yagent ask --agent <name>`. Peers must
// be the same uid (checked on accept, on top of the file mode).
//
// Protocol ask/1 — versioned because client and server may come from
// different builds: one JSON object per line, request then response, then the
// server closes. Requests:
//
//   {"v":"ask/1","op":"hello"}
//   {"v":"ask/1","op":"ask","question":"...","kind":"approval|choice|text|form",
//    "options":[{"key":"approve","label":"Approve"}],"multi":false,
//    "other":false,"timeout":300,
//    "fields":[{"key":"version","type":"string|integer|number|boolean|enum",
//               "label":"...","required":true,"default":...,"choices":[...],
//               "min":..,"max":..,"pattern":"..."}]}
//   {"v":"ask/1","op":"notify","text":"...","priority":"high|normal|low",
//    "keep_asks":false}   — true: the open cards stay (a notify dismisses
//                           them otherwise)
//   {"v":"ask/1","op":"answer","text":"<markdown>","error":"..."}
//                     — the program's own final answer (`y-run hook`), to
//                       every phone; answered "accepted" at once
//
//   {"v":"ask/1","op":"step","conversation":"ID","step":12}
//                     — Antigravity's hooks: the step its next model call
//                       starts at; without "step", return it and forget it
//
// A request made through $YRUN_SOCKET also carries "run": $YRUN_RUN, the run
// the program belongs to. A run that gave up its name leaves the path to a new
// one, which must not take the old run's answers: it replies "unavailable".
//
// Responses carry "status": answered | timeout | no_session | cancelled |
// unavailable | incompatible | delivered | accepted | error. An answered ask with fields
// carries "fields": {key: typed value}.
#pragma once

#include "json.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace yrun
{
    inline constexpr const char *kAskProtocol = "ask/1";
    inline constexpr std::size_t kMaxAnswerBytes = 10u << 20;
    // JSON escaping can take six bytes per answer byte, plus event metadata.
    inline constexpr std::size_t kMaxAskRequestBytes = 64u << 20;

    // Exit codes of `yagent ask` / `yagent notify`.
    inline constexpr int kExitAnswered = 0; // including Deny: never "approved"
    inline constexpr int kExitTimeout = 2;
    inline constexpr int kExitNoSession = 3;
    inline constexpr int kExitCancelled = 4;
    inline constexpr int kExitUnavailable = 5;
    inline constexpr int kExitUsage = 64;

    // A response's "status" → the exit code.
    int ask_exit_code(const std::string &status);
    int notify_exit_code(const std::string &status);

    // "step" requests: the last number of each conversation, returned once.
    class AskSteps
    {
    public:
        json::Value handle(const json::Value &request); // → the response, without "v"

    private:
        std::map<std::string, long long> steps_;
    };

    class AskServer
    {
    public:
        ~AskServer();

        bool listen(const std::string &path, std::string *err);
        int listen_fd() const { return listen_fd_; }
        const std::string &path() const { return path_; }

        // Accept pending connections (call on POLLIN of listen_fd()).
        void accept_ready();

        // Client fds to poll, and the client id each belongs to.
        std::vector<std::pair<int, int>> clients() const; // (fd, client id)

        struct Request
        {
            int client = -1;
            json::Value body;
        };
        // Read from a client (call on POLLIN). Complete requests are returned;
        // *gone is set when the client hung up.
        std::vector<Request> read_client(int client, bool *gone);

        // Send one response line and close that client.
        void reply(int client, const json::Value &response);
        void drop(int client);
        bool has_client(int client) const;

        void close_all();

    private:
        struct Conn
        {
            int fd = -1;
            std::string buf;
        };
        int listen_fd_ = -1;
        std::string path_;
        int next_id_ = 1;
        std::map<int, Conn> conns_; // client id → connection
    };

    // Client side, for `y-run ask` / `y-run notify`. Connects, sends one
    // request, waits for the response (≤ wait_ms). nullopt + *err on failure;
    // *no_server is set when nothing listens on the socket at all. When *cancel
    // becomes true it hangs up, which withdraws the question.
    std::optional<json::Value> ask_call(const std::string &socket_path,
                                        const json::Value &request,
                                        int wait_ms,
                                        std::string *err,
                                        bool *no_server = nullptr,
                                        const std::atomic<bool> *cancel = nullptr);

} // namespace yrun
