// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Plugin IPC transport. Contract and rationale: agent/plugin_ipc.h.
//
// Bit-for-bit equivalent to agent::ipc::{read_frame,write_frame} in the
// daemon. Any divergence is a bug: the daemon is the peer on every socket
// this code drives.
//
// Layout of this file:
//
//   1. The operating-system layer — every call that differs between POSIX and
//      Winsock, each written as ONE function with the two bodies side by
//      side. Nothing below it contains an #ifdef.
//   2. The public socket helpers, built on that layer.
//   3. The framing (read_frame, FrameReader, write_frame*), written once.
//   4. The socket location.
#include "agent/plugin_ipc.h"

#include "agent/plugin_proto.h"
#include "agent/plugin_util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
// afunix.h needs the two headers above it.
#include <afunix.h>
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#endif

namespace agent::plugin::ipc
{
    // The transport ceiling and the codec ceiling are the same number by
    // definition; plugin_ipc.h restates it only so it can stand alone.
    static_assert(static_cast<std::size_t>(kMaxFrameBytes) ==
                      agent::plugin::kMaxFrameBytes,
                  "plugin_ipc kMaxFrameBytes drifted from plugin_proto");
    static_assert(static_cast<std::size_t>(kMaxMediaFrameBytes) ==
                      agent::plugin::kMaxMediaFrameBytes,
                  "plugin_ipc kMaxMediaFrameBytes drifted from plugin_proto");

    // ===========================================================================
    // 1. Operating-system layer
    // ===========================================================================
    namespace
    {
#ifdef _WIN32
        // ---- Windows only: SOCKET <-> int, and Winsock errors -> errno ----------

        SOCKET to_socket(int fd)
        {
            // -1 becomes INVALID_SOCKET (all bits set); a real handle widens.
            return static_cast<SOCKET>(static_cast<std::intptr_t>(fd));
        }

        // Winsock reports through WSAGetLastError(); the rest of this file,
        // and every caller, reads errno.
        int errno_from_wsa(int wsa)
        {
            switch (wsa)
            {
            case 0:
                return 0;
            // A blocking call cancelled from another thread (shutdown_socket,
            // closesocket). Windows has no signals, so this is never "retry":
            // report it as a failure the read/write loops do not loop on.
            case WSAEINTR:
            case WSA_OPERATION_ABORTED:
                return ECANCELED;
            case WSAEWOULDBLOCK:
                return EAGAIN;
            // SO_RCVTIMEO / SO_SNDTIMEO expiring is EAGAIN on POSIX.
            case WSAETIMEDOUT:
                return EAGAIN;
            case WSAESHUTDOWN:
                return EPIPE;
            case WSAECONNRESET:
                return ECONNRESET;
            case WSAECONNABORTED:
                return ECONNABORTED;
            case WSAECONNREFUSED:
                return ECONNREFUSED;
            case WSAENOTCONN:
                return ENOTCONN;
            case WSAEBADF:
            case WSAENOTSOCK: // a closed or never-valid handle
                return EBADF;
            case WSAEACCES:
                return EACCES;
            case WSAEADDRINUSE:
                return EADDRINUSE;
            case WSAEINVAL:
                return EINVAL;
            case WSAEFAULT:
                return EFAULT;
            case WSAEMFILE:
                return EMFILE;
            case WSAENOBUFS:
                return ENOBUFS;
            case WSAEMSGSIZE:
                return EMSGSIZE;
            case WSAEAFNOSUPPORT:
                return EAFNOSUPPORT;
            case WSAENETDOWN:
            case WSANOTINITIALISED:
                return ENETDOWN;
            case WSAENAMETOOLONG:
                return ENAMETOOLONG;
            default:
                return EIO;
            }
        }

        void set_errno_from_wsa() { errno = errno_from_wsa(::WSAGetLastError()); }

        // The socket's receive timeout in milliseconds; 0 when there is none.
        DWORD recv_timeout_ms(SOCKET s)
        {
            DWORD ms = 0;
            int len = sizeof(ms);
            if (::getsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                             reinterpret_cast<char *>(&ms), &len) != 0)
                return 0;
            return ms;
        }
#endif

