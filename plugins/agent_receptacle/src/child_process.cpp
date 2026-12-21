// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// ChildProcess — see child_process.h. Each member has its POSIX body and its
// Windows body side by side.
#include "y_agent_receptacle/child_process.h"

#include "agent/plugin_util.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwchar>
#else
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <mutex>

extern char **environ; // not declared by <unistd.h> on macOS
#endif

namespace y_agent_receptacle
{
    namespace util = agent::plugin::util;

#ifdef _WIN32
    // -----------------------------------------------------------------------
    // Windows helpers
    // -----------------------------------------------------------------------
    namespace
    {
        std::string error_text(DWORD code)
        {
            wchar_t *msg = nullptr;
            const DWORD n = ::FormatMessageW(
                FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                    FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, code, 0, reinterpret_cast<LPWSTR>(&msg), 0, nullptr);
            std::string out;
            if (n && msg)
            {
                out = util::wide_to_utf8(std::wstring_view(msg, n));
                while (!out.empty() && (out.back() == '\n' || out.back() == '\r' ||
                                        out.back() == ' ' || out.back() == '.'))
                    out.pop_back();
            }
            if (msg)
                ::LocalFree(msg);
            if (out.empty())
                out = "error " + std::to_string(code);
            return out;
        }

        bool ends_with_ci(const std::string &s, const char *suffix)
        {
            const std::size_t n = std::strlen(suffix);
            if (s.size() < n)
                return false;
            for (std::size_t i = 0; i < n; ++i)
            {
                const auto a = static_cast<unsigned char>(s[s.size() - n + i]);
                const auto b = static_cast<unsigned char>(suffix[i]);
                if (std::tolower(a) != std::tolower(b))
                    return false;
            }
            return true;
        }

        std::vector<std::string> split(const std::string &s, char sep)
        {
            std::vector<std::string> out;
            std::size_t start = 0;
            for (;;)
            {
                const std::size_t pos = s.find(sep, start);
                out.push_back(s.substr(start, pos - start));
                if (pos == std::string::npos)
                    return out;
                start = pos + 1;
            }
        }

        bool is_file(const std::wstring &path)
        {
            const DWORD a = ::GetFileAttributesW(path.c_str());
            return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
        }

        bool has_extension(const std::wstring &name)
        {
            const auto slash = name.find_last_of(L"\\/");
            const auto dot = name.rfind(L'.');
            return dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash);
        }

        // `candidate` itself (when it has an extension), else with each
        // PATHEXT extension in turn.
        std::wstring try_extensions(const std::wstring &candidate)
        {
            if (has_extension(candidate) && is_file(candidate))
                return candidate;
            const char *v = std::getenv("PATHEXT");
            for (const auto &e : split(v && *v ? v : ".COM;.EXE;.BAT;.CMD", ';'))
            {
                if (e.empty())
                    continue;
                const std::wstring with = candidate + util::utf8_to_wide(e);
                if (is_file(with))
                    return with;
            }
            return {};
        }

        // execvp's rule on Windows: a name with a separator is a path (tried
        // with the PATHEXT extensions); a bare name is looked up on PATH.
        // The current directory is not searched.
        std::string find_program(const std::string &name)
        {
            if (name.empty())
                return {};
            const std::wstring wname = util::utf8_to_wide(name);
            if (wname.find_first_of(L"\\/:") != std::wstring::npos)
                return util::wide_to_utf8(try_extensions(wname));
            const char *path = std::getenv("PATH");
            if (!path)
                return {};
            for (auto dir : split(path, ';'))
            {
                if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"')
                    dir = dir.substr(1, dir.size() - 2);
                if (dir.empty())
                    continue;
                std::wstring candidate = util::utf8_to_wide(dir);
                if (candidate.back() != L'\\' && candidate.back() != L'/')
                    candidate.push_back(L'\\');
                candidate += wname;
                if (std::wstring found = try_extensions(candidate); !found.empty())
                    return util::wide_to_utf8(found);
            }
            return {};
        }

