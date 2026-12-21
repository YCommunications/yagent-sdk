// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Portable scaffolding for the y-agent-receptacle test suites.
//
// The tests need a few things from the operating system that are not the code
// under test: scratch files in the temp directory and a loopback TCP listener
// for the mock HTTP MCP servers. They are written here once — the POSIX calls
// on macOS and Linux, their Windows equivalents otherwise — so that the test
// files themselves need no #ifdef. (The bridge keeps the same file,
// plugins/llm_bridge/test/test_support.h, and the daemon its own,
// agent/test/test_support.h: each component also builds on its own, from the
// SDK archive.)
//
// Sockets a test opens go through the SDK (agent/plugin_ipc.h: accept_socket,
// read_some, send_some, shutdown_socket, close_socket), the same code the
// receptacle itself uses.
#pragma once

#include "agent/plugin_ipc.h"
#include "agent/plugin_util.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <process.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace test_support
{
    inline int process_id()
    {
#ifdef _WIN32
        return ::_getpid();
#else
        return static_cast<int>(::getpid());
#endif
    }

    // Where the tests put sockets and scratch files: /tmp on macOS and Linux
    // (short, so a socket path always fits sockaddr_un — $TMPDIR on macOS
    // does not), the user's temp directory on Windows.
    inline std::string tmp_path(const std::string &name)
    {
#ifdef _WIN32
        return agent::plugin::util::temp_dir() + "\\" + name;
#else
        return "/tmp/" + name;
#endif
    }

    // A path in the temp directory that starts with `prefix` and does not
    // exist yet: what mkstemp() followed by unlink() gave the tests before.
    inline std::string unique_tmp_path(const std::string &prefix)
    {
        static std::atomic<unsigned> counter{0};
        for (;;)
        {
            const auto now = std::chrono::steady_clock::now().time_since_epoch();
            const std::string candidate = tmp_path(
                prefix + std::to_string(process_id()) + "-" +
                std::to_string(counter.fetch_add(1)) + "-" +
                std::to_string(std::chrono::duration_cast<std::chrono::microseconds>(now)
                                   .count() &
                               0xFFFFF));
            if (!agent::plugin::ipc::socket_file_exists(candidate))
                return candidate;
        }
    }

    // A new file in the temp directory holding `contents`; returns its path.
    inline std::string write_tmp_file(const std::string &prefix,
                                      const std::string &contents)
    {
        const std::string path = unique_tmp_path(prefix);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out || !(out << contents) || !out.flush())
            throw std::runtime_error("cannot write " + path);
        return path;
    }

    // A TCP socket listening on 127.0.0.1 at a port the system picks, stored
    // in `port`. -1 on failure. Use the SDK's accept_socket / read_some /
    // send_some / shutdown_socket / close_socket on it and on what it accepts.
    inline int tcp_listen_loopback(std::uint16_t &port, int backlog = 8)
    {
        agent::plugin::ipc::socket_startup();
        const auto s = ::socket(AF_INET, SOCK_STREAM, 0);
#ifdef _WIN32
        if (s == INVALID_SOCKET)
            return -1;
        using socklen = int;
#else
        if (s < 0)
            return -1;
        using socklen = socklen_t;
#endif
        const int fd = static_cast<int>(s);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen len = sizeof(addr);
        if (::bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            ::listen(s, backlog) != 0 ||
            ::getsockname(s, reinterpret_cast<sockaddr *>(&addr), &len) != 0)
        {
            agent::plugin::ipc::close_socket(fd);
            return -1;
        }
        port = ntohs(addr.sin_port);
        return fd;
    }

    // A loopback port nothing listens on: bound once, then released.
    inline std::uint16_t dead_tcp_port()
    {
        std::uint16_t port = 0;
        const int fd = tcp_listen_loopback(port);
        if (fd < 0)
            throw std::runtime_error("cannot bind a loopback port");
        agent::plugin::ipc::close_socket(fd);
        return port;
    }

    // A link at `link` to the directory `target`, which need not exist: a
    // symlink on macOS and Linux, a directory junction on Windows (what
    // yagent-receptacle-handler makes there; a symlink needs a privilege).
    inline bool make_directory_link(const std::filesystem::path &target,
                                    const std::filesystem::path &link)
    {
#ifdef _WIN32
        const std::string cmd = "mklink /J \"" + link.string() + "\" \"" +
                                target.string() + "\" >NUL";
        return std::system(cmd.c_str()) == 0;
#else
        std::error_code ec;
        std::filesystem::create_symlink(target, link, ec);
        return !ec;
#endif
    }

    // Remove a link made by make_directory_link — the link only, never what
    // it points to (std::filesystem::remove_all must not be trusted to stop
    // at a Windows junction).
    inline bool remove_directory_link(const std::filesystem::path &link)
    {
#ifdef _WIN32
        const std::string cmd = "rmdir \"" + link.string() + "\"";
        return std::system(cmd.c_str()) == 0;
#else
        std::error_code ec;
        return std::filesystem::remove(link, ec) && !ec;
#endif
    }

} // namespace test_support