        bool os_startup()
        {
#ifdef _WIN32
            static std::once_flag once;
            static bool ok = false;
            std::call_once(once, []
                           {
                WSADATA data;
                ok = ::WSAStartup(MAKEWORD(2, 2), &data) == 0; });
            return ok;
#else
            return true;
#endif
        }

        // A new, unconnected AF_UNIX stream socket that child processes do
        // not inherit. -1 with errno set on failure.
        int os_socket()
        {
#ifdef _WIN32
            if (!os_startup())
            {
                errno = ENETDOWN;
                return -1;
            }
            // OVERLAPPED is what plain socket() gives too; the timeouts and
            // the cancellation in os_shutdown() rely on it.
            const SOCKET s = ::WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0,
                                          WSA_FLAG_OVERLAPPED |
                                              WSA_FLAG_NO_HANDLE_INHERIT);
            if (s == INVALID_SOCKET)
            {
                set_errno_from_wsa();
                return -1;
            }
            if (s > static_cast<SOCKET>(INT_MAX))
            {
                // Kernel handles fit in 32 bits; this is not expected to happen.
                ::closesocket(s);
                errno = EMFILE;
                return -1;
            }
            return static_cast<int>(s);
#else
            const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd >= 0)
                ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            return fd;
#endif
        }

        void os_close(int fd)
        {
            if (fd < 0)
                return;
#ifdef _WIN32
            ::closesocket(to_socket(fd));
#else
            ::close(fd);
#endif
        }

        void os_shutdown(int fd)
        {
            if (fd < 0)
                return;
#ifdef _WIN32
            // shutdown() alone leaves a thread that is ALREADY blocked in
            // recv/send/accept/WSAPoll on this socket blocked (measured on
            // AF_UNIX: it stays there until the peer acts). Cancelling the
            // pending I/O wakes it — the call fails with WSAEINTR — and
            // because shutdown() came first, a call issued a moment later
            // fails at once with WSAESHUTDOWN instead of blocking.
            ::shutdown(to_socket(fd), SD_BOTH);
            ::CancelIoEx(reinterpret_cast<HANDLE>(to_socket(fd)), nullptr);
#else
            ::shutdown(fd, SHUT_RDWR);
#endif
        }

        bool os_file_exists(const std::string &path)
        {
#ifdef _WIN32
            return ::GetFileAttributesW(util::utf8_to_wide(path).c_str()) !=
                   INVALID_FILE_ATTRIBUTES;
#else
            struct stat st{};
            return ::lstat(path.c_str(), &st) == 0;
#endif
        }

        bool os_remove_file(const std::string &path)
        {
#ifdef _WIN32
            return ::DeleteFileW(util::utf8_to_wide(path).c_str()) != 0;
#else
            return ::unlink(path.c_str()) == 0;
#endif
        }

        // 0 on success; -1 with errno set.
        int os_connect(int fd, const sockaddr_un &addr, const std::string &path)
        {
#ifdef _WIN32
            if (::connect(to_socket(fd), reinterpret_cast<const sockaddr *>(&addr),
                          sizeof(addr)) == 0)
                return 0;
            const int wsa = ::WSAGetLastError();
            // Winsock answers "connection refused" for a path with nothing
            // at it. POSIX says ENOENT there, and callers word their message
            // from the difference ("is the service running?").
            if (wsa != WSAEACCES && !os_file_exists(path))
                errno = ENOENT;
            else
                errno = errno_from_wsa(wsa);
            return -1;
#else
            (void)path;
            return ::connect(fd, reinterpret_cast<const sockaddr *>(&addr),
                             sizeof(addr)) < 0
                       ? -1
                       : 0;
#endif
        }

        int os_bind(int fd, const sockaddr_un &addr)
        {
#ifdef _WIN32
            if (::bind(to_socket(fd), reinterpret_cast<const sockaddr *>(&addr),
                       sizeof(addr)) == 0)
                return 0;
            set_errno_from_wsa();
            return -1;
#else
            return ::bind(fd, reinterpret_cast<const sockaddr *>(&addr),
                          sizeof(addr)) < 0
                       ? -1
                       : 0;
#endif
        }

        int os_listen(int fd, int backlog)
        {
#ifdef _WIN32
            if (::listen(to_socket(fd), backlog) == 0)
                return 0;
            set_errno_from_wsa();
            return -1;
#else
            return ::listen(fd, backlog) < 0 ? -1 : 0;
#endif
        }

        int os_accept(int listen_fd)
        {
#ifdef _WIN32
            const SOCKET s = ::accept(to_socket(listen_fd), nullptr, nullptr);
            if (s == INVALID_SOCKET)
            {
                set_errno_from_wsa();
                return -1;
            }
            if (s > static_cast<SOCKET>(INT_MAX))
            {
                ::closesocket(s);
                errno = EMFILE;
                return -1;
            }
            // An accepted socket takes the listener's attributes, which were
            // created non-inheritable; say so explicitly all the same.
            ::SetHandleInformation(reinterpret_cast<HANDLE>(s),
                                   HANDLE_FLAG_INHERIT, 0);
            return static_cast<int>(s);
#else
            const int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd >= 0)
                ::fcntl(fd, F_SETFD, FD_CLOEXEC);
            return fd;