        // This process's environment with `overlay` ("KEY=VALUE") laid over
        // it, as CreateProcess wants it: UTF-16, NUL-separated, NUL-ended.
        // Names compare case-insensitively, as Windows does.
        std::wstring environment_block(const std::vector<std::string> &overlay)
        {
            std::vector<std::wstring> entries;
            if (LPWCH env = ::GetEnvironmentStringsW())
            {
                for (const wchar_t *p = env; *p; p += std::wcslen(p) + 1)
                    entries.emplace_back(p);
                ::FreeEnvironmentStringsW(env);
            }
            auto same_name = [](const std::wstring &entry, const std::wstring &name)
            {
                // "=C:=C:\x" entries (a drive's directory) start with '='.
                const auto eq = entry.find(L'=', 1);
                if (eq != name.size())
                    return false;
                return ::CompareStringOrdinal(entry.c_str(), static_cast<int>(eq),
                                              name.c_str(), static_cast<int>(name.size()),
                                              TRUE) == CSTR_EQUAL;
            };
            for (const auto &kv : overlay)
            {
                const auto eq = kv.find('=');
                if (eq == std::string::npos || eq == 0)
                    continue;
                const std::wstring name = util::utf8_to_wide(kv.substr(0, eq));
                std::erase_if(entries, [&](const std::wstring &e)
                              { return same_name(e, name); });
                entries.push_back(name + L"=" + util::utf8_to_wide(kv.substr(eq + 1)));
            }
            std::wstring block;
            for (const auto &e : entries)
            {
                block += e;
                block.push_back(L'\0');
            }
            block.push_back(L'\0');
            return block;
        }

        // One end of a pipe pair: `parent` (overlapped, ours) and `child`
        // (synchronous, inheritable — what the program gets). A named pipe,
        // because an anonymous one cannot do overlapped I/O, so a read on it
        // could not time out. One instance, local clients only, and its only
        // client is connected here before anyone else could.
        bool make_pipe(bool child_reads, HANDLE *parent, HANDLE *child, std::string *err)
        {
            static std::atomic<unsigned> counter{0};
            unsigned char nonce[8] = {};
            (void)util::random_bytes(nonce, sizeof nonce);
            wchar_t name[128];
            std::swprintf(name, 128,
                          L"\\\\.\\pipe\\y-agent-receptacle-%lu-%u-%02x%02x%02x%02x%02x%02x%02x%02x",
                          static_cast<unsigned long>(::GetCurrentProcessId()),
                          counter.fetch_add(1), nonce[0], nonce[1], nonce[2], nonce[3],
                          nonce[4], nonce[5], nonce[6], nonce[7]);
            const DWORD access = (child_reads ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND) |
                                 FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
            *parent = ::CreateNamedPipeW(
                name, access,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1, 1 << 16, 1 << 16, 0, nullptr);
            if (*parent == INVALID_HANDLE_VALUE)
            {
                *parent = nullptr;
                if (err)
                    *err = "pipe: " + error_text(::GetLastError());
                return false;
            }
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            *child = ::CreateFileW(name, child_reads ? GENERIC_READ : GENERIC_WRITE, 0, &sa,
                                   OPEN_EXISTING, 0, nullptr);
            if (*child == INVALID_HANDLE_VALUE)
            {
                const DWORD e = ::GetLastError();
                ::CloseHandle(*parent);
                *parent = nullptr;
                *child = nullptr;
                if (err)
                    *err = "pipe: " + error_text(e);
                return false;
            }
            return true;
        }

