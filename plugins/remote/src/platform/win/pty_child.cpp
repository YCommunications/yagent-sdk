// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PTY child on Windows: a pseudo console (ConPTY) and a Job Object — see
// pty_child.h.
//
//   program ──► pseudo console ──► output pipe ──[out thread]──► socket ──► master_fd()
//   master_fd() ──► socket ──[in thread]──► input pipe ──► pseudo console ──► program
//
// The wrapper polls and reads master_fd() as it does a POSIX master; the
// threads only copy bytes. The pseudo console keeps rendering for as long as
// any program is attached to it, so the end of the child is noticed on its
// process handle (the waiter thread), which then closes the console: the
// console renders its last frame and the output pipe ends. Only once that
// last byte is in the socket does poll_exit() report the exit, so the
// wrapper's final drain sees all of it.
//
// Every process the child starts is in the Job Object: /kill ends the job,
// and the job is set to end with y-run, as a terminal's processes get SIGHUP
// when it closes.
//
// The console's input mode (echo, line input) belongs to the console, not to
// a handle y-run holds, so a helper — y-run itself, `y-run __console-probe`
// — runs inside the same pseudo console and reports it on request over a
// pipe (platform.cpp, console_probe).
#include "pty_child.h"

#include "platform/platform.h"
#include "platform/win/win_internal.h"

#include "agent/plugin_ipc.h"
#include "agent/plugin_util.h"
#include "common.h"

#include <winsock2.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>

namespace yrun
{
    namespace ipc = agent::plugin::ipc;
    namespace util = agent::plugin::util;

    namespace
    {
        constexpr int kKilledExitCode = 137;      // 128 + SIGKILL, as on POSIX
        constexpr int kInterruptedExitCode = 130; // 128 + SIGINT
        constexpr DWORD kStatusControlCExit = 0xC000013A;

        struct ProbeReply
        {
            bool ok = false;
            DWORD mode = 0;
            std::vector<DWORD> pids; // the console's processes, the most recent first
        };

        // Size of a pseudo console from columns and rows.
        COORD to_coord(const os::TermSize &size)
        {
            return COORD{static_cast<SHORT>(size.cols > 0 ? size.cols : 80),
                         static_cast<SHORT>(size.rows > 0 ? size.rows : 24)};
        }