#endif
        }

        // Owner-only access to a freshly bound socket file.
        void os_restrict_socket_file(const std::string &path)
        {
#ifdef _WIN32
            // The file inherits the ACL of its directory; the installer sets
            // that.
            (void)path;
#else
            // Strict 0600 — the POSIX user account is the authentication
            // boundary.
            ::chmod(path.c_str(), 0600);
#endif
        }

        std::ptrdiff_t os_read(int fd, void *buf, std::size_t len)
        {
#ifdef _WIN32
            const SOCKET s = to_socket(fd);
            // A receive timeout is honoured by waiting for data BEFORE the
            // read. Letting recv() time out by itself cancels a read that may
            // already hold bytes; waiting first cannot lose any.
            if (const DWORD timeout = recv_timeout_ms(s); timeout > 0)
            {
                WSAPOLLFD pfd{};
                pfd.fd = s;
                pfd.events = POLLRDNORM;
                const int rc = ::WSAPoll(&pfd, 1, timeout > static_cast<DWORD>(INT_MAX) ? INT_MAX : static_cast<int>(timeout));
                if (rc == 0)
                {
                    errno = EAGAIN;
                    return -1;
                }
                if (rc < 0)
                {
                    set_errno_from_wsa();
                    return -1;
                }
                // Readable, closed or failed: recv() says which.
            }
            const int n = ::recv(s, static_cast<char *>(buf),
                                 static_cast<int>(std::min<std::size_t>(len, INT_MAX)), 0);
            if (n >= 0)
                return n;
            set_errno_from_wsa();
            return -1;
#else
            return ::read(fd, buf, len);
#endif
        }

        // `kernel_timeout` is set when the system's own send timeout ended the
        // call. Only Windows reports that separately: there the bytes of a
        // timed-out send may already be queued, so it must not be repeated.
        std::ptrdiff_t os_send(int fd, const void *buf, std::size_t len,
                               bool *kernel_timeout = nullptr)
        {
#ifdef _WIN32
            const int n = ::send(to_socket(fd), static_cast<const char *>(buf),
                                 static_cast<int>(std::min<std::size_t>(len, INT_MAX)), 0);
            if (n >= 0)
                return n;
            const int wsa = ::WSAGetLastError();
            if (kernel_timeout)
                *kernel_timeout = (wsa == WSAETIMEDOUT);
            errno = errno_from_wsa(wsa);
            return -1;
#else
            (void)kernel_timeout;
            // MSG_NOSIGNAL (Linux; a no-op on macOS, where the socket should
            // carry SO_NOSIGPIPE via disable_sigpipe) keeps a half-closed
            // peer from killing the process — EPIPE surfaces as a write error.
            return ::send(fd, buf, len, MSG_NOSIGNAL);
#endif
        }

        std::ptrdiff_t os_write(int fd, const void *buf, std::size_t len)
        {
#ifdef _WIN32
            return os_send(fd, buf, len);
#else
            return ::write(fd, buf, len);
#endif
        }

        // Socket timeouts in microseconds; 0 = no limit. `opt` is SO_RCVTIMEO
        // or SO_SNDTIMEO. POSIX stores a timeval, Winsock a millisecond count.
        bool os_get_timeout(int fd, int opt, std::int64_t &us)
        {
#ifdef _WIN32
            DWORD ms = 0;
            int len = sizeof(ms);
            if (::getsockopt(to_socket(fd), SOL_SOCKET, opt,
                             reinterpret_cast<char *>(&ms), &len) != 0)
            {
                set_errno_from_wsa();
                return false;
            }
            us = static_cast<std::int64_t>(ms) * 1000;
            return true;
#else
            timeval tv{};
            socklen_t len = sizeof(tv);
            if (::getsockopt(fd, SOL_SOCKET, opt, &tv, &len) != 0)
                return false;
            us = static_cast<std::int64_t>(tv.tv_sec) * 1000000 + tv.tv_usec;
            return true;
#endif
        }

        bool os_set_timeout(int fd, int opt, std::int64_t us)
        {
            if (us < 0)
                us = 0;
#ifdef _WIN32
            // Round up: a non-zero request must not become "no limit".
            DWORD ms = static_cast<DWORD>(std::min<std::int64_t>((us + 999) / 1000, MAXDWORD));
            if (::setsockopt(to_socket(fd), SOL_SOCKET, opt,
                             reinterpret_cast<const char *>(&ms), sizeof(ms)) != 0)
            {
                set_errno_from_wsa();
                return false;
            }
            return true;
#else
            timeval tv{};
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(us / 1000000);
            tv.tv_usec = static_cast<decltype(tv.tv_usec)>(us % 1000000);
            return ::setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof(tv)) == 0;