        // Run one overlapped read or write on `h`, waiting at most
        // `timeout_ms`; on timeout it is cancelled. Returns the error code (0
        // on success) with the bytes moved in `*moved` — a cancelled pipe
        // operation still reports what it transferred before the cancel.
        DWORD overlapped_io(HANDLE h, bool write, void *buf, DWORD len, int timeout_ms,
                            DWORD *moved, bool *timed_out)
        {
            *moved = 0;
            *timed_out = false;
            OVERLAPPED ov{};
            ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!ov.hEvent)
                return ::GetLastError();
            const BOOL ok = write ? ::WriteFile(h, buf, len, nullptr, &ov)
                                  : ::ReadFile(h, buf, len, nullptr, &ov);
            DWORD rc = 0;
            if (!ok && (rc = ::GetLastError()) != ERROR_IO_PENDING)
            {
                ::CloseHandle(ov.hEvent);
                return rc;
            }
            if (!ok &&
                ::WaitForSingleObject(ov.hEvent, static_cast<DWORD>(std::max(timeout_ms, 0))) ==
                    WAIT_TIMEOUT)
            {
                ::CancelIoEx(h, &ov);
                *timed_out = true;
            }
            rc = ::GetOverlappedResult(h, &ov, moved, TRUE) ? 0 : ::GetLastError();
            ::CloseHandle(ov.hEvent);
            if (rc == ERROR_OPERATION_ABORTED && *timed_out)
                rc = 0;
            else if (rc == 0)
                *timed_out = false; // it completed before the cancel took
            return rc;
        }
    } // namespace

    struct ChildProcess::Impl
    {
        HANDLE process = nullptr;
        HANDLE job = nullptr;
        HANDLE in = nullptr;  // the program's stdin (we write)
        HANDLE out = nullptr; // the program's stdout (we read)

        void close_pipes()
        {
            for (HANDLE *h : {&in, &out})
            {
                if (*h)
                {
                    ::CloseHandle(*h);
                    *h = nullptr;
                }
            }
        }

        // Closing the job ends whatever is still in it
        // (JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE): the program's own children too.
        void release_process()
        {
            if (job)
            {
                ::CloseHandle(job);
                job = nullptr;
            }
            if (process)
            {
                ::CloseHandle(process);
                process = nullptr;
            }
        }
    };
#else
    struct ChildProcess::Impl
    {
        pid_t pid = -1;
        int in = -1;  // the program's stdin (we write)
        int out = -1; // the program's stdout (we read)

        void close_pipes()
        {
            for (int *fd : {&in, &out})
            {
                if (*fd >= 0)
                {
                    ::close(*fd);
                    *fd = -1;
                }
            }
        }
    };
