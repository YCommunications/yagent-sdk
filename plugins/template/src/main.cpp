// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-template — minimal Y Agent plugin in C++.
//
// This file is the entire plugin loop. Read it once, top to bottom, and
// you'll know everything the Y Agent plugin protocol asks of you:
//
//   1. Connect to the daemon's Unix-domain plugin socket.
//   2. Send Register with your plugin_id + token + skill descriptors.
//   3. Wait for RegisterAck (or Error).
//   4. Loop: read a frame, dispatch by Kind.
//      - On Deliver: call handle_skill(), send a ReplyText.
//      - On idle (no frame within heartbeat_interval): send a Heartbeat.
//      - On DeliverCancel / BindNotice / UnbindNotice: log and continue.
//      - On Error: log and continue (or break if it's fatal for you).
//   5. On socket EOF: reconnect with exponential backoff.
//   6. On SIGINT/SIGTERM (Windows: Ctrl+C, or the service being stopped):
//      send Unregister, close, exit cleanly.
//
// The same source builds on macOS, Linux and Windows. Everything that differs
// between them — opening the socket, read timeouts, the stop request — is in
// the SDK (agent/plugin_ipc.h, agent/plugin_util.h), so there is no #ifdef
// here and there should be none in your plugin either.
//
// To turn this into your own plugin:
//
//   * Change `Config::plugin_id` and `Config::skill_name`.
//   * Replace the body of handle_skill() with your real logic.
//   * That's it.
//
// What this template intentionally omits (see plugins/llm_bridge in the SDK
// package for a production-grade example):
//
//   * Per-session conversation state.
//   * Long-running cancellable work (DeliverCancel honours the message
//     id but doesn't interrupt a running handler — your handler runs to
//     completion inline on the read loop).
//   * Strict ReplyAck tracking (we fire-and-forget and trust the daemon).
//   * Multi-skill dispatch (we register one skill; add more in
//     skill_descriptors() and branch on `d.command_name` in handle_skill()).
//
// Build (macOS, Linux):
//     cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
//     cmake --build build -j
// Build (Windows — Visual Studio's C++ tools; -A ARM64 for an arm64 binary):
//     cmake -S . -B build -A x64
//     cmake --build build --config Release
//
// Provision + run:
//     yagent plugin register y-template --desc "minimal plugin"
//     ./build/y-template --token <base64-token-from-yagent>
//     (Windows: build\Release\y-template.exe --token <...>)

#include "agent/plugin_ipc.h"
#include "agent/plugin_proto.h"
#include "agent/plugin_util.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>

namespace plug = agent::plugin;
namespace ipc = agent::plugin::ipc;
namespace util = agent::plugin::util;

// =============================================================================
// Section 1 — Configuration
// =============================================================================

struct Config
{
    std::string socket_path;
    std::string plugin_id = "y-template";
    std::string plugin_token; // base64 from `yagent plugin register`
    std::string sdk_name = "y-template";
    std::string sdk_version = agent::plugin::kSdkVersion;

    // One skill is enough for a hello-world plugin. Add more if you like:
    // every additional Skill descriptor in skill_descriptors() will route
    // its `/<name>` slash-command to handle_skill().
    std::string skill_name = "skeleton";
    std::string skill_description = "Echo back whatever args you pass.";
    std::string skill_args_help = "Usage: /skeleton <text>";
};

// =============================================================================
// Section 2 — User code: implement your skill here
// =============================================================================

// Called once per inbound Deliver. Return the text you want sent back to
// the peer as a ReplyText. Returning an empty string still sends an empty
// reply (which the peer will see as a blank message); use a placeholder
// like "(no reply)" if you want something visible.
//
// `d.command_name` is the slash name without the '/' (e.g. "skeleton" for
// "/skeleton hello"). `d.command_args` is everything after the first
// whitespace. `d.text` is the raw body the peer typed.
std::string handle_skill(const plug::DeliverEvent &d)
{
    if (d.command_args.empty())
    {
        return std::string("Usage: /") + d.command_name + " <text>";
    }
    return d.command_args;
}

// =============================================================================
// Section 3 — Length-prefixed framing on the socket
// =============================================================================
//
// Wire format (PLUGIN_PROTOCOL.md §2):
//     [u32 BE length] [CBOR map of length bytes]
//
// You do not have to write this yourself: agent/plugin_ipc.h is part of the
// SDK and ships next to the codec. Use it. The daemon is on the other end of
// this socket and the two implementations have to agree byte for byte,
// including the awkward parts — SIGPIPE on a half-closed peer, a read
// timeout that lands in the middle of a frame (see FrameReader below), and
// the ways Winsock differs from POSIX sockets.
//
// All that is left here is the pairing of encode/decode with read/write.