#endif
        }

        bool os_set_nonblocking(int fd, bool on)
        {
#ifdef _WIN32
            u_long mode = on ? 1 : 0;
            if (::ioctlsocket(to_socket(fd), FIONBIO, &mode) != 0)
            {
                set_errno_from_wsa();
                return false;
            }
            return true;
#else
            const int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags < 0)
                return false;
            const int want = on ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK);
            return want == flags || ::fcntl(fd, F_SETFL, want) == 0;
#endif
        }

        bool os_set_int_option(int fd, int opt, int value)
        {
#ifdef _WIN32
            if (::setsockopt(to_socket(fd), SOL_SOCKET, opt,
                             reinterpret_cast<const char *>(&value), sizeof(value)) != 0)
            {
                set_errno_from_wsa();
                return false;
            }
            return true;
#else
            return ::setsockopt(fd, SOL_SOCKET, opt, &value, sizeof(value)) == 0;
#endif
        }

        int os_poll(PollFd *fds, std::size_t count, int timeout_ms)
        {
#ifdef _WIN32
            std::vector<WSAPOLLFD> native(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                native[i].fd = to_socket(fds[i].fd);
                native[i].events = 0;
                if (fds[i].events & kPollIn)
                    native[i].events |= POLLRDNORM;
                if (fds[i].events & kPollOut)
                    native[i].events |= POLLWRNORM;
                native[i].revents = 0;
                fds[i].revents = 0;
            }
            const int rc = ::WSAPoll(native.data(), static_cast<ULONG>(count), timeout_ms);
            if (rc < 0)
            {
                set_errno_from_wsa();
                return -1;
            }
            for (std::size_t i = 0; i < count; ++i)
            {
                const short r = native[i].revents;
                short out = 0;
                if (r & POLLRDNORM)
                    out |= kPollIn;
                if (r & POLLWRNORM)
                    out |= kPollOut;
                if (r & POLLERR)
                    out |= kPollErr;
                if (r & POLLNVAL)
                    out |= kPollInvalid;
                if (r & POLLHUP)
                {
                    // Winsock reports a closed peer as POLLHUP alone; POSIX
                    // adds POLLIN, because the read that follows returns at
                    // once. Give callers the POSIX shape.
                    out |= kPollHup;
                    if (fds[i].events & kPollIn)
                        out |= kPollIn;
                }
                fds[i].revents = out;
            }
            return rc;
#else
            std::vector<pollfd> native(count);
            for (std::size_t i = 0; i < count; ++i)
            {
                native[i].fd = fds[i].fd;
                native[i].events = 0;
                if (fds[i].events & kPollIn)
                    native[i].events |= POLLIN;
                if (fds[i].events & kPollOut)
                    native[i].events |= POLLOUT;
                native[i].revents = 0;
                fds[i].revents = 0;
            }
            const int rc = ::poll(native.data(), static_cast<nfds_t>(count), timeout_ms);
            if (rc < 0)
                return -1;
            for (std::size_t i = 0; i < count; ++i)
            {
                const short r = native[i].revents;
                short out = 0;
                if (r & POLLIN)
                    out |= kPollIn;
                if (r & POLLOUT)
                    out |= kPollOut;
                if (r & POLLERR)
                    out |= kPollErr;
                if (r & POLLHUP)
                    out |= kPollHup;
                if (r & POLLNVAL)
                    out |= kPollInvalid;
                fds[i].revents = out;
            }
            return rc;
#endif
        }

        void os_disable_sigpipe(int fd)
        {
#if defined(SO_NOSIGPIPE)
            int on = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#else
            (void)fd; // Linux: write_frame passes MSG_NOSIGNAL. Windows: no SIGPIPE.
#endif
        }

        void os_ignore_sigpipe()
        {
#ifndef _WIN32
            std::signal(SIGPIPE, SIG_IGN);
#endif
        }

        void os_block_sigpipe_on_this_thread()
        {
#ifndef _WIN32
            sigset_t mask;
            sigemptyset(&mask);
            sigaddset(&mask, SIGPIPE);
            pthread_sigmask(SIG_BLOCK, &mask, nullptr);
#endif
        }

        bool os_socket_pair(int fds[2])
        {
#ifdef _WIN32
            // No socketpair() in Winsock: connect to a listener of our own.
            // The name is unique per call, and the file is gone again before
            // this returns.
            static std::atomic<unsigned> counter{0};
            const std::string path =
                util::temp_dir() + "\\ysp-" + std::to_string(::GetCurrentProcessId()) +
                "-" + std::to_string(counter.fetch_add(1)) + "-" +
                std::to_string(::GetTickCount64() & 0xFFFFFF) + ".sock";
            const int listener = listen_unix(path, 1);
            if (listener < 0)
                return false;
            const int a = connect_unix(path);
            const int b = a >= 0 ? os_accept(listener) : -1;
            const int err = errno;
            os_close(listener);
            os_remove_file(path);
            if (a < 0 || b < 0)
            {
                os_close(a);
                os_close(b);
                errno = err;
                return false;
            }
            fds[0] = a;
            fds[1] = b;
            return true;
#else
            if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0)
                return false;
            ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
            ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
            return true;