#endif

    ChildProcess::ChildProcess() : impl_(std::make_unique<Impl>()) {}

    ChildProcess::~ChildProcess() { stop(); }

    // -----------------------------------------------------------------------
    // start
    // -----------------------------------------------------------------------
    bool ChildProcess::start(const std::vector<std::string> &argv,
                             const std::vector<std::string> &env,
                             std::string *err)
    {
        stop();
        if (argv.empty())
        {
            if (err)
                *err = "no command";
            return false;
        }
        Impl &s = *impl_;
#ifdef _WIN32
        const std::string program = find_program(argv[0]);
        if (program.empty())
        {
            if (err)
                *err = "cannot execute " + argv[0] + ": not found" +
                       (argv[0].find_first_of("\\/:") == std::string::npos ? " on PATH" : "");
            return false;
        }
        std::wstring application = util::utf8_to_wide(program);
        std::vector<std::string> args = argv;
        args[0] = program;
        std::wstring cmdline = util::command_line(args);
        if (ends_with_ci(program, ".cmd") || ends_with_ci(program, ".bat"))
        {
            // A batch file runs through cmd.exe (CreateProcess would do the
            // same, implicitly). /d: no AutoRun; /s /c "...": the line as is.
            const char *comspec = std::getenv("ComSpec");
            application = util::utf8_to_wide(
                comspec && *comspec ? comspec : "C:\\Windows\\System32\\cmd.exe");
            cmdline = L"cmd.exe /d /s /c \"" + cmdline + L"\"";
        }

        HANDLE child_in = nullptr, child_out = nullptr, child_err = nullptr;
        auto close_child_ends = [&]
        {
            for (HANDLE h : {child_in, child_out, child_err})
                if (h)
                    ::CloseHandle(h);
        };
        if (!make_pipe(/*child_reads=*/true, &s.in, &child_in, err) ||
            !make_pipe(/*child_reads=*/false, &s.out, &child_out, err))
        {
            close_child_ends();
            s.close_pipes();
            return false;
        }

        // Standard error: ours, so the server's diagnostics reach our log.
        // A console stays shared (the program writes to it directly) but in
        // its own process group, so Ctrl+C reaches only us and we stop it in
        // order; without a console the program gets none (CREATE_NO_WINDOW),
        // rather than a new, invisible one.
        DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT;
        const HANDLE our_err = ::GetStdHandle(STD_ERROR_HANDLE);
        DWORD console_mode = 0;
        const bool console = our_err && our_err != INVALID_HANDLE_VALUE &&
                             ::GetConsoleMode(our_err, &console_mode);
        flags |= console ? CREATE_NEW_PROCESS_GROUP : CREATE_NO_WINDOW;
        if (our_err && our_err != INVALID_HANDLE_VALUE)
            ::DuplicateHandle(::GetCurrentProcess(), our_err, ::GetCurrentProcess(), &child_err,
                              0, TRUE, DUPLICATE_SAME_ACCESS);
        if (!child_err)
        {
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            child_err = ::CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                      &sa, OPEN_EXISTING, 0, nullptr);
            if (child_err == INVALID_HANDLE_VALUE)
                child_err = nullptr;
        }

        // The job: the program and everything it starts.
        s.job = ::CreateJobObjectW(nullptr, nullptr);
        if (!s.job)
        {
            if (err)
                *err = "job object: " + error_text(::GetLastError());
            close_child_ends();
            s.close_pipes();
            return false;
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(s.job, JobObjectExtendedLimitInformation, &limits,
                                  sizeof(limits));

        SIZE_T bytes = 0;
        ::InitializeProcThreadAttributeList(nullptr, 2, 0, &bytes);
        std::vector<char> storage(bytes);
        auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!::InitializeProcThreadAttributeList(attrs, 2, 0, &bytes))
        {
            if (err)
                *err = "process attributes: " + error_text(::GetLastError());
            close_child_ends();
            s.close_pipes();
            s.release_process();
            return false;
        }
        // Only these handles are inherited — not every inheritable handle a
        // concurrent start() on another thread has open at this moment.
        HANDLE inherit[3] = {child_in, child_out, child_err};
        const DWORD n_inherit = child_err ? 3 : 2;
        HANDLE jobs[1] = {s.job};
        ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                    n_inherit * sizeof(HANDLE), nullptr, nullptr);
        ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof(jobs),
                                    nullptr, nullptr);
        STARTUPINFOEXW si{};
        si.StartupInfo.cb = sizeof(si);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = child_in;
        si.StartupInfo.hStdOutput = child_out;
        si.StartupInfo.hStdError = child_err;
        si.lpAttributeList = attrs;
        std::wstring env_block = environment_block(env);
        PROCESS_INFORMATION pi{};
        const BOOL ok = ::CreateProcessW(application.c_str(), cmdline.data(), nullptr, nullptr,
                                         TRUE, flags, env_block.data(), nullptr,
                                         &si.StartupInfo, &pi);
        const DWORD spawn_error = ok ? 0 : ::GetLastError();
        ::DeleteProcThreadAttributeList(attrs);
        close_child_ends(); // the program holds its own copies
        if (!ok)
        {
            if (err)
                *err = "cannot execute " + argv[0] + ": " + error_text(spawn_error);
            s.close_pipes();
            s.release_process();
            return false;
        }
        ::CloseHandle(pi.hThread);
        s.process = pi.hProcess;
        open_.store(true);
        return true;
