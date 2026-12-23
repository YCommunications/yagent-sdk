// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// macOS and Linux — see platform/platform.h.
#include "platform/platform.h"

#include "agent/plugin_ipc.h"
#include "common.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include <fcntl.h>
#include <pwd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace yrun::os
{
    namespace ipc = agent::plugin::ipc;

    // ---------------------------------------------------------------------
    // Events
    // ---------------------------------------------------------------------

    namespace
    {
        int g_event_fd = -1;

        void on_signal(int sig)
        {
            char b = 0;
            switch (sig)
            {
            case SIGWINCH:
                b = kEventResize;
                break;
            case SIGCHLD:
                b = kEventChild;
                break;
            default:
                b = kEventStop;
                break;
            }
            const int saved = errno;
            [[maybe_unused]] const ssize_t written = ::write(g_event_fd, &b, 1);
            errno = saved;
        }
    } // namespace

    bool make_event_pipe(int fds[2])
    {
        if (::pipe(fds) != 0)
            return false;
        for (int i = 0; i < 2; ++i)
        {
            ::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
            ::fcntl(fds[i], F_SETFL, ::fcntl(fds[i], F_GETFL) | O_NONBLOCK);
        }
        return true;
    }

    void post_event(int write_fd, char event)
    {
        [[maybe_unused]] const ssize_t written = ::write(write_fd, &event, 1);
    }

    void drain_events(int read_fd)
    {
        char buf[256];
        while (::read(read_fd, buf, sizeof(buf)) > 0)
        {
        }
    }

    std::string read_events(int read_fd, std::size_t max)
    {
        std::string out(max, '\0');
        const ssize_t n = ::read(read_fd, out.data(), out.size());
        out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        return out;
    }

    void forward_events(int write_fd)
    {
        g_event_fd = write_fd;
        struct sigaction sa{};
        sa.sa_handler = on_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGWINCH, SIGCHLD})
            ::sigaction(sig, &sa, nullptr);
        std::signal(SIGPIPE, SIG_IGN);
    }

    // ---------------------------------------------------------------------
    // The local terminal
    // ---------------------------------------------------------------------

    bool pty_renders_output() { return false; }

    bool stdin_is_terminal() { return ::isatty(STDIN_FILENO) != 0; }
    bool stdout_is_terminal() { return ::isatty(STDOUT_FILENO) != 0; }

    struct LocalTerminal::State
    {
        termios saved{};
        int fd = -1;
    };

    LocalTerminal::~LocalTerminal()
    {
        restore();
        delete state_;
    }

    bool LocalTerminal::size(TermSize &out) const
    {
        struct winsize ws{};
        if (::ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) != 0 || ws.ws_col == 0)
            return false;
        out.cols = ws.ws_col;
        out.rows = ws.ws_row;
        return true;
    }

    bool LocalTerminal::enter_raw(int /*event_fd*/)
    {
        if (!state_)
            state_ = new State;
        const int fd = STDIN_FILENO;
        if (!::isatty(fd) || ::tcgetattr(fd, &state_->saved) != 0)
            return false;
        termios raw = state_->saved;
        ::cfmakeraw(&raw);
        if (::tcsetattr(fd, TCSAFLUSH, &raw) != 0)
            return false;
        state_->fd = fd;
        return true;
    }

    void LocalTerminal::restore()
    {
        if (state_ && state_->fd >= 0)
        {
            ::tcsetattr(state_->fd, TCSAFLUSH, &state_->saved);
            state_->fd = -1;
        }
    }

    int LocalTerminal::input_fd() const { return STDIN_FILENO; }

    void LocalTerminal::write_out(const char *data, std::size_t len)
    {
        std::size_t off = 0;
        while (off < len)
        {
            const ssize_t w = ::write(STDOUT_FILENO, data + off, len - off);
            if (w <= 0)
                break;
            off += static_cast<std::size_t>(w);
        }
    }

    // ---------------------------------------------------------------------
    // Users, files and directories
    // ---------------------------------------------------------------------

    std::string user_name()
    {
        if (const passwd *pw = ::getpwuid(::getuid()))
            return pw->pw_name;
        return "the invoking user";
    }

    std::string home_dir()
    {
        const char *h = std::getenv("HOME");
        return h ? h : "";
    }

    bool is_absolute_path(std::string_view path) { return !path.empty() && path[0] == '/'; }

    char path_separator() { return '/'; }

    std::string base_name(const std::string &path) { return path.substr(path.find_last_of('/') + 1); }

    std::string program_name(const std::string &path) { return base_name(path); }

    std::string platform_id()
    {
#ifdef __APPLE__
        return "macos";
#else
        return "linux";
#endif
    }

    bool is_dir(const std::string &path)
    {
        struct stat st{};
        return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }

    bool is_regular_file(const std::string &path)
    {
        struct stat st{};
        return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
    }

    namespace
    {
        std::string home_or_tmp()
        {
            const char *h = std::getenv("HOME");
            return (h && *h) ? h : "/tmp";
        }

        [[maybe_unused]] std::string env_or(const char *name, const std::string &fallback)
        {
            const char *v = std::getenv(name);
            return (v && *v) ? std::string(v) : fallback;
        }
    } // namespace

    std::string runtime_base_dir()
    {
#if defined(__APPLE__)
        return home_or_tmp() + "/Library/Caches/com.ycomm.y-run";
#else
        const char *xdg = std::getenv("XDG_RUNTIME_DIR");
        return (xdg && *xdg) ? std::string(xdg) + "/y-run" : "/tmp/y-run-" + std::to_string(::getuid());
#endif
    }

    std::string state_base_dir()
    {
#if defined(__APPLE__)
        return home_or_tmp() + "/Library/Logs/com.ycomm.y-run";
#else
        return env_or("XDG_STATE_HOME", home_or_tmp() + "/.local/state") + "/y-run";
#endif
    }

    std::string config_base_dir()
    {
#if defined(__APPLE__)
        return home_or_tmp() + "/Library/Application Support/com.ycomm.y-run";
#else
        return env_or("XDG_CONFIG_HOME", home_or_tmp() + "/.config") + "/y-run";
#endif
    }

    bool ensure_private_dir(const std::string &path)
    {
        if (path.empty())
            return false;
        std::string partial;
        for (const auto &part : split(path, '/'))
        {
            if (part.empty())
            {
                if (partial.empty())
                    partial = "/";
                continue;
            }
            if (!partial.empty() && partial.back() != '/')
                partial.push_back('/');
            partial += part;
            if (::mkdir(partial.c_str(), 0700) != 0 && errno != EEXIST)
                return false;
        }
        struct stat st{};
        if (::lstat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid())
            return false;
        if (::chmod(path.c_str(), 0700) != 0)
            return false;
        return ::lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::getuid() &&
               (st.st_mode & 0777) == 0700;
    }

    std::string private_files_dir(std::string *err)
    {
        auto fail = [&](const std::string &why)
        {
            if (err)
                *err = why;
            return std::string{};
        };
        // One directory directly under /tmp, owned by us and closed to
        // everyone else — never one somebody else created first.
        const std::string dir = "/tmp/y-run-files-" + std::to_string(::getuid());
        if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST)
            return fail("cannot create " + dir + ": " + std::strerror(errno));
        struct stat st{};
        if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid())
            return fail("refusing to use " + dir + ": it is not a directory you own");
        if ((st.st_mode & 077) != 0 && ::chmod(dir.c_str(), 0700) != 0)
            return fail("cannot make " + dir + " private: " + std::strerror(errno));
        return dir;
    }

    std::string make_temp_dir(const std::string &parent, const std::string &prefix)
    {
        std::string dir = parent + "/" + prefix + "XXXXXX";
        if (!::mkdtemp(dir.data()))
            return {};
        return dir;
    }

    NewFile write_new_file(const std::string &path, std::string_view bytes, bool private_file, int *error)
    {
        const mode_t mode = private_file ? 0600 : 0666;
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
        if (fd < 0)
        {
            if (errno == EEXIST)
                return NewFile::Exists;
            if (error)
                *error = errno;
            return NewFile::Failed;
        }
        std::size_t off = 0;
        while (off < bytes.size())
        {
            const ssize_t w = ::write(fd, bytes.data() + off, bytes.size() - off);
            if (w < 0 && errno == EINTR)
                continue;
            if (w <= 0)
            {
                const int saved = errno;
                ::close(fd);
                ::unlink(path.c_str());
                if (error)
                    *error = saved;
                return NewFile::Failed;
            }
            off += static_cast<std::size_t>(w);
        }
        if (::close(fd) != 0)
        {
            const int saved = errno;
            ::unlink(path.c_str());
            if (error)
                *error = saved;
            return NewFile::Failed;
        }
        return NewFile::Created;
    }

    ReadFile read_regular_file(const std::string &path, std::size_t max_bytes, std::string &out,
                               std::uint64_t &size, int *error)
    {
        // Non-blocking open: a FIFO swapped in after a check must not hang
        // the wrapper. The type is checked on the open file itself.
        const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
        {
            if (errno == ENOENT || errno == ENOTDIR)
                return ReadFile::Missing;
            if (error)
                *error = errno;
            return ReadFile::Failed;
        }
        struct stat st{};
        if (::fstat(fd, &st) != 0)
        {
            if (error)
                *error = errno;
            ::close(fd);
            return ReadFile::Failed;
        }
        if (S_ISDIR(st.st_mode))
        {
            ::close(fd);
            return ReadFile::Directory;
        }
        if (!S_ISREG(st.st_mode))
        {
            ::close(fd);
            return ReadFile::NotRegular;
        }
        size = static_cast<std::uint64_t>(st.st_size);
        if (size > max_bytes)
        {
            ::close(fd);
            return ReadFile::TooBig;
        }
        if (size == 0)
        {
            ::close(fd);
            return ReadFile::Empty;
        }
        out.resize(static_cast<std::size_t>(size));
        std::size_t off = 0;
        while (off < out.size())
        {
            const ssize_t r = ::read(fd, out.data() + off, out.size() - off);
            if (r < 0 && errno == EINTR)
                continue;
            if (r < 0)
            {
                if (error)
                    *error = errno;
                ::close(fd);
                return ReadFile::Failed;
            }
            if (r == 0)
                break; // it shrank meanwhile: send what is there
            off += static_cast<std::size_t>(r);
        }
        ::close(fd);
        out.resize(off);
        return out.empty() ? ReadFile::Empty : ReadFile::Ok;
    }

    bool remove_file(const std::string &path) { return ::unlink(path.c_str()) == 0; }
    bool remove_dir(const std::string &path) { return ::rmdir(path.c_str()) == 0; }

    std::FILE *open_append_private(const std::string &path)
    {
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
        if (fd < 0)
            return nullptr;
        ::fchmod(fd, 0600);
        std::FILE *fp = ::fdopen(fd, "a");
        if (!fp)
            ::close(fd);
        return fp;
    }

    // ---------------------------------------------------------------------
    // Processes
    // ---------------------------------------------------------------------

    std::string read_inherited(long long fd_or_handle)
    {
        const int fd = static_cast<int>(fd_or_handle);
        std::string out;
        char buf[256];
        ssize_t n;
        while ((n = ::read(fd, buf, sizeof(buf))) > 0)
            out.append(buf, static_cast<std::size_t>(n));
        ::close(fd); // the wrapped child never inherits it
        return out;
    }

    std::ptrdiff_t read_stdin(void *buf, std::size_t len)
    {
        for (;;)
        {
            const ssize_t n = ::read(STDIN_FILENO, buf, len);
            if (n < 0 && errno == EINTR)
                continue;
            return n;
        }
    }

    int run_in_place(const std::vector<std::string> &args)
    {
        if (args.empty())
        {
            errno = EINVAL;
            return -1;
        }
        std::vector<char *> cargv;
        for (const auto &a : args)
            cargv.push_back(const_cast<char *>(a.c_str()));
        cargv.push_back(nullptr);
        if (args[0].find('/') != std::string::npos)
            ::execv(args[0].c_str(), cargv.data());
        else
            ::execvp(args[0].c_str(), cargv.data());
        return -1;
    }

    struct PipedChild::State
    {
        std::mutex mu; // in
        int in = -1;
        int out = -1;
        pid_t pid = -1;
    };

    PipedChild::PipedChild() : state_(new State) {}

    PipedChild::~PipedChild()
    {
        close_input();
        if (state_->out >= 0)
            ::close(state_->out);
        if (state_->pid > 0)
        {
            int status = 0;
            while (::waitpid(state_->pid, &status, 0) < 0 && errno == EINTR)
            {
            }
        }
        delete state_;
    }

    bool PipedChild::start(const std::vector<std::string> &args)
    {
        if (args.empty())
        {
            errno = EINVAL;
            return false;
        }
        std::vector<char *> cargv;
        for (const auto &a : args)
            cargv.push_back(const_cast<char *>(a.c_str()));
        cargv.push_back(nullptr);

        // One start at a time: a fork between another's pipe() and its
        // FD_CLOEXEC would hold that child's input open.
        static std::mutex start_mu;
        std::lock_guard<std::mutex> lk(start_mu);
        int in[2], out[2];
        if (::pipe(in) != 0)
            return false;
        if (::pipe(out) != 0)
        {
            const int e = errno;
            ::close(in[0]);
            ::close(in[1]);
            errno = e;
            return false;
        }
        for (const int fd : {in[0], in[1], out[0], out[1]})
            ::fcntl(fd, F_SETFD, FD_CLOEXEC);
        const pid_t pid = ::fork();
        if (pid == 0)
        {
            ::signal(SIGPIPE, SIG_DFL);
            if (::dup2(in[0], STDIN_FILENO) < 0 || ::dup2(out[1], STDOUT_FILENO) < 0)
                ::_exit(126);
            ::execvp(cargv[0], cargv.data()); // a name with '/' is a path
            ::_exit(127);
        }
        const int e = errno;
        ::close(in[0]);
        ::close(out[1]);
        if (pid < 0)
        {
            ::close(in[1]);
            ::close(out[0]);
            errno = e;
            return false;
        }
        state_->pid = pid;
        state_->in = in[1];
        state_->out = out[0];
        return true;
    }

    bool PipedChild::write(const std::string &data)
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        std::size_t done = 0;
        while (done < data.size())
        {
            if (state_->in < 0)
                return false;
            const ssize_t n = ::write(state_->in, data.data() + done, data.size() - done);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                return false;
            done += static_cast<std::size_t>(n);
        }
        return true;
    }

    void PipedChild::close_input()
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        if (state_->in >= 0)
            ::close(state_->in);
        state_->in = -1;
    }

    std::string PipedChild::read_all(std::size_t max)
    {
        std::string all;
        char buf[4096];
        while (state_->out >= 0 && all.size() < max)
        {
            const ssize_t n = ::read(state_->out, buf, std::min(sizeof(buf), max - all.size()));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                break;
            all.append(buf, static_cast<std::size_t>(n));
        }
        return all;
    }

    bool run_internal_command(int /*argc*/, char ** /*argv*/, int & /*exit_code*/)
    {
        return false;
    }

    // ---------------------------------------------------------------------
    // The ask socket
    // ---------------------------------------------------------------------

    bool peer_is_same_user(int fd)
    {
#if defined(__APPLE__)
        uid_t uid = 0;
        gid_t gid = 0;
        if (::getpeereid(fd, &uid, &gid) != 0)
            return false;
        return uid == ::getuid();
#else
        struct ucred cred{};
        socklen_t len = sizeof(cred);
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
            return false;
        return cred.uid == ::getuid();
#endif
    }

    unsigned long peer_process_id(int fd)
    {
#if defined(__APPLE__)
        pid_t pid = 0;
        socklen_t len = sizeof(pid);
        if (::getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &len) != 0)
            return 0;
#else
        struct ucred cred{};
        socklen_t len = sizeof(cred);
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0)
            return 0;
        const pid_t pid = cred.pid;
#endif
        return pid > 0 ? static_cast<unsigned long>(pid) : 0;
    }

} // namespace yrun::os
