// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Plugin IPC transport: sockets, length-prefix framing, socket location.
//
// This is the second stable surface of the Y Agent plugin SDK. `plugin_proto`
// says what a frame *means*; this file says how a frame gets on and off the
// Unix-domain socket:
//
//     [u32 BE: payload_length] [payload: CBOR map]
//
// Semantics are bit-for-bit identical to the daemon's own agent::ipc
// framing, because the daemon is on the other end of every socket a plugin
// opens. That is the whole reason this lives in the SDK: it used to be
// copied into each plugin, the copies diverged, and only one of them ever
// got the fix for a timeout landing mid-frame (see FrameReader below).
//
// It is also where the operating-system differences of the transport are
// written down once (the "Sockets" section): macOS, Linux and Windows all use
// an AF_UNIX stream socket, but opening one, bounding a read, waking a
// blocked thread and reporting an error differ. Code written against the
// helpers here needs no #ifdef of its own.
//
// Dependencies: the C++20 standard library and the system's own socket API —
// POSIX (<sys/socket.h>, <poll.h>, <unistd.h>) or Winsock 2 (link ws2_32).
// Nothing else — no curl, no JSON, no daemon headers — so a plugin can
// compile this straight out of the release archive.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace agent::plugin::ipc
{
    // Hard per-frame ceiling. Restated here so this header stands alone — a
    // transport-only consumer need not include plugin_proto.h — and pinned to
    // agent::plugin::kMaxFrameBytes by a static_assert in plugin_ipc.cpp, so the
    // two can never drift.
    inline constexpr std::uint32_t kMaxFrameBytes = 10u * 1024u * 1024u;
    // The ceiling on a connection that negotiated media/1 (plugin_proto.h);
    // pinned the same way.
    inline constexpr std::uint32_t kMaxMediaFrameBytes = 16u * 1024u * 1024u;

    // ---------------------------------------------------------------------------
    // Sockets
    // ---------------------------------------------------------------------------
    //
    // One vocabulary for the AF_UNIX stream socket on every platform.
    //
    //   * A socket is an `int` everywhere. On Windows it carries a Winsock
    //     SOCKET (kernel handles fit in 32 bits); -1 is "no socket". Pass it
    //     only to the functions in this file, or cast it back to SOCKET.
    //   * Failures are reported through `errno` everywhere. On Windows each
    //     helper translates WSAGetLastError() to the matching <cerrno> value,
    //     so `errno == EAGAIN` and std::strerror(errno) mean what they mean on
    //     macOS and Linux.
    //   * Sockets made here are never inherited by child processes.

    // Winsock start-up (WSAStartup). A no-op on macOS and Linux. Every helper
    // below that creates a socket calls it, so call it yourself only before
    // using the Winsock API directly. Thread-safe; safe to call repeatedly.
    bool socket_startup();

    // Connect to the AF_UNIX stream socket at `path`. Returns the socket, or
    // -1 with errno set:
    //   ENOENT        nothing is at `path` (the daemon is not running)
    //   ECONNREFUSED  a socket file is there but nobody listens on it
    //   EACCES        the socket belongs to another account
    //   ENAMETOOLONG  `path` does not fit sockaddr_un (about 100 bytes)
    // `error`, when given, receives one line naming the step that failed —
    // "connect(<path>): <reason>" — ready for a log.
    int connect_unix(const std::string &path, std::string *error = nullptr);

    // Create, bind and listen on an AF_UNIX stream socket at `path`. A stale
    // socket file left by a previous run is removed first, and the new one is
    // restricted to its owner (mode 0600; on Windows the directory's ACL
    // decides, as it does for every file there). Returns the listening
    // socket, or -1 with errno set and `error` filled like connect_unix.
    int listen_unix(const std::string &path, int backlog = 8,
                    std::string *error = nullptr);

    // accept(2) on a listening socket. Returns the connection, or -1 with
    // errno set — EINTR is returned, not retried, so the caller's loop can
    // re-check its own stop flag.
    int accept_socket(int listen_fd);

    // Shut both directions of `fd` down AND wake every thread blocked on it in
    // read_some / send_some / write_some / accept_socket / poll_sockets (and
    // so in read_frame, FrameReader::read and write_frame). The woken call
    // fails or reports end-of-stream; later calls fail at once. The socket
    // stays open: follow up with close_socket once no thread uses it.
    //
    // This is how one thread stops another that is blocked on a socket. Plain
    // shutdown(2) does that on macOS and Linux but not on Windows, where a
    // pending call has to be cancelled as well — hence the helper.
    void shutdown_socket(int fd);

    // close(2) / closesocket. Ignores fd < 0.
    void close_socket(int fd);

    // Remove a socket file / test for one. Use these rather than
    // std::filesystem: on Windows a socket file is a reparse point, and
    // std::filesystem::exists() reports an error for it instead of true.
    bool remove_socket_file(const std::string &path);
    bool socket_file_exists(const std::string &path);

    // A connected pair of stream sockets, like socketpair(2): bytes written to
    // one are read from the other. Windows has no socketpair; there the pair is
    // made through a short-lived listening socket in the temp directory.
    // Returns false with errno set.
    bool socket_pair(int fds[2]);

    // Byte I/O. Each returns the number of bytes transferred (> 0), 0 at end
    // of stream (read only), or -1 with errno set.
    //
    //   read_some   read(2) on macOS/Linux (so it also reads a pipe); recv on
    //               Windows. A receive timeout (set_recv_timeout) ends the
    //               call with errno EAGAIN and consumes nothing.
    //   send_some   send(2) with MSG_NOSIGNAL where it exists: a peer that has
    //               gone away is an error (EPIPE), never a SIGPIPE.
    //   write_some  write(2) on macOS/Linux — any descriptor, and subject to
    //               SIGPIPE; identical to send_some on Windows.
    //
    // On Windows a call cancelled by shutdown_socket fails with ECANCELED
    // (there are no signals, so EINTR never means "try again" there).
    std::ptrdiff_t read_some(int fd, void *buf, std::size_t len);
    std::ptrdiff_t send_some(int fd, const void *buf, std::size_t len);
    std::ptrdiff_t write_some(int fd, const void *buf, std::size_t len);

    // SO_RCVTIMEO / SO_SNDTIMEO. Zero (or negative) removes the limit. A read
    // that times out fails with errno EAGAIN (== EWOULDBLOCK where they are one
    // value; test for both, as the template plugin does) and loses no bytes —
    // on Windows the wait is done before the read for exactly that reason. A
    // send that times out may have written part of its data: treat the
    // connection as lost.
    bool set_recv_timeout(int fd, std::chrono::milliseconds timeout);
    bool set_send_timeout(int fd, std::chrono::milliseconds timeout);

    // O_NONBLOCK / FIONBIO.
    bool set_nonblocking(int fd, bool on);

    // SO_SNDBUF, best-effort (the system may round or cap it).
    bool set_send_buffer(int fd, int bytes);

    // poll(2) over sockets. `events` / `revents` are bit sets of the kPoll*
    // values below (not the system's POLL* numbers, which differ on Windows).
    // Returns the number of entries with a non-zero `revents`, 0 on timeout,
    // -1 with errno set (EINTR included). timeout_ms < 0 waits indefinitely.
    //
    // A peer that closed reports kPollIn | kPollHup on every platform, so
    // "readable" always covers "read will return end-of-stream".
    inline constexpr short kPollIn = 0x01;
    inline constexpr short kPollOut = 0x04;
    inline constexpr short kPollErr = 0x08;
    inline constexpr short kPollHup = 0x10;
    inline constexpr short kPollInvalid = 0x20;
    struct PollFd
    {
        int fd = -1;
        short events = 0;
        short revents = 0;
    };
    int poll_sockets(PollFd *fds, std::size_t count, int timeout_ms);

    // ---------------------------------------------------------------------------
    // Reading
    // ---------------------------------------------------------------------------

    // Stateless frame read. Returns:
    //    1 — a full frame was read into `out`
    //    0 — clean EOF before the first byte (peer closed between frames)
    //   -1 — I/O error, malformed length, or EOF mid-frame; errno is set to
    //        EPROTO for protocol-level failures so a caller that also sets
    //        a receive timeout can tell "timed out with nothing pending"
    //        (EAGAIN, only possible before the first byte) from "the stream
    //        is broken".
    //
    // Use this only on blocking sockets, or on a socket whose read timeout you
    // are willing to treat as fatal. If the socket has a receive timeout and
    // you want to keep the connection across a timeout, use FrameReader.
    //
    // `max_len` is the frame ceiling: kMaxFrameBytes, or kMaxMediaFrameBytes
    // once the connection negotiated media/1.
    int read_frame(int fd, std::vector<std::uint8_t> &out,
                   std::uint32_t max_len = kMaxFrameBytes);

    // Stateful frame read for sockets with a receive timeout.
    //
    // The common plugin pattern is a read timeout equal to the heartbeat
    // interval, where a timeout means "nothing to read, send a heartbeat". With
    // the stateless read_frame that is only safe while the timeout lands on a
    // frame boundary: a timeout *mid-frame* discards the bytes already consumed
    // and desynchronizes the stream. FrameReader retains the partial header and
    // partial payload, so the next call resumes where the last one stopped.
    //
    // Return values match read_frame. A -1 with errno EAGAIN/EWOULDBLOCK (the
    // receive timeout) keeps the partial frame: call read() again to resume.
    // Any other -1 means the stream is unusable and the reader has reset
    // itself — EMSGSIZE for a length of 0 or over the ceiling, EPROTO for an
    // EOF mid-frame, or the socket's own error — so reconnect.
    class FrameReader
    {
    public:
        int read(int fd, std::vector<std::uint8_t> &out);
        void reset();

        // True when bytes of a frame have been consumed but the frame is not yet
        // complete — i.e. a timeout right now would be mid-frame. Useful for
        // logging; correctness does not depend on it.
        bool partial() const { return hdr_off_ > 0 || !payload_.empty(); }

        // The frame ceiling (kMaxFrameBytes until media/1 is negotiated).
        void set_max_frame_bytes(std::uint32_t max_len) { max_len_ = max_len; }

    private:
        std::uint32_t max_len_ = kMaxFrameBytes;
        std::uint8_t hdr_[4] = {};
        std::size_t hdr_off_ = 0;
        std::vector<std::uint8_t> payload_;
        std::size_t payload_off_ = 0;
    };

    // ---------------------------------------------------------------------------
    // Writing
    // ---------------------------------------------------------------------------

    // Emits the 4-byte big-endian length prefix followed by `payload`. Returns
    // false on any short or failed write — the caller must treat that as
    // connection-lost. Uses send_some, so a closed peer surfaces as an error
    // (EPIPE) rather than a SIGPIPE on Linux and Windows; pair with
    // disable_sigpipe(fd) on macOS, where MSG_NOSIGNAL may not exist.
    bool write_frame(int fd, const std::vector<std::uint8_t> &payload);

    // Bounded variant: the whole frame must be written within `timeout`.
    // Returns false on timeout (errno EAGAIN) or I/O failure; after a false
    // the frame may be half written, so treat the connection as lost. Use it
    // where a wedged peer must not block a writer indefinitely. Works on
    // blocking and non-blocking sockets: it sets SO_SNDTIMEO for the
    // duration of the call and restores the previous value, so serialise
    // writers on the fd (which framing requires anyway).
    bool write_frame_with_timeout(int fd, const std::vector<std::uint8_t> &payload,
                                  std::chrono::milliseconds timeout);

    // Per-socket SIGPIPE suppression. macOS: setsockopt(SO_NOSIGPIPE), so a
    // write to a half-closed peer returns EPIPE instead of raising SIGPIPE.
    // Linux: no-op, because write_frame passes MSG_NOSIGNAL directly. Windows:
    // no-op, there is no SIGPIPE. Call once after connecting or accepting;
    // safe to call repeatedly.
    void disable_sigpipe(int fd);

    // The two coarser forms, for code that writes with write(2) — write_some,
    // or a library it does not control — and so cannot pass MSG_NOSIGNAL:
    //
    //   ignore_sigpipe()                 SIGPIPE is ignored by the whole
    //                                    process (signal(SIGPIPE, SIG_IGN)).
    //   block_sigpipe_on_this_thread()   SIGPIPE is never delivered to the
    //                                    calling thread (pthread_sigmask),
    //                                    whatever the process disposition is.
    //
    // Either way the write fails with EPIPE instead. Both do nothing on
    // Windows, which has no SIGPIPE.
    void ignore_sigpipe();
    void block_sigpipe_on_this_thread();

    // ---------------------------------------------------------------------------
    // Socket location
    // ---------------------------------------------------------------------------

    // Where a plugin should look for yagentd's plugin socket, in order:
    //
    //   1. $YAGENTD_PLUGIN_SOCKET, if set and non-empty
    //   2. macOS:   $HOME/Library/Caches/com.ycomm.yagentd/yagentd-plugins.sock
    //      Windows: %LOCALAPPDATA%\Y-agent\run\yagentd-plugins.sock
    //   3. $XDG_RUNTIME_DIR/yagentd-plugins.sock, if set and non-empty
    //   4. /tmp/yagentd-plugins-<uid>.sock
    //
    // System installs override this with YAGENTD_PLUGIN_SOCKET pointing into
    // /run/<service>/ (Linux: systemd's PrivateTmp=true hides a /tmp socket
    // from other units) or into
    // %ProgramData%\Y-agent\run\ (Windows services).
    //
    // `create_parent` is for the daemon, which owns the directory in case 2 and
    // creates it (owner-only) before binding. Plugins pass false (the default):
    // the directory is not theirs to create, and a missing one means the daemon
    // is not running.
    std::string default_socket_path(bool create_parent = false);

    // The same resolution for any of yagentd's sockets, without the
    // environment override: `stem` is the file name without ".sock" —
    // "yagentd-plugins" for the plugin socket, "yagentd" for the CLI socket.
    std::string default_socket_path_for(const std::string &stem,
                                        bool create_parent = false);

} // namespace agent::plugin::ipc