#endif
        }

        // The per-user directory yagentd's sockets live in when nothing says
        // otherwise, or "" when this platform has none (then the caller falls
        // back to /tmp). Created owner-only on request.
        std::string os_default_socket_dir(bool create)
        {
#if defined(_WIN32)
            // %LOCALAPPDATA%\Y-agent\run — private to the user by inheritance.
            const std::string dir = util::user_data_dir({"", "", "run"});
            if (create)
                util::make_private_dir(dir);
            return dir;
#else
#if defined(__APPLE__)
            if (const char *home = std::getenv("HOME"); home && *home)
            {
                const std::string dir =
                    std::string(home) + "/Library/Caches/com.ycomm.yagentd";
                if (create)
                    ::mkdir(dir.c_str(), 0700); // best-effort
                return dir;
            }
#else
            (void)create;
#endif
            if (const char *xdg = std::getenv("XDG_RUNTIME_DIR"); xdg && *xdg)
                return xdg;
            return {};
#endif
        }

        // The last resort when there is no per-user directory: /tmp, scoped
        // to the uid so multi-user hosts do not collide.
        std::string os_fallback_socket_path(const std::string &stem)
        {
#ifdef _WIN32
            return util::temp_dir() + "\\" + stem + ".sock";
#else
            return "/tmp/" + stem + "-" + std::to_string(::getuid()) + ".sock";
#endif
        }

        constexpr char kPathSeparator =
#ifdef _WIN32
            '\\';
#else
            '/';