#else
        // Everything the child needs is built before fork: between fork and
        // exec a multi-threaded process may only make async-signal-safe
        // calls (no allocation, no setenv). The environment is this
        // process's with handler.json / config `command.env` laid over it,
        // so MCP children see FORECAST_BACKEND, the replay switch, etc.
        std::vector<std::string> env_strings;
        for (char **e = environ; e && *e; ++e)
            env_strings.emplace_back(*e);
        for (const auto &kv : env)
        {
            const auto eq = kv.find('=');
            if (eq == std::string::npos || eq == 0)
                continue;
            const auto same_key = [&](const std::string &e)
            { return e.compare(0, eq + 1, kv, 0, eq + 1) == 0; };
            const auto it = std::find_if(env_strings.begin(), env_strings.end(), same_key);
            if (it != env_strings.end())
                *it = kv;
            else
                env_strings.push_back(kv);
        }
        std::vector<char *> envp;
        envp.reserve(env_strings.size() + 1);
        for (auto &e : env_strings)
            envp.push_back(e.data());
        envp.push_back(nullptr);
        std::vector<char *> args;
        args.reserve(argv.size() + 1);
        for (const auto &a : argv)
            args.push_back(const_cast<char *>(a.c_str()));
        args.push_back(nullptr);

        // Resolve the search list from the child's effective PATH. Build it
        // before fork, including the shell argv used for executable text files
        // without a shebang. The child can then use only execve for each try.
        std::vector<std::string> candidates;
        if (argv[0].empty() || argv[0].find('/') != std::string::npos)
            candidates.push_back(argv[0]);
        else
        {
            const auto path_var = std::find_if(env_strings.begin(), env_strings.end(),
                                               [](const auto &v) { return v.starts_with("PATH="); });
            std::string path = path_var == env_strings.end() ? "/bin:/usr/bin" : path_var->substr(5);
            std::size_t begin = 0;
            for (;;)
            {
                const auto end = path.find(':', begin);
                const auto dir = path.substr(begin, end - begin);
                candidates.push_back(dir.empty() ? argv[0] : dir + "/" + argv[0]);
                if (end == std::string::npos)
                    break;
                begin = end + 1;
            }
        }
        char shell[] = "/bin/sh";
        std::vector<char *> shell_args{shell, nullptr};
        shell_args.insert(shell_args.end(), args.begin() + 1, args.end());

        // The pipes are close-on-exec, so a child keeps only its own two ends
        // (dup2 onto 0 and 1 clears the flag): a sibling MCP server must not
        // hold another one's stdin or stdout. The lock keeps another lane's
        // fork from landing between pipe() and the flag (macOS has no pipe2).
        static std::mutex spawn_mu;
        std::lock_guard<std::mutex> spawn_lock(spawn_mu);
        int in_pipe[2] = {-1, -1};  // parent writes -> child stdin
        int out_pipe[2] = {-1, -1}; // child stdout -> parent reads
        if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0)
        {
            if (err)
                *err = std::string("pipe: ") + std::strerror(errno);
            for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]})
                if (fd >= 0)
                    ::close(fd);
            return false;
        }
        for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]})
        {
            if (::fcntl(fd, F_SETFD, FD_CLOEXEC) >= 0)
                continue;
            if (err)
                *err = std::string("set pipe close-on-exec: ") + std::strerror(errno);
            for (int pipe_fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]})
                ::close(pipe_fd);
            return false;
        }
        const pid_t pid = ::fork();
        if (pid < 0)
        {
            if (err)
                *err = std::string("fork: ") + std::strerror(errno);
            for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1]})
                ::close(fd);
            return false;
        }
        if (pid == 0)
        {
            // Child. Wire pipes to stdin/stdout, exec; the other pipe ends
            // close at exec. A pipe end already on its target fd (0 or 1
            // was closed here) only needs its close-on-exec flag cleared.
            const auto input = in_pipe[0] == STDIN_FILENO
                                   ? ::fcntl(in_pipe[0], F_SETFD, 0)
                                   : ::dup2(in_pipe[0], STDIN_FILENO);
            const auto output = out_pipe[1] == STDOUT_FILENO
                                    ? ::fcntl(out_pipe[1], F_SETFD, 0)
                                    : ::dup2(out_pipe[1], STDOUT_FILENO);
            if (input < 0 || output < 0)
                _exit(127);
            // Restore default SIGPIPE so the child isn't surprised by the
            // parent's SIG_IGN inheritance.
            ::signal(SIGPIPE, SIG_DFL);
            for (auto &candidate : candidates)
            {
                ::execve(candidate.c_str(), args.data(), envp.data());
                if (errno == ENOEXEC)
                {
                    shell_args[1] = candidate.data();
                    ::execve(shell, shell_args.data(), envp.data());
                    break;
                }
                if (errno != ENOENT && errno != ENOTDIR && errno != EACCES)
                    break;
            }
            _exit(127); // exec failed
        }
        // Parent.
        ::close(in_pipe[0]);
        ::close(out_pipe[1]);
        s.in = in_pipe[1];
        s.out = out_pipe[0];
        // Non-blocking reads/writes so poll drives timeout/cancel handling.
        ::fcntl(s.in, F_SETFL, ::fcntl(s.in, F_GETFL, 0) | O_NONBLOCK);
        ::fcntl(s.out, F_SETFL, ::fcntl(s.out, F_GETFL, 0) | O_NONBLOCK);
        s.pid = pid;
        open_.store(true);
        return true;