namespace
{
    // Serialises writes from the read loop (Deliver→Reply) and the heartbeat
    // path. Encode happens outside the lock — only the write(2) is critical.
    std::mutex g_write_mu;

    bool send_frame(int fd, const plug::Frame &f)
    {
        auto bytes = plug::encode(f);
        if (bytes.size() > plug::kMaxFrameBytes)
        {
            std::cerr << "[template] refusing to send oversize frame ("
                      << bytes.size() << " bytes)\n";
            return false;
        }
        std::lock_guard<std::mutex> lk(g_write_mu);
        return ipc::write_frame(fd, bytes);
    }

    // Returns:
    //    1 — a frame was decoded into `out` (possibly of a kind this build does
    //        not know: decode() passes those up, and the caller ignores them)
    //    0 — clean EOF at a frame boundary (daemon closed between frames)
    //   -1 — I/O error, timeout (errno EAGAIN/EWOULDBLOCK), or a frame that
    //        would not decode (errno EPROTO)
    //
    // `reader` must outlive the read loop it serves: with a receive timeout set, a
    // timeout can land mid-frame, and the reader is what keeps the bytes already
    // consumed instead of desynchronizing the stream.
    int recv_frame(ipc::FrameReader &reader, int fd, plug::Frame &out)
    {
        std::vector<std::uint8_t> body;
        const int rc = reader.read(fd, body);
        if (rc <= 0)
            return rc;
        auto f = plug::decode(body.data(), body.size());
        if (!f)
        {
            // Set errno ourselves: whatever an earlier call left there (an
            // EAGAIN from the last idle read) would read as "send a heartbeat".
            errno = EPROTO;
            return -1;
        }
        out = std::move(*f);
        return 1;
    }

} // namespace

// =============================================================================
// Section 4 — Connect, send Register, wait for RegisterAck
// =============================================================================

namespace
{

    std::vector<plug::Skill> skill_descriptors(const Config &cfg)
    {
        plug::Skill s;
        s.name = cfg.skill_name;
        s.description = cfg.skill_description;
        s.args_help = cfg.skill_args_help;
        s.needs_text = true;
        return {std::move(s)};
    }

    // Returns the connected fd on success, -1 on any failure (socket error,
    // daemon refusal, malformed handshake). Caller closes the fd. Frames the
    // daemon sent before its RegisterAck are left in `early`, for the read
    // loop to handle first.
    int connect_and_register(const Config &cfg, std::vector<plug::Frame> &early)
    {
        // An AF_UNIX stream socket on every platform. `why` names the step that
        // failed: "connect(<path>): No such file or directory" means the daemon
        // is not running (or listens somewhere else).
        std::string why;
        const int fd = ipc::connect_unix(cfg.socket_path, &why);
        if (fd < 0)
        {
            std::cerr << "[template] " << why << "\n";
            return -1;
        }

        // Without this, a write to a daemon that has already gone away kills the
        // process with SIGPIPE instead of returning EPIPE. No-op on Linux, where
        // write_frame passes MSG_NOSIGNAL, and on Windows, which has no SIGPIPE.
        ipc::disable_sigpipe(fd);

        // Build + send Register.
        plug::Frame reg;
        reg.kind = plug::Kind::Register;
        reg.correlation_id = 1;
        plug::RegisterRequest body;
        body.plugin_id = cfg.plugin_id;
        body.plugin_token = cfg.plugin_token;
        body.protocol_v = plug::kProtocolVersion;
        body.sdk_name = cfg.sdk_name;
        body.sdk_version = cfg.sdk_version;
        body.skills = skill_descriptors(cfg);
        reg.payload = std::move(body);

        if (!send_frame(fd, reg))
        {
            std::cerr << "[template] send Register failed\n";
            ipc::close_socket(fd);
            return -1;
        }

        // Wait up to 5 s for the daemon to ack. A healthy daemon replies in
        // single-digit milliseconds; this timeout only matters if the daemon
        // is wedged. The daemon installs the connection just before it writes
        // the ack, so a Deliver (or a BindNotice) can arrive first: keep those.
        ipc::set_recv_timeout(fd, std::chrono::seconds(5));

        plug::Frame ack;
        ipc::FrameReader reader;
        early.clear();
        while (true)
        {
            const int rc = recv_frame(reader, fd, ack);
            if (rc <= 0 || early.size() >= 64)
            {
                std::cerr << "[template] no RegisterAck (rc=" << rc << ")\n";
                ipc::close_socket(fd);
                return -1;
            }
            if (ack.kind == plug::Kind::RegisterAck || ack.kind == plug::Kind::Error)
                break;
            early.push_back(std::move(ack));
        }
        if (ack.kind == plug::Kind::Error)
        {
            if (const auto *e = std::get_if<plug::ErrorResponse>(&ack.payload))
            {
                std::cerr << "[template] daemon rejected Register: code="
                          << e->code << " message=" << e->message << "\n";
            }
            else
            {
                std::cerr << "[template] daemon rejected Register (no body)\n";
            }
            ipc::close_socket(fd);
            return -1;
        }
        if (ack.kind != plug::Kind::RegisterAck)
        {
            std::cerr << "[template] expected RegisterAck, got kind=0x"
                      << std::hex << static_cast<int>(ack.kind) << std::dec << "\n";
            ipc::close_socket(fd);
            return -1;
        }
        if (const auto *a = std::get_if<plug::RegisterAck>(&ack.payload))
        {
            std::cerr << "[template] registered with daemon " << a->agent_version
                      << " (plugin_id=" << a->plugin_id
                      << ", " << a->bound_sessions.size() << " bound sessions)\n";
        }
        return fd;
    }

} // namespace