        std::string last_error_text(DWORD e)
        {
            wchar_t *msg = nullptr;
            const DWORD n = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                                 FORMAT_MESSAGE_IGNORE_INSERTS,
                                             nullptr, e, 0, reinterpret_cast<wchar_t *>(&msg), 0, nullptr);
            std::string text = n ? util::wide_to_utf8(std::wstring_view(msg, n)) : "error " + std::to_string(e);
            if (msg)
                ::LocalFree(msg);
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '.'))
                text.pop_back();
            return text;
        }

        bool ends_with_ci(const std::string &s, const char *suffix)
        {
            const std::size_t n = std::strlen(suffix);
            return s.size() >= n && lower(s.substr(s.size() - n)) == suffix;
        }
    } // namespace

    struct PtyChild::Impl
    {
        HPCON console = nullptr;
        std::mutex console_mu;
        HANDLE process = nullptr;
        DWORD pid = 0;
        HANDLE job = nullptr;
        HANDLE in_w = nullptr;  // the console's input: we write
        HANDLE out_r = nullptr; // the console's output: we read
        int peer = -1;          // the threads' end of the socket pair

        std::thread out_thread, in_thread, waiter, closer;
        std::atomic<bool> exited{false};
        std::atomic<int> code{0};
        std::atomic<bool> closing{false};

        // The pseudo console asked for win32-input-mode (ESC [ ? 9001 h, until
        // ESC [ ? 9001 l): read from its output by the output thread.
        std::atomic<bool> win32_input{false};
        std::string mode_tail; // the output thread's: a request cut between reads

        void scan_input_mode(const char *data, std::size_t n)
        {
            static constexpr std::string_view kMode = "\x1b[?9001";
            std::string s = std::move(mode_tail);
            s.append(data, n);
            for (std::size_t at = s.find(kMode); at != std::string::npos; at = s.find(kMode, at + 1))
            {
                if (at + kMode.size() < s.size())
                {
                    const char fin = s[at + kMode.size()];
                    if (fin == 'h' || fin == 'l')
                        win32_input.store(fin == 'h');
                }
            }
            mode_tail = s.substr(s.size() - std::min(s.size(), kMode.size()));
        }

        // The console-mode probe.
        std::mutex probe_mu;
        HANDLE probe_w = nullptr; // requests
        HANDLE probe_r = nullptr; // replies
        DWORD probe_pid = 0;

        // Close the pseudo console (once). Its programs get the console's
        // close event; its output pipe ends once the last frame is out.
        void close_console()
        {
            std::lock_guard<std::mutex> lk(console_mu);
            if (console)
            {
                ::ClosePseudoConsole(console);
                console = nullptr;
            }
        }

        ProbeReply query_probe();
    };

    ProbeReply PtyChild::Impl::query_probe()
    {
        ProbeReply r;
        std::lock_guard<std::mutex> lk(probe_mu);
        if (!probe_w || !probe_r)
            return r;
        DWORD n = 0;
        if (!::WriteFile(probe_w, "?", 1, &n, nullptr) || n != 1)
            return r;
        // One short line, normally within a millisecond; a probe that stopped
        // answering counts as "cannot tell".
        std::string line;
        const std::uint64_t deadline = mono_ms() + 1000;
        while (line.empty() || line.back() != '\n')
        {
            DWORD avail = 0;
            if (!::PeekNamedPipe(probe_r, nullptr, 0, nullptr, &avail, nullptr))
                return r;
            if (avail == 0)
            {
                if (mono_ms() >= deadline)
                {
                    // Out of step from here on: stop asking.
                    ::CloseHandle(probe_w);
                    probe_w = nullptr;
                    return r;
                }
                ::Sleep(1);
                continue;
            }
            char buf[512];
            const DWORD want = avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf));
            if (!::ReadFile(probe_r, buf, want, &n, nullptr) || n == 0)
                return r;
            line.append(buf, n);
        }
        line.pop_back();
        if (line.empty() || line == "?")
            return r;
        std::istringstream in(line);
        std::string mode;
        in >> mode;
        r.mode = static_cast<DWORD>(std::strtoul(mode.c_str(), nullptr, 16));
        for (unsigned long pid; in >> pid;)
            r.pids.push_back(static_cast<DWORD>(pid));
        r.ok = true;
        return r;
    }

    PtyChild::PtyChild() : impl_(new Impl) {}

    PtyChild::~PtyChild()
    {
        Impl &s = *impl_;
        // Ending the job ends every program in it (the probe too): the
        // waiter then closes the console and the output thread finishes.
        if (s.job)
            ::TerminateJobObject(s.job, kKilledExitCode);
        if (!s.process)
            s.close_console(); // spawn failed half way
        // Nobody reads master_ any more: a send into a full socket would
        // block the output thread for ever. Shut both ends first, so it only
        // drains the console to its end (and the input thread wakes).
        if (s.peer >= 0)
            ipc::shutdown_socket(s.peer);
        if (master_ >= 0)
            ipc::shutdown_socket(master_);
        if (s.waiter.joinable())
            s.waiter.join();
        if (s.closer.joinable())
            s.closer.join();
        if (s.out_thread.joinable())
            s.out_thread.join();
        if (s.in_thread.joinable())
            s.in_thread.join();
        s.close_console();
        for (HANDLE h : {s.process, s.job, s.in_w, s.out_r, s.probe_w, s.probe_r})
        {
            if (h)
                ::CloseHandle(h);
        }
        ipc::close_socket(s.peer);
        ipc::close_socket(master_);
        delete impl_;
    }

    bool PtyChild::spawn(const std::vector<std::string> &argv,
                         const os::TermSize &size,
                         const std::vector<std::pair<std::string, std::string>> &extra_env,
                         std::string *err)
    {
        auto fail = [&](const std::string &why)
        {
            if (err)
                *err = why;
            return false;
        };
        if (argv.empty())
            return fail("no program specified; add -- COMMAND [ARGS...]");
        Impl &s = *impl_;

        // The program, as CreateProcess would find it — and a .cmd or .bat
        // (npm's shims) through cmd.exe, which is what runs those.
        const std::string program = os::win::find_program(argv[0]);
        if (program.empty())
            return fail("cannot execute " + argv[0] + ": not found (looked in the current directory and on PATH)");
        std::wstring application = util::utf8_to_wide(program);
        std::wstring cmdline = util::command_line(argv);
        if (ends_with_ci(program, ".cmd") || ends_with_ci(program, ".bat"))
        {
            const char *comspec = std::getenv("ComSpec");
            const std::string cmd = comspec && *comspec ? comspec : "C:\\Windows\\System32\\cmd.exe";
            application = util::utf8_to_wide(cmd);
            std::vector<std::string> args = argv;
            args[0] = program;
            cmdline = L"cmd.exe /d /s /c \"" + util::command_line(args) + L"\"";
        }

        // The pseudo console and its two pipes.
        HANDLE in_r = nullptr, out_w = nullptr;
        if (!::CreatePipe(&in_r, &s.in_w, nullptr, 0) || !::CreatePipe(&s.out_r, &out_w, nullptr, 1 << 16))
            return fail("cannot create the pipes for a pseudo console: " + last_error_text(::GetLastError()));
        const HRESULT hr = ::CreatePseudoConsole(to_coord(size), in_r, out_w, 0, &s.console);
        ::CloseHandle(in_r); // the console holds its own copies
        ::CloseHandle(out_w);
        if (FAILED(hr))
        {
            s.console = nullptr;
            return fail("cannot create a pseudo console (Windows 10 1809 or later is required): " +
                        last_error_text(static_cast<DWORD>(hr)));
        }

        // The job: everything the program starts, ended with y-run.
        s.job = ::CreateJobObjectW(nullptr, nullptr);
        if (!s.job)
            return fail("cannot create a job object: " + last_error_text(::GetLastError()));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        ::SetInformationJobObject(s.job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

        // Start a process inside the console and the job. `std_in`/`std_out`
        // (the probe's pipes) are its only inherited handles; the program
        // itself inherits none and gets the console as its standard handles.
        auto start = [&](std::wstring app, std::wstring line, const std::wstring *env, HANDLE std_in, HANDLE std_out,
                         PROCESS_INFORMATION &pi) -> DWORD
        {
            SIZE_T bytes = 0;
            ::InitializeProcThreadAttributeList(nullptr, 3, 0, &bytes);
            std::vector<char> storage(bytes);
            auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
            if (!::InitializeProcThreadAttributeList(attrs, 3, 0, &bytes))
                return ::GetLastError();
            HPCON console = s.console;
            HANDLE jobs[1] = {s.job};
            HANDLE inherit[2] = {std_in, std_out};
            ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console),
                                        nullptr, nullptr);
            ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, jobs, sizeof(jobs), nullptr,
                                        nullptr);
            const bool pipes = std_in != nullptr;
            if (pipes)
                ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit),
                                            nullptr, nullptr);
            STARTUPINFOEXW si{};
            si.StartupInfo.cb = sizeof(si);
            // Explicit (null) standard handles: without this a program
            // started from a y-run whose output is redirected would write
            // there instead of to the console.
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = std_in;
            si.StartupInfo.hStdOutput = std_out;
            si.StartupInfo.hStdError = std_out;
            si.lpAttributeList = attrs;
            const BOOL ok = ::CreateProcessW(app.c_str(), line.data(), nullptr, nullptr, pipes ? TRUE : FALSE,
                                             EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                             env ? const_cast<wchar_t *>(env->c_str()) : nullptr, nullptr,
                                             &si.StartupInfo, &pi);
            const DWORD e = ok ? 0 : ::GetLastError();
            ::DeleteProcThreadAttributeList(attrs);
            return ok ? 0 : (e ? e : ERROR_GEN_FAILURE);
        };

        const std::wstring env = os::win::environment_block(extra_env);
        PROCESS_INFORMATION pi{};
        if (const DWORD e = start(application, cmdline, &env, nullptr, nullptr, pi); e != 0)
        {
            s.close_console();
            return fail("cannot execute " + argv[0] + ": " + last_error_text(e));
        }
        ::CloseHandle(pi.hThread);
        s.process = pi.hProcess;
        s.pid = pi.dwProcessId;

        // The probe, beside the program in the same console.
        if (const std::string self = util::executable_path(); !self.empty())
        {
            SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
            HANDLE req_r = nullptr, req_w = nullptr, rep_r = nullptr, rep_w = nullptr;
            if (::CreatePipe(&req_r, &req_w, &sa, 0) && ::CreatePipe(&rep_r, &rep_w, &sa, 0))
            {
                ::SetHandleInformation(req_w, HANDLE_FLAG_INHERIT, 0);
                ::SetHandleInformation(rep_r, HANDLE_FLAG_INHERIT, 0);
                PROCESS_INFORMATION probe{};
                const std::wstring line = util::command_line({self, os::win::kConsoleProbe});
                if (start(util::utf8_to_wide(self), line, nullptr, req_r, rep_w, probe) == 0)
                {
                    ::CloseHandle(probe.hThread);
                    ::CloseHandle(probe.hProcess);
                    s.probe_pid = probe.dwProcessId;
                    s.probe_w = req_w;
                    s.probe_r = rep_r;
                    req_w = rep_r = nullptr;
                }
            }
            for (HANDLE h : {req_r, req_w, rep_r, rep_w})
            {
                if (h)
                    ::CloseHandle(h);
            }
        }
        if (!s.probe_w)
            logf("console-mode probe not started: remote text will be refused as if input were hidden");

        // The socket pair the wrapper polls.
        int fds[2] = {-1, -1};
        if (!ipc::socket_pair(fds))
        {
            const int e = errno;
            ::TerminateJobObject(s.job, kKilledExitCode);
            return fail(std::string("cannot create a socket pair: ") + std::strerror(e));
        }
        ipc::set_nonblocking(fds[0], true);
        master_ = fds[0];
        s.peer = fds[1];
        spawned_ = true;

        // Console output → socket. Kept draining even if nobody reads the
        // socket any more: a console that cannot write blocks its programs
        // and its own closing.
        s.out_thread = std::thread([&s]
                                   {
            std::vector<char> buf(1 << 16);
            bool sink_ok = true;
            DWORD n = 0;
            while (::ReadFile(s.out_r, buf.data(), static_cast<DWORD>(buf.size()), &n, nullptr) && n > 0)
            {
                s.scan_input_mode(buf.data(), n);
                std::size_t off = 0;
                while (sink_ok && off < n)
                {
                    const std::ptrdiff_t w = ipc::send_some(s.peer, buf.data() + off, n - off);
                    if (w <= 0)
                    {
                        sink_ok = false;
                        break;
                    }
                    off += static_cast<std::size_t>(w);
                }
            }
            // The console is closed (or gone): the program has exited, or is
            // about to without a console. Its exit code, then end of stream.
            if (::WaitForSingleObject(s.process, 3000) == WAIT_TIMEOUT)
            {
                ::TerminateJobObject(s.job, kKilledExitCode);
                ::WaitForSingleObject(s.process, 3000);
            }
            DWORD code = 1;
            ::GetExitCodeProcess(s.process, &code);
            s.code.store(code == kStatusControlCExit ? kInterruptedExitCode : static_cast<int>(code));
            s.exited.store(true);
            ::shutdown(static_cast<SOCKET>(s.peer), SD_SEND); });

        // Socket → console input.
        s.in_thread = std::thread([&s]
                                  {
            char buf[4096];
            for (;;)
            {
                const std::ptrdiff_t n = ipc::read_some(s.peer, buf, sizeof(buf));
                if (n <= 0)
                    return;
                std::size_t off = 0;
                while (off < static_cast<std::size_t>(n))
                {
                    DWORD w = 0;
                    if (!::WriteFile(s.in_w, buf + off, static_cast<DWORD>(n - off), &w, nullptr) || w == 0)
                        return;
                    off += w;
                }
            } });

        // The program's end closes the console.
        s.waiter = std::thread([&s]
                               {
            ::WaitForSingleObject(s.process, INFINITE);
            s.close_console(); });
        return true;
    }

    void PtyChild::resize(const os::TermSize &size)
    {
        std::lock_guard<std::mutex> lk(impl_->console_mu);
        if (impl_->console)
            ::ResizePseudoConsole(impl_->console, to_coord(size));
    }

    std::string PtyChild::terminal_keys(std::string chunk) const
    {
        if (!impl_ || !impl_->win32_input.load() || chunk.empty() || chunk.back() != '\x1b')
            return chunk;
        // Esc's key record, pressed and released: Vk;Sc;Uc;Kd;Cs;Rc _ with
        // VK_ESCAPE, its scan code, ESC, and LEFT_ALT_PRESSED for Alt+Esc.
        const bool alt = chunk.size() >= 2 && chunk[chunk.size() - 2] == '\x1b';
        chunk.resize(chunk.size() - (alt ? 2 : 1));
        const std::string cs = alt ? "2" : "0";
        chunk += "\x1b[27;1;27;1;" + cs + ";1_\x1b[27;1;27;0;" + cs + ";1_";
        return chunk;
    }

    bool PtyChild::echo_off() const
    {
        if (!spawned_ || exit_code_)
            return false;
        const ProbeReply r = impl_->query_probe();
        if (!r.ok)
            return true; // cannot tell: treat it as hidden
        if ((r.mode & ENABLE_ECHO_INPUT) || (r.mode & ENABLE_VIRTUAL_TERMINAL_INPUT))
            return false;
        // Echo off and no VT input: a password prompt - or a TUI reading raw
        // keys (the profile's input.raw_console_programs). Trusted only while
        // such a program is the console's front process: a prompt opened by
        // anything it starts (ssh, runas, a Read-Host -AsSecureString) is a
        // newer process in front of it, and stays hidden.
        if (raw_console_programs_.empty())
            return true;
        for (const DWORD pid : r.pids)
        {
            if (pid == impl_->probe_pid)
                continue;
            const std::string front = os::program_name(os::win::process_image(pid));
            if (front.empty())
                return true; // cannot tell what it is
            for (const auto &name : raw_console_programs_)
            {
                if (os::program_name(name) == front)
                    return false;
            }
            return true;
        }
        return true;
    }

    HiddenInput PtyChild::hidden_input() const
    {
        if (!spawned_ || exit_code_)
            return HiddenInput::No;
        const ProbeReply r = impl_->query_probe();
        if (!r.ok || (r.mode & ENABLE_ECHO_INPUT))
            return HiddenInput::No;
        return r.mode & ENABLE_LINE_INPUT ? HiddenInput::Line : HiddenInput::Keys;
    }

    bool PtyChild::line_input() const
    {
        if (!spawned_ || exit_code_)
            return true;
        const ProbeReply r = impl_->query_probe();
        return !r.ok || (r.mode & ENABLE_LINE_INPUT) != 0;
    }

    void PtyChild::end_group(bool /*hangup*/)
    {
        if (!spawned_ || exit_code_ || impl_->closing.exchange(true))
            return;
        // Closing waits for the console to finish writing, which needs the
        // wrapper to keep reading: never on the caller's thread.
        impl_->closer = std::thread([s = impl_]
                                    { s->close_console(); });
    }

    void PtyChild::kill_group()
    {
        if (spawned_ && !exit_code_ && impl_->job)
            ::TerminateJobObject(impl_->job, kKilledExitCode);
    }

    std::optional<int> PtyChild::poll_exit()
    {
        if (!exit_code_ && spawned_ && impl_->exited.load())
            exit_code_ = impl_->code.load();
        return exit_code_;
    }

    std::string PtyChild::program_cwd() const
    {
        if (!spawned_)
            return {};
        // The console's processes, the most recent first: a program the
        // shell started is in front of the shell.
        const ProbeReply r = impl_->query_probe();
        for (const DWORD pid : r.pids)
        {
            if (pid == impl_->probe_pid)
                continue;
            if (std::string dir = os::win::process_cwd(pid); !dir.empty())
                return dir;
        }
        return os::win::process_cwd(impl_->pid);
    }

} // namespace yrun