#endif
    }

    // -----------------------------------------------------------------------
    // running
    // -----------------------------------------------------------------------
    bool ChildProcess::running()
    {
        Impl &s = *impl_;
#ifdef _WIN32
        if (!s.process)
            return false;
        if (::WaitForSingleObject(s.process, 0) == WAIT_TIMEOUT)
            return true;
        open_.store(false);
        s.close_pipes();
        s.release_process();
        return false;
#else
        if (s.pid <= 0)
            return false;
        int status = 0;
        if (::waitpid(s.pid, &status, WNOHANG) == 0)
            return true; // still running
        // Reaped or error → dead.
        open_.store(false);
        s.pid = -1;
        s.close_pipes();
        return false;
#endif
    }

    // -----------------------------------------------------------------------
    // read
    // -----------------------------------------------------------------------
    ChildProcess::Io ChildProcess::read(char *buf, std::size_t len, int timeout_ms,
                                        std::size_t *done, std::string *err)
    {
        *done = 0;
        Impl &s = *impl_;
#ifdef _WIN32
        if (!s.out)
        {
            if (err)
                *err = "child stdout closed";
            return Io::Error;
        }
        DWORD moved = 0;
        bool timed_out = false;
        const DWORD rc = overlapped_io(s.out, /*write=*/false, buf,
                                       static_cast<DWORD>(std::min<std::size_t>(len, 1u << 20)),
                                       timeout_ms, &moved, &timed_out);
        if (rc == ERROR_BROKEN_PIPE || rc == ERROR_PIPE_NOT_CONNECTED)
            return Io::Eof;
        if (rc != 0)
        {
            if (err)
                *err = "read: " + error_text(rc);
            return Io::Error;
        }
        *done = moved;
        return moved > 0 ? Io::Ok : Io::Timeout;
#else
        if (s.out < 0)
        {
            if (err)
                *err = "child stdout closed";
            return Io::Error;
        }
        struct pollfd pfd{};
        pfd.fd = s.out;
        pfd.events = POLLIN;
        const int pr = ::poll(&pfd, 1, timeout_ms);
        if (pr < 0)
        {
            if (errno == EINTR)
                return Io::Timeout;
            if (err)
                *err = std::string("poll: ") + std::strerror(errno);
            return Io::Error;
        }
        if (pr == 0)
            return Io::Timeout;
        if (pfd.revents & (POLLERR | POLLNVAL))
        {
            if (err)
                *err = "stdout poll error";
            return Io::Error;
        }
        if (!(pfd.revents & POLLIN))
        {
            // HUP with no remaining data → server gone.
            if (err)
                *err = "mcp server hung up";
            return Io::Eof;
        }
        const ssize_t n = ::read(s.out, buf, len);
        if (n > 0)
        {
            *done = static_cast<std::size_t>(n);
            return Io::Ok;
        }
        if (n == 0)
            return Io::Eof;
        if (errno == EINTR || errno == EAGAIN)
            return Io::Timeout;
        if (err)
            *err = std::string("read: ") + std::strerror(errno);
        return Io::Error;
#endif
    }

    // -----------------------------------------------------------------------
    // write
    // -----------------------------------------------------------------------
    ChildProcess::Io ChildProcess::write(const char *buf, std::size_t len, int timeout_ms,
                                         std::size_t *done, std::string *err)
    {
        *done = 0;
        Impl &s = *impl_;
#ifdef _WIN32
        if (!s.in)
        {
            if (err)
                *err = "child stdin not open";
            return Io::Error;
        }
        DWORD moved = 0;
        bool timed_out = false;
        const DWORD rc = overlapped_io(s.in, /*write=*/true, const_cast<char *>(buf),
                                       static_cast<DWORD>(std::min<std::size_t>(len, 1u << 20)),
                                       timeout_ms, &moved, &timed_out);
        *done = moved;
        if (rc == ERROR_BROKEN_PIPE || rc == ERROR_NO_DATA || rc == ERROR_PIPE_NOT_CONNECTED)
        {
            if (err)
                *err = "child stdin closed";
            return Io::Error;
        }
        if (rc != 0)
        {
            if (err)
                *err = "write: " + error_text(rc);
            return Io::Error;
        }
        return timed_out ? Io::Timeout : Io::Ok;
#else
        if (s.in < 0)
        {
            if (err)
                *err = "child stdin not open";
            return Io::Error;
        }
        bool waited = false;
        for (;;)
        {
            const ssize_t n = ::write(s.in, buf, len);
            if (n > 0)
            {
                *done = static_cast<std::size_t>(n);
                return Io::Ok;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                if (waited)
                    return Io::Timeout;
                struct pollfd pfd{};
                pfd.fd = s.in;
                pfd.events = POLLOUT;
                const int pr = ::poll(&pfd, 1, timeout_ms);
                if (pr < 0)
                {
                    if (errno == EINTR)
                        return Io::Timeout;
                    if (err)
                        *err = std::string("write poll: ") + std::strerror(errno);
                    return Io::Error;
                }
                if (pr == 0)
                    return Io::Timeout;
                if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
                {
                    if (err)
                        *err = "child stdin closed";
                    return Io::Error;
                }
                waited = true;
                continue;
            }
            if (err)
                *err = std::string("write: ") + std::strerror(errno);
            return Io::Error;
        }
#endif
    }

    // -----------------------------------------------------------------------
    // stop
    // -----------------------------------------------------------------------
    void ChildProcess::stop()
    {
        open_.store(false);
        Impl &s = *impl_;
        s.close_pipes();
#ifdef _WIN32
        if (!s.process)
        {
            s.release_process();
            return;
        }
        // Its stdin is closed: an MCP server exits on that. Give it the same
        // ~100 ms SIGTERM gets elsewhere, then end the whole job.
        if (::WaitForSingleObject(s.process, 100) == WAIT_TIMEOUT && s.job)
        {
            ::TerminateJobObject(s.job, 1);
            ::WaitForSingleObject(s.process, 2000);
        }
        s.release_process();
#else
        const pid_t pid = s.pid;
        s.pid = -1;
        if (pid <= 0)
            return;
        ::kill(pid, SIGTERM);
        int status = 0;
        // Best-effort reap; the child should exit on stdin EOF + SIGTERM.
        for (int i = 0; i < 50; ++i)
        {
            const pid_t w = ::waitpid(pid, &status, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD))
                return;
            ::usleep(2000);
        }
        // Force kill if still around.
        if (::waitpid(pid, &status, WNOHANG) == 0)
        {
            ::kill(pid, SIGKILL);
            ::waitpid(pid, &status, 0);
        }
#endif
    }
} // namespace y_agent_receptacle
