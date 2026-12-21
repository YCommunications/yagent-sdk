// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PTY child on macOS and Linux: forkpty, termios, the process group — see
// pty_child.h.
#include "pty_child.h"

#include "common.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#include <util.h>
#else
#include <pty.h>
#endif

namespace yrun
{
    struct PtyChild::Impl
    {
        pid_t pid = -1;
    };

    namespace
    {
        std::string pid_cwd(pid_t pid)
        {
            if (pid <= 0)
                return {};
#if defined(__APPLE__)
            proc_vnodepathinfo info{};
            if (::proc_pidinfo(pid, PROC_PIDVNODEPATHINFO, 0, &info, sizeof(info)) != sizeof(info))
                return {};
            return info.pvi_cdir.vip_path;
#else
            char buf[4096];
            const std::string link = "/proc/" + std::to_string(pid) + "/cwd";
            const ssize_t n = ::readlink(link.c_str(), buf, sizeof(buf) - 1);
            if (n <= 0)
                return {};
            return std::string(buf, static_cast<std::size_t>(n));
#endif
        }

        struct winsize to_winsize(const os::TermSize &size)
        {
            struct winsize ws{};
            ws.ws_col = static_cast<unsigned short>(size.cols);
            ws.ws_row = static_cast<unsigned short>(size.rows);
            return ws;
        }
    } // namespace

    PtyChild::PtyChild() : impl_(new Impl) {}

    PtyChild::~PtyChild()
    {
        if (master_ >= 0)
            ::close(master_);
        delete impl_;
    }

    bool PtyChild::spawn(const std::vector<std::string> &argv,
                         const os::TermSize &size,
                         const std::vector<std::pair<std::string, std::string>> &extra_env,
                         std::string *err)
    {
        if (argv.empty())
        {
            if (err)
                *err = "no program specified; add -- COMMAND [ARGS...]";
            return false;
        }
        struct winsize ws = to_winsize(size);
        int master = -1;
        const pid_t pid = ::forkpty(&master, nullptr, nullptr, &ws);
        if (pid < 0)
        {
            if (err)
                *err = std::string("cannot start the program in a terminal (forkpty): ") + std::strerror(errno);
            return false;
        }
        if (pid == 0)
        {
            // Child: forkpty already made us a session leader with the PTY as
            // the controlling terminal. Restore default signal dispositions the
            // wrapper changed, then exec.
            std::signal(SIGPIPE, SIG_DFL);
            std::signal(SIGINT, SIG_DFL);
            std::signal(SIGTERM, SIG_DFL);
            std::signal(SIGHUP, SIG_DFL);
            std::signal(SIGWINCH, SIG_DFL);
            std::signal(SIGCHLD, SIG_DFL);
            for (const auto &[k, v] : extra_env)
                ::setenv(k.c_str(), v.c_str(), 1);
            char *cwd = ::getcwd(nullptr, 0);
            if (!cwd)
            {
                const int cwd_error = errno;
                if (cwd_error != ENOENT)
                {
                    std::fprintf(stderr, "y-run: cannot access the working directory: %s\r\n",
                                 std::strerror(cwd_error));
                    ::_exit(126);
                }
                const char *home = std::getenv("HOME");
                if (!home || home[0] != '/')
                {
                    std::fprintf(stderr, "y-run: working directory no longer exists; "
                                         "HOME must name an absolute directory. Run cd ~ and retry.\r\n");
                    ::_exit(126);
                }
                if (::chdir(home) != 0)
                {
                    std::fprintf(stderr, "y-run: working directory no longer exists; cannot change to HOME (%s): %s\r\n",
                                 home, std::strerror(errno));
                    ::_exit(126);
                }
                cwd = ::getcwd(nullptr, 0);
                if (!cwd || ::setenv("PWD", cwd, 1) != 0)
                {
                    std::fprintf(stderr, "y-run: cannot establish the HOME working directory: %s\r\n",
                                 std::strerror(errno));
                    std::free(cwd);
                    ::_exit(126);
                }
                std::fprintf(stderr, "y-run: working directory no longer exists; starting in HOME (%s).\r\n", cwd);
            }
            std::free(cwd);
            std::vector<char *> cargv;
            for (const auto &a : argv)
                cargv.push_back(const_cast<char *>(a.c_str()));
            cargv.push_back(nullptr);
            ::execvp(cargv[0], cargv.data());
            const std::string msg = std::string("y-run: cannot execute ") + argv[0] + ": " +
                                    std::strerror(errno) + "\r\n";
            [[maybe_unused]] const ssize_t written = ::write(STDERR_FILENO, msg.data(), msg.size());
            ::_exit(127);
        }
        master_ = master;
        impl_->pid = pid;
        spawned_ = true;
        ::fcntl(master_, F_SETFD, FD_CLOEXEC);
        const int flags = ::fcntl(master_, F_GETFL);
        ::fcntl(master_, F_SETFL, flags | O_NONBLOCK);
        return true;
    }

    void PtyChild::resize(const os::TermSize &size)
    {
        if (master_ < 0)
            return;
        struct winsize ws = to_winsize(size);
        ::ioctl(master_, TIOCSWINSZ, &ws);
        if (impl_->pid > 0)
            ::kill(-impl_->pid, SIGWINCH);
    }

    std::string PtyChild::terminal_keys(std::string chunk) const { return chunk; }

    bool PtyChild::echo_off() const { return hidden_input() == HiddenInput::Line; }

    HiddenInput PtyChild::hidden_input() const
    {
        struct termios t{};
        if (master_ < 0 || ::tcgetattr(master_, &t) != 0 || (t.c_lflag & ECHO))
            return HiddenInput::No;
        return t.c_lflag & ICANON ? HiddenInput::Line : HiddenInput::Keys;
    }

    bool PtyChild::line_input() const
    {
        if (master_ < 0)
            return true;
        struct termios t{};
        if (::tcgetattr(master_, &t) != 0)
            return true;
        return (t.c_lflag & ICANON) != 0;
    }

    namespace
    {
        void signal_group(pid_t pid, bool exited, int sig)
        {
            if (pid > 0 && !exited)
                ::kill(-pid, sig);
        }
    } // namespace

    void PtyChild::end_group(bool hangup)
    {
        if (hangup)
            signal_group(impl_->pid, exit_code_.has_value(), SIGHUP);
        signal_group(impl_->pid, exit_code_.has_value(), SIGTERM);
    }

    void PtyChild::kill_group()
    {
        signal_group(impl_->pid, exit_code_.has_value(), SIGKILL);
    }

    std::optional<int> PtyChild::poll_exit()
    {
        if (exit_code_ || impl_->pid <= 0)
            return exit_code_;
        int status = 0;
        const pid_t r = ::waitpid(impl_->pid, &status, WNOHANG);
        if (r == impl_->pid)
        {
            if (WIFEXITED(status))
                exit_code_ = WEXITSTATUS(status);
            else if (WIFSIGNALED(status))
                exit_code_ = 128 + WTERMSIG(status);
            else
                exit_code_ = 1;
        }
        return exit_code_;
    }

    std::string PtyChild::program_cwd() const
    {
        if (master_ >= 0)
        {
            const pid_t fg = ::tcgetpgrp(master_);
            if (fg > 0)
            {
                if (std::string dir = pid_cwd(fg); !dir.empty())
                    return dir;
            }
        }
        return pid_cwd(impl_->pid);
    }

} // namespace yrun
