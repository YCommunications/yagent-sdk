// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// ask/1 socket — see ask_socket.h.
#include "ask_socket.h"

#include "common.h"
#include "platform/platform.h"

#include "agent/plugin_ipc.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace yrun
{
    namespace ipc = agent::plugin::ipc;

    namespace
    {
        // Pending connections the listening socket queues.
        constexpr int kBacklog = 64;

        bool write_all(int fd, const std::string &s)
        {
            std::size_t off = 0;
            while (off < s.size())
            {
                const std::ptrdiff_t n = ipc::send_some(fd, s.data() + off, s.size() - off);
                if (n < 0 && errno == EINTR)
                    continue;
                if (n <= 0)
                    return false;
                off += static_cast<std::size_t>(n);
            }
            return true;
        }
    } // namespace

    AskServer::~AskServer()
    {
        close_all();
    }

    bool AskServer::listen(const std::string &path, std::string *err)
    {
        // A socket file left by a crashed wrapper: if nobody answers, take it.
        if (ipc::socket_file_exists(path))
        {
            const int probe = ipc::connect_unix(path);
            if (probe >= 0)
            {
                const unsigned long pid = os::peer_process_id(probe);
                ipc::close_socket(probe);
                if (err)
                    *err = "another y-run" + (pid ? " (process " + std::to_string(pid) + ")" : std::string{}) +
                           " is already listening at '" + path +
                           "'. Close the terminal it runs in, or choose another --name.";
                return false;
            }
        }

        // listen_unix removes a stale file and leaves the socket to its owner
        // (0600; on Windows the private directory's ACL decides).
        const int fd = ipc::listen_unix(path, kBacklog);
        if (fd < 0)
        {
            if (err)
                *err = errno == ENAMETOOLONG
                           ? "socket path too long: " + path
                           : "cannot listen for local requests at '" + path + "': " + std::strerror(errno);
            return false;
        }
        ipc::set_nonblocking(fd, true);
        listen_fd_ = fd;
        path_ = path;
        return true;
    }

    void AskServer::accept_ready()
    {
        while (listen_fd_ >= 0)
        {
            const int c = ipc::accept_socket(listen_fd_);
            if (c < 0)
                return;
            if (!os::peer_is_same_user(c))
            {
                ipc::close_socket(c);
                continue;
            }
            ipc::set_nonblocking(c, true);
            conns_[next_id_++] = Conn{c, {}};
        }
    }

    std::vector<std::pair<int, int>> AskServer::clients() const
    {
        std::vector<std::pair<int, int>> out;
        for (const auto &[id, c] : conns_)
            out.emplace_back(c.fd, id);
        return out;
    }

    std::vector<AskServer::Request> AskServer::read_client(int client, bool *gone)
    {
        std::vector<Request> out;
        *gone = false;
        auto it = conns_.find(client);
        if (it == conns_.end())
        {
            *gone = true;
            return out;
        }
        auto &c = it->second;
        char buf[4096];
        while (true)
        {
            const std::ptrdiff_t n = ipc::read_some(c.fd, buf, sizeof(buf));
            if (n > 0)
            {
                c.buf.append(buf, static_cast<std::size_t>(n));
                if (c.buf.size() > kMaxAskRequestBytes)
                {
                    logf("local request exceeds %zu bytes; closing connection", kMaxAskRequestBytes);
                    c.buf.clear();
                    *gone = true;
                    return out;
                }
                continue;
            }
            if (n == 0)
                *gone = true;
            break; // EAGAIN or error
        }
        std::size_t nl;
        while ((nl = c.buf.find('\n')) != std::string::npos)
        {
            const std::string line = c.buf.substr(0, nl);
            c.buf.erase(0, nl + 1);
            std::string perr;
            auto v = json::Value::parse(line, &perr);
            Request r;
            r.client = client;
            if (v)
                r.body = std::move(*v);
            out.push_back(std::move(r)); // unparsable → body null → error reply
        }
        return out;
    }

    void AskServer::reply(int client, const json::Value &response)
    {
        auto it = conns_.find(client);
        if (it == conns_.end())
            return;
        // Blocking write of one line, then close. An answer can be large
        // (kMaxAnswerBytes), so bound the write: a client that stopped
        // reading (suspended with Ctrl+Z in the wrapped terminal) must not
        // freeze the main loop.
        const int fd = it->second.fd;
        ipc::set_nonblocking(fd, false);
        (void)ipc::set_send_timeout(fd, std::chrono::seconds(2));
        (void)write_all(fd, response.dump() + "\n");
        drop(client);
    }

    void AskServer::drop(int client)
    {
        auto it = conns_.find(client);
        if (it == conns_.end())
            return;
        ipc::close_socket(it->second.fd);
        conns_.erase(it);
    }

    bool AskServer::has_client(int client) const
    {
        return conns_.count(client) > 0;
    }

    void AskServer::close_all()
    {
        for (auto &[_, c] : conns_)
            ipc::close_socket(c.fd);
        conns_.clear();
        if (listen_fd_ >= 0)
        {
            ipc::close_socket(listen_fd_);
            listen_fd_ = -1;
            ipc::remove_socket_file(path_);
        }
    }

    int ask_exit_code(const std::string &status)
    {
        if (status == "answered")
            return kExitAnswered;
        if (status == "timeout")
            return kExitTimeout;
        if (status == "no_session")
            return kExitNoSession;
        if (status == "cancelled")
            return kExitCancelled;
        if (status == "error")
            return kExitUsage;
        return kExitUnavailable;
    }

    int notify_exit_code(const std::string &status)
    {
        if (status == "delivered")
            return 0;
        if (status == "no_session")
            return kExitNoSession;
        if (status == "error")
            return kExitUsage;
        return kExitUnavailable;
    }

    json::Value AskSteps::handle(const json::Value &request)
    {
        auto v = json::Value::object();
        const std::string id = request.get_string("conversation");
        const auto it = steps_.find(id);
        if (id.empty() || (!request.contains("step") && it == steps_.end()))
        {
            v.set("status", "error");
            v.set("error", id.empty() ? "step needs a conversation" : "no model call of this turn was announced");
            return v;
        }
        v.set("status", "accepted");
        if (request.contains("step"))
        {
            if (it == steps_.end() && steps_.size() >= 64)
                steps_.clear(); // conversations that never ended a turn
            steps_[id] = request.get_int("step");
            return v;
        }
        v.set("step", it->second);
        steps_.erase(it);
        return v;
    }

    std::optional<json::Value> ask_call(const std::string &socket_path,
                                        const json::Value &request,
                                        int wait_ms,
                                        std::string *err,
                                        bool *no_server,
                                        const std::atomic<bool> *cancel)
    {
        if (no_server)
            *no_server = false;
        const int fd = ipc::connect_unix(socket_path);
        if (fd < 0)
        {
            if (errno == ENAMETOOLONG)
            {
                if (err)
                    *err = "socket path too long: " + socket_path;
                return std::nullopt;
            }
            if (no_server)
                *no_server = errno == ENOENT || errno == ECONNREFUSED;
            if (err)
                *err = "cannot connect to y-run at '" + socket_path + "': " + std::strerror(errno) +
                       ". Check that the agent is running and that --agent or YRUN_SOCKET selects it.";
            return std::nullopt;
        }
        if (!write_all(fd, request.dump() + "\n"))
        {
            if (err)
                *err = "y-run closed the connection before the request could be sent";
            ipc::close_socket(fd);
            return std::nullopt;
        }
        std::string buf;
        const std::uint64_t deadline = mono_ms() + static_cast<std::uint64_t>(wait_ms);
        while (buf.find('\n') == std::string::npos)
        {
            if (cancel && cancel->load())
            {
                if (err)
                    *err = "cancelled";
                ipc::close_socket(fd);
                return std::nullopt;
            }
            const std::uint64_t now = mono_ms();
            if (now >= deadline)
            {
                if (err)
                    *err = "timed out waiting for a response from y-run; check the agent's diagnostic log";
                ipc::close_socket(fd);
                return std::nullopt;
            }
            ipc::PollFd pfd{fd, ipc::kPollIn, 0};
            const int pr = ipc::poll_sockets(&pfd, 1, static_cast<int>(std::min<std::uint64_t>(deadline - now, cancel ? 200 : 60000)));
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr <= 0)
                continue;
            char chunk[4096];
            const std::ptrdiff_t n = ipc::read_some(fd, chunk, sizeof(chunk));
            if (n <= 0)
            {
                if (err)
                    *err = "y-run closed the connection without answering";
                ipc::close_socket(fd);
                return std::nullopt;
            }
            buf.append(chunk, static_cast<std::size_t>(n));
        }
        ipc::close_socket(fd);
        std::string perr;
        auto v = json::Value::parse(buf.substr(0, buf.find('\n')), &perr);
        if (!v && err)
            *err = "invalid JSON response from y-run: " + perr;
        return v;
    }

} // namespace yrun