// =============================================================================
// Section 5 — Main read loop (heartbeats + dispatch)
// =============================================================================
//
// Heartbeat strategy mirrors PLUGIN_PROTOCOL.md §5:
//   * Send Heartbeat every 15 s.
//   * The daemon drops the socket after 60 s of silence — we keep ours
//     well under that.
// Implementation: a 15 s receive timeout. When recv_frame returns -1 with
// errno=EAGAIN/EWOULDBLOCK, it means the read timed out → emit Heartbeat
// and loop. Any other failure is a real socket error.
//
// The loop also ends once a stop was requested (util::stop_requested()):
// Ctrl+C, SIGTERM, or — on Windows — the console closing or the service being
// stopped. It is noticed at the next frame or the next timeout.

namespace
{

    void run_session(int fd, std::vector<plug::Frame> early)
    {
        ipc::set_recv_timeout(fd, std::chrono::seconds(15));
        std::uint64_t corr = 100;
        ipc::FrameReader reader;

        while (!util::stop_requested())
        {
            plug::Frame f;
            int rc = 1;
            if (!early.empty()) // what came before the RegisterAck goes first
            {
                f = std::move(early.front());
                early.erase(early.begin());
            }
            else
                rc = recv_frame(reader, fd, f);
            if (rc == 0)
            {
                std::cerr << "[template] daemon closed connection\n";
                return;
            }
            if (rc < 0)
            {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    plug::Frame hb;
                    hb.kind = plug::Kind::Heartbeat;
                    hb.correlation_id = ++corr;
                    hb.payload = plug::HeartbeatRequest{};
                    if (!send_frame(fd, hb))
                    {
                        std::cerr << "[template] heartbeat write failed\n";
                        return;
                    }
                    continue;
                }
                std::cerr << "[template] read error: " << std::strerror(errno) << "\n";
                return;
            }

            switch (f.kind)
            {
            case plug::Kind::HeartbeatAck:
                // Informational; nothing to do.
                break;

            case plug::Kind::ReplyAck:
                // This template does not maintain pending-reply state.
                // A production plugin might key on f.correlation_id
                // here to commit assistant-side state.
                break;

            case plug::Kind::Deliver:
            {
                const auto *d = std::get_if<plug::DeliverEvent>(&f.payload);
                if (!d)
                    break;
                std::string reply_text = handle_skill(*d);

                // Enforce the per-reply size cap before the daemon does.
                if (reply_text.size() > plug::kMaxMessageBytes)
                {
                    static constexpr const char *kSuffix =
                        "\n\n[output truncated]";
                    std::size_t budget =
                        plug::kMaxMessageBytes - std::strlen(kSuffix);
                    // Cut at a character boundary: the text must stay UTF-8.
                    while (budget > 0 &&
                           (static_cast<unsigned char>(reply_text[budget]) & 0xC0) == 0x80)
                        --budget;
                    reply_text.resize(budget);
                    reply_text.append(kSuffix);
                }

                plug::Frame reply;
                reply.kind = plug::Kind::ReplyText;
                reply.correlation_id = ++corr;
                plug::ReplyTextRequest body;
                body.message_id = d->message_id;
                body.session_id = d->session_id;
                body.text = std::move(reply_text);
                reply.payload = std::move(body);
                (void)send_frame(fd, reply);
                break;
            }

            case plug::Kind::DeliverCancel:
            {
                if (const auto *c =
                        std::get_if<plug::DeliverCancelEvent>(&f.payload))
                {
                    std::cerr << "[template] DeliverCancel message_id="
                              << c->message_id
                              << " reason=" << c->reason << "\n";
                }
                // Because handle_skill() runs inline on this thread,
                // there is no in-flight work to cancel from here. A
                // longer-running plugin should map message_id → future
                // and cancel here.
                break;
            }

            case plug::Kind::BindNotice:
            {
                if (const auto *b =
                        std::get_if<plug::BindNoticeEvent>(&f.payload))
                {
                    std::cerr << "[template] BindNotice session="
                              << b->session_id << " skill='"
                              << b->bound_skill << "' cause="
                              << b->cause << "\n";
                }
                break;
            }

            case plug::Kind::UnbindNotice:
            {
                if (const auto *b =
                        std::get_if<plug::UnbindNoticeEvent>(&f.payload))
                {
                    std::cerr << "[template] UnbindNotice session="
                              << b->session_id << " skill='"
                              << b->bound_skill << "' cause="
                              << b->cause << "\n";
                }
                break;
            }

            case plug::Kind::Error:
            {
                if (const auto *e =
                        std::get_if<plug::ErrorResponse>(&f.payload))
                {
                    std::cerr << "[template] daemon Error code=" << e->code
                              << " message=" << e->message << "\n";
                }
                break;
            }

            default:
                // §7 of the spec: plugins MUST ignore unknown kinds.
                std::cerr << "[template] ignoring unknown kind=0x"
                          << std::hex << static_cast<int>(f.kind)
                          << std::dec << "\n";
                break;
            }
        }
    }

    void send_unregister(int fd)
    {
        plug::Frame f;
        f.kind = plug::Kind::Unregister;
        f.correlation_id = 999;
        plug::UnregisterRequest body;
        body.reason = "shutting_down";
        f.payload = std::move(body);
        (void)send_frame(fd, f);
    }

    void print_usage(const char *prog)
    {
        std::cerr << "Usage: " << prog << " --token <base64> [options]\n"
                                          "\n"
                                          "  --token <base64>    Plugin token minted by `yagent plugin register`.\n"
                                          "  --id <plugin_id>    Plugin identifier (default: y-template).\n"
                                          "  --skill <name>      Skill name peers invoke as /<name>\n"
                                          "                      (default: skeleton).\n"
                                          "  --socket <path>     Daemon plugin socket override.\n"
                                          "  --version           Print the version and exit.\n"
                                          "  -h, --help          This help.\n";
    }

} // namespace