#endif

        // ---- shared by connect_unix / listen_unix ------------------------------

        bool fill_address(sockaddr_un &addr, const std::string &path)
        {
            std::memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            if (path.size() + 1 > sizeof(addr.sun_path))
                return false;
            std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
            return true;
        }

        void describe(std::string *error, const std::string &what, int err)
        {
            if (error)
                *error = what + ": " + std::strerror(err);
        }

        // Read exactly `n` bytes. Returns 1 on a full read, 0 on EOF before the
        // first byte (clean half-close between frames), -1 otherwise. `any_bytes_read`
        // distinguishes the two failure shapes for the caller.
        int read_exact(int fd, std::uint8_t *buf, std::size_t n, bool &any_bytes_read)
        {
            std::size_t off = 0;
            while (off < n)
            {
                const std::ptrdiff_t r = os_read(fd, buf + off, n - off);
                if (r > 0)
                {
                    off += static_cast<std::size_t>(r);
                    any_bytes_read = true;
                    continue;
                }
                if (r == 0)
                    return any_bytes_read ? -1 : 0;
                if (errno == EINTR)
                    continue;
                return -1;
            }
            return 1;
        }

        std::uint32_t decode_len(const std::uint8_t hdr[4])
        {
            return (static_cast<std::uint32_t>(hdr[0]) << 24) |
                   (static_cast<std::uint32_t>(hdr[1]) << 16) |
                   (static_cast<std::uint32_t>(hdr[2]) << 8) |
                   static_cast<std::uint32_t>(hdr[3]);
        }

        void encode_len(std::size_t len, std::uint8_t hdr[4])
        {
            hdr[0] = static_cast<std::uint8_t>((len >> 24) & 0xFF);
            hdr[1] = static_cast<std::uint8_t>((len >> 16) & 0xFF);
            hdr[2] = static_cast<std::uint8_t>((len >> 8) & 0xFF);
            hdr[3] = static_cast<std::uint8_t>(len & 0xFF);
        }
    } // namespace

    // ===========================================================================
    // 2. Sockets
    // ===========================================================================

    bool socket_startup() { return os_startup(); }

    int connect_unix(const std::string &path, std::string *error)
    {
        const int fd = os_socket();
        if (fd < 0)
        {
            const int err = errno;
            describe(error, "socket()", err);
            errno = err;
            return -1;
        }

        sockaddr_un addr;
        if (!fill_address(addr, path))
        {
            os_close(fd);
            if (error)
                *error = "socket path too long: " + path;
            errno = ENAMETOOLONG;
            return -1;
        }

        if (os_connect(fd, addr, path) != 0)
        {
            const int err = errno;
            os_close(fd);
            describe(error, "connect(" + path + ")", err);
            errno = err; // callers word their own message from it
            return -1;
        }
        return fd;
    }

    int listen_unix(const std::string &path, int backlog, std::string *error)
    {
        const int fd = os_socket();
        if (fd < 0)
        {
            const int err = errno;
            describe(error, "socket()", err);
            errno = err;
            return -1;
        }

        // Stale socket from a prior crashed daemon — remove before binding.
        os_remove_file(path);

        sockaddr_un addr;
        if (!fill_address(addr, path))
        {
            os_close(fd);
            if (error)
                *error = "socket path too long: " + path;
            errno = ENAMETOOLONG;
            return -1;
        }

        if (os_bind(fd, addr) != 0)
        {
            const int err = errno;
            os_close(fd);
            describe(error, "bind(" + path + ")", err);
            errno = err;
            return -1;
        }
        os_restrict_socket_file(path);

        if (os_listen(fd, backlog) != 0)
        {
            const int err = errno;
            os_close(fd);
            os_remove_file(path);
            describe(error, "listen()", err);
            errno = err;
            return -1;
        }
        return fd;
    }

    int accept_socket(int listen_fd) { return os_accept(listen_fd); }

    void shutdown_socket(int fd) { os_shutdown(fd); }

    void close_socket(int fd) { os_close(fd); }

    bool remove_socket_file(const std::string &path) { return os_remove_file(path); }

    bool socket_file_exists(const std::string &path) { return os_file_exists(path); }

    bool socket_pair(int fds[2])
    {
        fds[0] = fds[1] = -1;
        return os_socket_pair(fds);
    }

    std::ptrdiff_t read_some(int fd, void *buf, std::size_t len)
    {
        return os_read(fd, buf, len);
    }

    std::ptrdiff_t send_some(int fd, const void *buf, std::size_t len)
    {
        return os_send(fd, buf, len);
    }

    std::ptrdiff_t write_some(int fd, const void *buf, std::size_t len)
    {
        return os_write(fd, buf, len);
    }

    bool set_recv_timeout(int fd, std::chrono::milliseconds timeout)
    {
        return os_set_timeout(fd, SO_RCVTIMEO,
                              std::max<std::int64_t>(0, timeout.count()) * 1000);
    }

    bool set_send_timeout(int fd, std::chrono::milliseconds timeout)
    {
        return os_set_timeout(fd, SO_SNDTIMEO,
                              std::max<std::int64_t>(0, timeout.count()) * 1000);
    }

    bool set_nonblocking(int fd, bool on) { return os_set_nonblocking(fd, on); }

    bool set_send_buffer(int fd, int bytes)
    {
        return os_set_int_option(fd, SO_SNDBUF, bytes);
    }

    int poll_sockets(PollFd *fds, std::size_t count, int timeout_ms)
    {
        return os_poll(fds, count, timeout_ms);
    }

    // ===========================================================================
    // 3. Framing
    // ===========================================================================

    // ---------------------------------------------------------------------------
    // Reading
    // ---------------------------------------------------------------------------

    int read_frame(int fd, std::vector<std::uint8_t> &out, std::uint32_t max_len)
    {
        std::uint8_t hdr[4];
        bool any = false;
        int rc = read_exact(fd, hdr, sizeof(hdr), any);
        if (rc <= 0)
        {
            // Losing the header halfway is a broken stream, not a timeout. Report
            // it as EPROTO so a caller with SO_RCVTIMEO does not mistake it for
            // an idle tick and keep reading from a desynchronized socket.
            if (rc < 0 && any)
                errno = EPROTO;
            return rc;
        }

        // Rejected BEFORE allocating `out`, so a buggy or hostile peer cannot
        // force a multi-megabyte allocation by lying about the length.
        const std::uint32_t len = decode_len(hdr);
        if (len == 0 || len > max_len)
        {
            errno = EPROTO;
            return -1;
        }

        out.assign(len, 0);
        bool any2 = false;
        rc = read_exact(fd, out.data(), len, any2);
        if (rc != 1)
        {
            errno = EPROTO;
            return -1;
        }
        return 1;
    }

    void FrameReader::reset()
    {
        hdr_off_ = 0;
        payload_.clear();
        payload_off_ = 0;
    }

    int FrameReader::read(int fd, std::vector<std::uint8_t> &out)
    {
        out.clear();

        while (hdr_off_ < sizeof(hdr_))
        {
            const std::ptrdiff_t r =
                os_read(fd, hdr_ + hdr_off_, sizeof(hdr_) - hdr_off_);
            if (r > 0)
            {
                hdr_off_ += static_cast<std::size_t>(r);
                continue;
            }
            if (r == 0)
            {
                const bool was_partial = partial();
                reset();
                if (was_partial)
                    errno = EPROTO;
                return was_partial ? -1 : 0;
            }
            if (errno == EINTR)
                continue;
            // EAGAIN/EWOULDBLOCK falls through here with state retained: the
            // caller sends its heartbeat and calls read() again, resuming at
            // hdr_off_. Any other errno is a real error; either way the caller
            // distinguishes them, and reset() is its job via reset()/reconnect.
            return -1;
        }

        if (payload_.empty())
        {
            const std::uint32_t len = decode_len(hdr_);
            if (len == 0 || len > max_len_)
            {
                reset();
                errno = EMSGSIZE;
                return -1;
            }
            payload_.assign(len, 0);
            payload_off_ = 0;
        }

        while (payload_off_ < payload_.size())
        {
            const std::ptrdiff_t r = os_read(fd, payload_.data() + payload_off_,
                                             payload_.size() - payload_off_);
            if (r > 0)
            {
                payload_off_ += static_cast<std::size_t>(r);
                continue;
            }
            if (r == 0)
            {
                reset();
                errno = EPROTO;
                return -1;
            }
            if (errno == EINTR)
                continue;
            return -1;
        }

        out = std::move(payload_);
        reset();
        return 1;
    }

    // ---------------------------------------------------------------------------
    // Writing
    // ---------------------------------------------------------------------------

    bool write_frame(int fd, const std::vector<std::uint8_t> &payload)
    {
        std::uint8_t hdr[4];
        encode_len(payload.size(), hdr);

        auto write_all = [&](const std::uint8_t *p, std::size_t n) -> bool
        {
            std::size_t off = 0;
            while (off < n)
            {
                const std::ptrdiff_t w = os_send(fd, p + off, n - off);
                if (w >= 0)
                {
                    off += static_cast<std::size_t>(w);
                    continue;
                }
                if (errno == EINTR)
                    continue;
                return false;
            }
            return true;
        };

        if (!write_all(hdr, sizeof(hdr)))
            return false;
        if (payload.empty())
            return true;
        return write_all(payload.data(), payload.size());
    }

    bool write_frame_with_timeout(int fd, const std::vector<std::uint8_t> &payload,
                                  std::chrono::milliseconds timeout)
    {
        if (timeout.count() <= 0)
            timeout = std::chrono::milliseconds(1);
        const auto deadline = std::chrono::steady_clock::now() + timeout;

        // The bound comes from SO_SNDTIMEO, set to the time left before each
        // send(). MSG_DONTWAIT is not enough: macOS blocks a Unix-socket
        // send() on a full buffer whatever that flag says, and Windows has
        // no such flag. The option belongs to the socket, so the caller's
        // value is put back afterwards.
        std::int64_t saved_us = 0;
        const bool have_saved = os_get_timeout(fd, SO_SNDTIMEO, saved_us);

        std::uint8_t hdr[4];
        encode_len(payload.size(), hdr);

        // False with errno EAGAIN once the time is up, or setsockopt's errno.
        auto limit_send = [&]() -> bool
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
            {
                errno = EAGAIN;
                return false;
            }
            const auto left =
                std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
            // 0 would mean "no limit".
            return os_set_timeout(fd, SO_SNDTIMEO, std::max<std::int64_t>(left, 1));
        };

        auto wait_writable = [&]() -> bool
        {
            while (true)
            {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                {
                    errno = EAGAIN;
                    return false;
                }
                const auto remaining =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - now);
                PollFd pfd;
                pfd.fd = fd;
                pfd.events = kPollOut;
                const int ms = static_cast<int>(
                    std::max<long long>(1, remaining.count()));
                const int rc = os_poll(&pfd, 1, ms);
                if (rc > 0)
                    return (pfd.revents & kPollOut) != 0;
                if (rc == 0)
                {
                    errno = EAGAIN;
                    return false;
                }
                if (errno == EINTR)
                    continue;
                return false;
            }
        };

        auto write_all = [&](const std::uint8_t *p, std::size_t n) -> bool
        {
            std::size_t off = 0;
            while (off < n)
            {
                if (!limit_send())
                    return false;
                bool kernel_timeout = false;
                const std::ptrdiff_t w = os_send(fd, p + off, n - off, &kernel_timeout);
                if (w > 0)
                {
                    off += static_cast<std::size_t>(w);
                    continue;
                }
                if (w == 0)
                {
                    errno = EPIPE;
                    return false;
                }
                if (errno == EINTR)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    // A blocking socket only says this once the time is up;
                    // a non-blocking one says it whenever it is full. On
                    // Windows the system's own timeout may leave part of
                    // this send queued, so that case never sends again.
                    if (kernel_timeout)
                        return false;
                    if (!wait_writable())
                        return false;
                    continue;
                }
                return false;
            }
            return true;
        };

        const bool ok = write_all(hdr, sizeof(hdr)) &&
                        (payload.empty() || write_all(payload.data(), payload.size()));
        const int saved_errno = errno;
        if (have_saved)
            os_set_timeout(fd, SO_SNDTIMEO, saved_us);
        errno = saved_errno;
        return ok;
    }

    void disable_sigpipe(int fd) { os_disable_sigpipe(fd); }

    void ignore_sigpipe() { os_ignore_sigpipe(); }

    void block_sigpipe_on_this_thread() { os_block_sigpipe_on_this_thread(); }

    // ===========================================================================
    // 4. Socket location
    // ===========================================================================

    std::string default_socket_path_for(const std::string &stem, bool create_parent)
    {
        const std::string dir = os_default_socket_dir(create_parent);
        if (!dir.empty())
            return dir + kPathSeparator + stem + ".sock";
        return os_fallback_socket_path(stem);
    }

    std::string default_socket_path(bool create_parent)
    {
        if (const char *p = std::getenv("YAGENTD_PLUGIN_SOCKET"); p && *p)
        {
            return p;
        }
        return default_socket_path_for("yagentd-plugins", create_parent);
    }
} // namespace agent::plugin::ipc