// =============================================================================
// Section 6 — main(): argv parsing + reconnect loop
// =============================================================================

int main(int argc, char *argv[])
{
    // SIGINT / SIGTERM — on Windows Ctrl+C, the console closing, a service
    // stop — set a flag this file polls through util::stop_requested(), and
    // SIGPIPE is ignored so a half-closed daemon surfaces as a failed write
    // instead of killing the process.
    util::install_stop_handlers();

    Config cfg;
    cfg.socket_path = ipc::default_socket_path();

    for (int i = 1; i < argc; ++i)
    {
        const std::string a = argv[i];
        const auto need = [&](const char *flag) -> const char *
        {
            if (i + 1 >= argc)
            {
                std::cerr << "[template] " << flag << " requires a value\n";
                std::exit(1);
            }
            return argv[++i];
        };
        if (a == "--token")
            cfg.plugin_token = need("--token");
        else if (a == "--id")
            cfg.plugin_id = need("--id");
        else if (a == "--skill")
            cfg.skill_name = need("--skill");
        else if (a == "--socket")
            cfg.socket_path = need("--socket");
        else if (a == "-h" || a == "--help")
        {
            print_usage(argv[0]);
            return 0;
        }
        else if (a == "--version")
        {
            std::cout << "y-template " << agent::plugin::kSdkVersion << "\n";
            return 0;
        }
        else
        {
            std::cerr << "[template] unknown arg: " << a << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    if (cfg.plugin_token.empty())
    {
        std::cerr << "[template] --token is required. Mint one with:\n"
                  << "    yagent plugin register " << cfg.plugin_id << "\n";
        return 1;
    }

    // Reconnect with exponential backoff capped at 30 s. The daemon
    // preserves bindings + in-flight grants across reconnects, so a
    // transient drop replays cleanly.
    int delay_ms = 1000;
    while (!util::stop_requested())
    {
        std::vector<plug::Frame> early;
        const int fd = connect_and_register(cfg, early);
        if (fd < 0)
        {
            std::cerr << "[template] retry in " << delay_ms << " ms\n";
            // Returns at once on Ctrl+C / SIGTERM, unlike a plain sleep.
            util::wait_for_stop(std::chrono::milliseconds(delay_ms));
            delay_ms = std::min(delay_ms * 2, 30000);
            continue;
        }
        delay_ms = 1000;
        run_session(fd, std::move(early));
        // Stopping, or the socket dropped — say goodbye either way, but don't
        // block long. (If the daemon is gone, send_frame just fails.)
        send_unregister(fd);
        ipc::close_socket(fd);

        if (util::stop_requested())
            break;
        util::wait_for_stop(std::chrono::seconds(1));
    }

    std::cerr << "[template] shutdown\n";
    return 0;
}
