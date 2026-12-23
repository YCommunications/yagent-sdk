// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Windows — see platform/platform.h.
//
// What differs from macOS/Linux, and why:
//   * The loop polls sockets only (WSAPoll), so the event pipe is a socket
//     pair and the console's input reaches the loop through a thread that
//     reads it (ReadConsoleInputW) and writes the bytes to a socket.
//   * The console reports a resize as an input record, not a signal: the
//     same thread turns it into kEventResize.
//   * Raw mode is a console input mode: no line input, no echo, no Ctrl+C
//     processing, and VT input, so arrows and function keys arrive as the
//     escape sequences a terminal sends — which is what the pseudo console
//     the program runs in expects.
//   * Ownership is the directory's ACL (the user profile's); a file has no
//     mode bits. y-run's own directories live under %LOCALAPPDATA%.
#include "platform/platform.h"
#include "platform/win/win_internal.h"

#include "agent/plugin_ipc.h"
#include "agent/plugin_util.h"
#include "common.h"

#include <winsock2.h>
#include <windows.h>
#include <afunix.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <thread>
#include <vector>

namespace yrun::os
{
    namespace ipc = agent::plugin::ipc;
    namespace util = agent::plugin::util;

    namespace win
    {
        int errno_from_win32(DWORD error)
        {
            switch (error)
            {
            case ERROR_FILE_NOT_FOUND:
            case ERROR_PATH_NOT_FOUND:
            case ERROR_INVALID_DRIVE:
            case ERROR_BAD_NETPATH:
            case ERROR_BAD_NET_NAME:
                return ENOENT;
            case ERROR_ACCESS_DENIED:
            case ERROR_SHARING_VIOLATION:
            case ERROR_LOCK_VIOLATION:
            case ERROR_PRIVILEGE_NOT_HELD:
                return EACCES;
            case ERROR_FILE_EXISTS:
            case ERROR_ALREADY_EXISTS:
                return EEXIST;
            case ERROR_DISK_FULL:
            case ERROR_HANDLE_DISK_FULL:
                return ENOSPC;
            case ERROR_FILENAME_EXCED_RANGE:
                return ENAMETOOLONG;
            case ERROR_DIRECTORY:
                return ENOTDIR;
            case ERROR_INVALID_NAME:
            case ERROR_INVALID_PARAMETER:
                return EINVAL;
            case ERROR_NOT_ENOUGH_MEMORY:
            case ERROR_OUTOFMEMORY:
                return ENOMEM;
            case ERROR_WRITE_PROTECT:
                return EROFS;
            default:
                return EIO;
            }
        }

        std::string process_image(DWORD pid)
        {
            if (pid == 0)
                return {};
            const HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!h)
                return {};
            wchar_t path[MAX_PATH * 4];
            DWORD size = static_cast<DWORD>(sizeof(path) / sizeof(path[0]));
            const BOOL ok = ::QueryFullProcessImageNameW(h, 0, path, &size);
            ::CloseHandle(h);
            return ok ? util::wide_to_utf8(std::wstring(path, size)) : std::string{};
        }

        std::string process_cwd(DWORD pid)
        {
            static_assert(sizeof(void *) == 8, "the PEB offsets below are the 64-bit ones");
            if (pid == 0)
                return {};
            using QueryFn = LONG(NTAPI *)(HANDLE, ULONG, PVOID, ULONG, PULONG);
            static const auto query = reinterpret_cast<QueryFn>(
                reinterpret_cast<void *>(::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess")));
            if (!query)
                return {};
            const HANDLE h = ::OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (!h)
                return {};
            std::string out;
            do
            {
                // A 32-bit (WOW64) process has a 32-bit PEB beside the native
                // one, with other offsets: not read.
                USHORT process_machine = 0, native_machine = 0;
                if (::IsWow64Process2(h, &process_machine, &native_machine) &&
                    process_machine != IMAGE_FILE_MACHINE_UNKNOWN)
                    break;
                PROCESS_BASIC_INFORMATION pbi{};
                if (query(h, 0 /*ProcessBasicInformation*/, &pbi, sizeof(pbi), nullptr) != 0 || !pbi.PebBaseAddress)
                    break;
                // PEB.ProcessParameters at 0x20; in RTL_USER_PROCESS_PARAMETERS
                // CurrentDirectory.DosPath (a UNICODE_STRING) at 0x38.
                std::uintptr_t params = 0;
                SIZE_T got = 0;
                if (!::ReadProcessMemory(h, reinterpret_cast<const char *>(pbi.PebBaseAddress) + 0x20, &params,
                                         sizeof(params), &got) ||
                    got != sizeof(params) || !params)
                    break;
                struct
                {
                    USHORT length;
                    USHORT maximum;
                    ULONG pad;
                    std::uintptr_t buffer;
                } dos_path{};
                if (!::ReadProcessMemory(h, reinterpret_cast<const void *>(params + 0x38), &dos_path,
                                         sizeof(dos_path), &got) ||
                    got != sizeof(dos_path) || !dos_path.buffer || dos_path.length == 0 ||
                    dos_path.length % 2 != 0)
                    break;
                std::wstring path(dos_path.length / 2, L'\0');
                if (!::ReadProcessMemory(h, reinterpret_cast<const void *>(dos_path.buffer), path.data(),
                                         dos_path.length, &got) ||
                    got != dos_path.length)
                    break;
                // "C:\work\" → "C:\work"; a drive's root keeps its backslash.
                if (path.size() > 3 && path.back() == L'\\')
                    path.pop_back();
                out = util::wide_to_utf8(path);
            } while (false);
            ::CloseHandle(h);
            return out;
        }

        namespace
        {
            std::vector<std::wstring> path_extensions()
            {
                std::vector<std::wstring> exts;
                const std::string pathext = []
                {
                    const char *v = std::getenv("PATHEXT");
                    return std::string(v && *v ? v : ".COM;.EXE;.BAT;.CMD");
                }();
                for (const auto &e : split(pathext, ';'))
                {
                    if (!e.empty())
                        exts.push_back(util::utf8_to_wide(e));
                }
                return exts;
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

            // `candidate` itself (when it has an extension) or with each
            // PATHEXT extension.
            std::wstring try_extensions(const std::wstring &candidate, const std::vector<std::wstring> &exts)
            {
                if (has_extension(candidate) && is_file(candidate))
                    return candidate;
                for (const auto &e : exts)
                {
                    if (is_file(candidate + e))
                        return candidate + e;
                }
                return {};
            }

            std::wstring full_path(const std::wstring &path)
            {
                const DWORD n = ::GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
                if (n == 0)
                    return path;
                std::wstring out(n, L'\0');
                const DWORD m = ::GetFullPathNameW(path.c_str(), n, out.data(), nullptr);
                out.resize(m);
                return out;
            }
        } // namespace

        std::string find_program(const std::string &name)
        {
            if (name.empty())
                return {};
            const std::wstring wname = util::utf8_to_wide(name);
            const auto exts = path_extensions();
            if (wname.find_first_of(L"\\/:") != std::wstring::npos)
            {
                const std::wstring found = try_extensions(wname, exts);
                return found.empty() ? std::string{} : util::wide_to_utf8(full_path(found));
            }
            // CreateProcess's own order: the application's directory, the
            // current directory, the system directories, PATH.
            std::vector<std::wstring> dirs;
            if (const std::string self = util::parent_dir(util::executable_path()); !self.empty())
                dirs.push_back(util::utf8_to_wide(self));
            dirs.push_back(L".");
            wchar_t sys[MAX_PATH];
            if (const UINT n = ::GetSystemDirectoryW(sys, MAX_PATH); n > 0 && n < MAX_PATH)
                dirs.emplace_back(sys, n);
            if (const UINT n = ::GetWindowsDirectoryW(sys, MAX_PATH); n > 0 && n < MAX_PATH)
                dirs.emplace_back(sys, n);
            if (const char *path = std::getenv("PATH"))
            {
                for (auto d : split(path, ';'))
                {
                    if (d.size() >= 2 && d.front() == '"' && d.back() == '"')
                        d = d.substr(1, d.size() - 2);
                    if (!d.empty())
                        dirs.push_back(util::utf8_to_wide(d));
                }
            }
            for (const auto &d : dirs)
            {
                std::wstring candidate = d;
                if (candidate.back() != L'\\' && candidate.back() != L'/')
                    candidate.push_back(L'\\');
                candidate += wname;
                if (const std::wstring found = try_extensions(candidate, exts); !found.empty())
                    return util::wide_to_utf8(full_path(found));
            }
            return {};
        }

        std::wstring environment_block(const std::vector<std::pair<std::string, std::string>> &extra)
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
                return ::CompareStringOrdinal(entry.c_str(), static_cast<int>(eq), name.c_str(),
                                              static_cast<int>(name.size()), TRUE) == CSTR_EQUAL;
            };
            for (const auto &[k, v] : extra)
            {
                const std::wstring name = util::utf8_to_wide(k);
                std::erase_if(entries, [&](const std::wstring &e)
                              { return same_name(e, name); });
                entries.push_back(name + L"=" + util::utf8_to_wide(v));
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
    } // namespace win

    // ---------------------------------------------------------------------
    // Events
    // ---------------------------------------------------------------------

    namespace
    {
        std::atomic<int> g_event_fd{-1};

        BOOL WINAPI on_console_event(DWORD type)
        {
            const int fd = g_event_fd.load();
            if (fd >= 0)
                post_event(fd, kEventStop);
            switch (type)
            {
            case CTRL_CLOSE_EVENT:
            case CTRL_LOGOFF_EVENT:
            case CTRL_SHUTDOWN_EVENT:
                // Returning ends the process at once: give the loop the few
                // seconds Windows allows to tell the phones and clean up.
                // main() returning ends the process (and this wait) sooner.
                ::Sleep(4500);
                return TRUE;
            default:
                return TRUE; // Ctrl+C / Ctrl+Break: the loop stops
            }
        }
    } // namespace

    bool make_event_pipe(int fds[2])
    {
        if (!ipc::socket_pair(fds))
            return false;
        ipc::set_nonblocking(fds[0], true);
        ipc::set_nonblocking(fds[1], true);
        return true;
    }

    void post_event(int write_fd, char event)
    {
        (void)ipc::write_some(write_fd, &event, 1);
    }

    void drain_events(int read_fd)
    {
        char buf[256];
        while (ipc::read_some(read_fd, buf, sizeof(buf)) > 0)
        {
        }
    }

    std::string read_events(int read_fd, std::size_t max)
    {
        std::string out(max, '\0');
        const std::ptrdiff_t n = ipc::read_some(read_fd, out.data(), out.size());
        out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
        return out;
    }

    void forward_events(int write_fd)
    {
        g_event_fd.store(write_fd);
        ::SetConsoleCtrlHandler(on_console_event, TRUE);
    }

    // ---------------------------------------------------------------------
    // The local terminal
    // ---------------------------------------------------------------------

    namespace
    {
        bool is_console(DWORD which)
        {
            DWORD mode = 0;
            const HANDLE h = ::GetStdHandle(which);
            return h && h != INVALID_HANDLE_VALUE && ::GetConsoleMode(h, &mode);
        }
    } // namespace

    bool pty_renders_output() { return true; }

    bool stdin_is_terminal() { return is_console(STD_INPUT_HANDLE); }
    bool stdout_is_terminal() { return is_console(STD_OUTPUT_HANDLE); }

    struct LocalTerminal::State
    {
        HANDLE in = nullptr;
        HANDLE out = nullptr;
        DWORD saved_in = 0;
        DWORD saved_out = 0;
        bool raw = false;
        bool out_saved = false;
        int fds[2] = {-1, -1}; // [0] the loop reads, [1] the reader thread writes
        int event_fd = -1;
        std::atomic<bool> stop{false};
        std::thread reader;

        void read_console()
        {
            INPUT_RECORD recs[64];
            std::wstring pending; // a high surrogate waiting for its pair
            while (!stop.load())
            {
                DWORD n = 0;
                if (!::ReadConsoleInputW(in, recs, 64, &n))
                    break;
                if (stop.load())
                    break;
                std::wstring text = std::move(pending);
                pending.clear();
                for (DWORD i = 0; i < n; ++i)
                {
                    const INPUT_RECORD &r = recs[i];
                    if (r.EventType == WINDOW_BUFFER_SIZE_EVENT)
                    {
                        if (event_fd >= 0)
                            post_event(event_fd, kEventResize);
                        continue;
                    }
                    if (r.EventType != KEY_EVENT || !r.Event.KeyEvent.bKeyDown)
                        continue;
                    const wchar_t c = r.Event.KeyEvent.uChar.UnicodeChar;
                    if (c == 0)
                        continue;
                    for (WORD k = 0; k < std::max<WORD>(r.Event.KeyEvent.wRepeatCount, 1); ++k)
                        text.push_back(c);
                }
                if (!text.empty() && text.back() >= 0xD800 && text.back() <= 0xDBFF)
                {
                    pending.push_back(text.back());
                    text.pop_back();
                }
                if (text.empty())
                    continue;
                const std::string bytes = util::wide_to_utf8(text);
                std::size_t off = 0;
                while (off < bytes.size())
                {
                    const std::ptrdiff_t w = ipc::send_some(fds[1], bytes.data() + off, bytes.size() - off);
                    if (w <= 0)
                        return;
                    off += static_cast<std::size_t>(w);
                }
            }
        }
    };

    LocalTerminal::~LocalTerminal()
    {
        restore();
        delete state_;
    }

    bool LocalTerminal::size(TermSize &out) const
    {
        CONSOLE_SCREEN_BUFFER_INFO info{};
        HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (!::GetConsoleScreenBufferInfo(h, &info))
            return false;
        out.cols = info.srWindow.Right - info.srWindow.Left + 1;
        out.rows = info.srWindow.Bottom - info.srWindow.Top + 1;
        return out.cols > 0 && out.rows > 0;
    }

    bool LocalTerminal::enter_raw(int event_fd)
    {
        if (state_ && state_->raw)
            return true;
        delete state_;
        state_ = new State;
        State &s = *state_;
        s.in = ::GetStdHandle(STD_INPUT_HANDLE);
        s.out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (!::GetConsoleMode(s.in, &s.saved_in))
            return false;
        // Keys as a terminal sends them, every one (Ctrl+C included) to the
        // program; resizes reported; Quick Edit (mouse selection) kept as it
        // was.
        const DWORD raw = ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_WINDOW_INPUT | ENABLE_EXTENDED_FLAGS |
                          (s.saved_in & ENABLE_QUICK_EDIT_MODE);
        if (!::SetConsoleMode(s.in, raw))
            return false;
        // Output: the pseudo console renders VT for a terminal that wraps
        // like one (no automatic return after a line feed).
        if (::GetConsoleMode(s.out, &s.saved_out))
        {
            s.out_saved = true;
            ::SetConsoleMode(s.out, s.saved_out | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING |
                                        DISABLE_NEWLINE_AUTO_RETURN);
        }
        if (!ipc::socket_pair(s.fds))
        {
            ::SetConsoleMode(s.in, s.saved_in);
            return false;
        }
        ipc::set_nonblocking(s.fds[0], true);
        s.event_fd = event_fd;
        s.raw = true;
        s.reader = std::thread([&s]
                               { s.read_console(); });
        return true;
    }

    void LocalTerminal::restore()
    {
        if (!state_ || !state_->raw)
            return;
        State &s = *state_;
        s.stop.store(true);
        ::SetConsoleMode(s.in, s.saved_in);
        if (s.out_saved)
            ::SetConsoleMode(s.out, s.saved_out);
        // Wake the reader blocked in ReadConsoleInputW with an input record
        // it ignores (a key release), then wait for it.
        INPUT_RECORD wake{};
        wake.EventType = KEY_EVENT;
        wake.Event.KeyEvent.bKeyDown = FALSE;
        DWORD written = 0;
        ::WriteConsoleInputW(s.in, &wake, 1, &written);
        ipc::shutdown_socket(s.fds[1]);
        if (s.reader.joinable())
            s.reader.join();
        ipc::close_socket(s.fds[0]);
        ipc::close_socket(s.fds[1]);
        s.fds[0] = s.fds[1] = -1;
        s.raw = false;
    }

    int LocalTerminal::input_fd() const
    {
        return state_ && state_->raw ? state_->fds[0] : -1;
    }

    void LocalTerminal::write_out(const char *data, std::size_t len)
    {
        const HANDLE h = ::GetStdHandle(STD_OUTPUT_HANDLE);
        while (len > 0)
        {
            DWORD wrote = 0;
            const DWORD chunk = len > 0x10000 ? 0x10000 : static_cast<DWORD>(len);
            if (!::WriteFile(h, data, chunk, &wrote, nullptr) || wrote == 0)
                return;
            data += wrote;
            len -= wrote;
        }
    }

    // ---------------------------------------------------------------------
    // Users, files and directories
    // ---------------------------------------------------------------------

    std::string user_name()
    {
        wchar_t name[256];
        DWORD n = 256;
        if (::GetUserNameW(name, &n) && n > 1)
            return util::wide_to_utf8(std::wstring_view(name, n - 1));
        return "the invoking user";
    }

    std::string home_dir()
    {
        const char *h = std::getenv("USERPROFILE");
        return h ? h : "";
    }

    bool is_absolute_path(std::string_view path)
    {
        if (path.empty())
            return false;
        if (path[0] == '/' || path[0] == '\\')
            return true; // rooted, or \\server\share
        return path.size() >= 3 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
               (path[2] == '\\' || path[2] == '/');
    }

    char path_separator() { return '\\'; }

    std::string base_name(const std::string &path)
    {
        std::size_t cut = path.find_last_of("/\\");
        if (cut == std::string::npos && path.size() >= 2 && path[1] == ':' &&
            std::isalpha(static_cast<unsigned char>(path[0])))
            cut = 1; // "C:name" is relative to that drive's directory
        return cut == std::string::npos ? path : path.substr(cut + 1);
    }

    std::string platform_id() { return "windows"; }

    std::string program_name(const std::string &path)
    {
        std::string name = base_name(path);
        for (char &c : name)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for (const char *ext : {".exe", ".cmd", ".bat", ".com"})
        {
            const std::size_t n = std::strlen(ext);
            if (name.size() > n && name.compare(name.size() - n, n, ext) == 0)
            {
                name.resize(name.size() - n);
                break;
            }
        }
        return name;
    }

    namespace
    {
        DWORD attributes(const std::string &path)
        {
            return ::GetFileAttributesW(util::utf8_to_wide(path).c_str());
        }

        // A real directory: not a junction or a symbolic link to one.
        bool plain_dir(const std::string &path)
        {
            const DWORD a = attributes(path);
            return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) &&
                   !(a & FILE_ATTRIBUTE_REPARSE_POINT);
        }

        std::string y_run_dir()
        {
            return util::user_data_dir({"y-run", "com.ycomm.y-run", "y-run"});
        }
    } // namespace

    bool is_dir(const std::string &path)
    {
        const DWORD a = attributes(path);
        return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
    }

    bool is_regular_file(const std::string &path)
    {
        const DWORD a = attributes(path);
        return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY) &&
               !(a & FILE_ATTRIBUTE_DEVICE);
    }

    std::string runtime_base_dir() { return y_run_dir() + "\\run"; }
    std::string state_base_dir() { return y_run_dir() + "\\logs"; }
    std::string config_base_dir() { return y_run_dir(); }

    bool ensure_private_dir(const std::string &path)
    {
        if (path.empty())
            return false;
        // The directories are under the user's profile, whose ACL already
        // keeps other (non-administrator) accounts out; what is checked is
        // that nobody slipped a link in.
        if (!util::make_private_dir(path))
            return false;
        return plain_dir(path);
    }

    std::string private_files_dir(std::string *err)
    {
        const std::string dir = util::temp_dir() + "\\y-run-files";
        if (!util::make_private_dir(dir) || !is_dir(dir))
        {
            if (err)
                *err = "cannot create " + dir;
            return {};
        }
        if (!plain_dir(dir))
        {
            if (err)
                *err = "refusing to use " + dir + ": it is a link, not a directory";
            return {};
        }
        return dir;
    }

    std::string make_temp_dir(const std::string &parent, const std::string &prefix)
    {
        for (int attempt = 0; attempt < 100; ++attempt)
        {
            const std::string dir = parent + "\\" + prefix + random_code(6);
            if (::CreateDirectoryW(util::utf8_to_wide(dir).c_str(), nullptr))
                return dir;
            const DWORD e = ::GetLastError();
            if (e != ERROR_ALREADY_EXISTS)
            {
                errno = win::errno_from_win32(e);
                return {};
            }
        }
        errno = EEXIST;
        return {};
    }

    NewFile write_new_file(const std::string &path, std::string_view bytes, bool /*private_file*/, int *error)
    {
        // CREATE_NEW fails on anything already there, a link included, and
        // never follows one.
        const std::wstring wpath = util::utf8_to_wide(path);
        const HANDLE h = ::CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            const DWORD e = ::GetLastError();
            if (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS)
                return NewFile::Exists;
            if (error)
                *error = win::errno_from_win32(e);
            return NewFile::Failed;
        }
        std::size_t off = 0;
        while (off < bytes.size())
        {
            const std::size_t left = bytes.size() - off;
            const DWORD chunk = left > 0x40000000u ? 0x40000000u : static_cast<DWORD>(left);
            DWORD wrote = 0;
            if (!::WriteFile(h, bytes.data() + off, chunk, &wrote, nullptr) || wrote == 0)
            {
                const DWORD e = ::GetLastError();
                ::CloseHandle(h);
                ::DeleteFileW(wpath.c_str());
                if (error)
                    *error = win::errno_from_win32(e);
                return NewFile::Failed;
            }
            off += wrote;
        }
        if (!::CloseHandle(h))
        {
            const DWORD e = ::GetLastError();
            ::DeleteFileW(wpath.c_str());
            if (error)
                *error = win::errno_from_win32(e);
            return NewFile::Failed;
        }
        return NewFile::Created;
    }

    ReadFile read_regular_file(const std::string &path, std::size_t max_bytes, std::string &out,
                               std::uint64_t &size, int *error)
    {
        // BACKUP_SEMANTICS opens a directory too, so it can be named as one.
        const HANDLE h = ::CreateFileW(util::utf8_to_wide(path).c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            const DWORD e = ::GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND || e == ERROR_INVALID_NAME)
                return ReadFile::Missing;
            if (error)
                *error = win::errno_from_win32(e);
            return ReadFile::Failed;
        }
        struct Closer
        {
            HANDLE h;
            ~Closer() { ::CloseHandle(h); }
        } closer{h};
        // A pipe, the console, a device: not a file to send.
        if (::GetFileType(h) != FILE_TYPE_DISK)
            return ReadFile::NotRegular;
        BY_HANDLE_FILE_INFORMATION info{};
        if (!::GetFileInformationByHandle(h, &info))
        {
            if (error)
                *error = win::errno_from_win32(::GetLastError());
            return ReadFile::Failed;
        }
        if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            return ReadFile::Directory;
        size = (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
        if (size > max_bytes)
            return ReadFile::TooBig;
        if (size == 0)
            return ReadFile::Empty;
        out.resize(static_cast<std::size_t>(size));
        std::size_t off = 0;
        while (off < out.size())
        {
            DWORD got = 0;
            const std::size_t left = out.size() - off;
            const DWORD chunk = left > 0x40000000u ? 0x40000000u : static_cast<DWORD>(left);
            if (!::ReadFile(h, out.data() + off, chunk, &got, nullptr))
            {
                if (error)
                    *error = win::errno_from_win32(::GetLastError());
                return ReadFile::Failed;
            }
            if (got == 0)
                break; // it shrank meanwhile: send what is there
            off += got;
        }
        out.resize(off);
        return out.empty() ? ReadFile::Empty : ReadFile::Ok;
    }

    bool remove_file(const std::string &path)
    {
        return ::DeleteFileW(util::utf8_to_wide(path).c_str()) != 0;
    }

    bool remove_dir(const std::string &path)
    {
        return ::RemoveDirectoryW(util::utf8_to_wide(path).c_str()) != 0;
    }

    std::FILE *open_append_private(const std::string &path)
    {
        // Binary (the lines end in '\n', as on every platform) and not
        // inherited by the program y-run starts ("N").
        return ::_wfopen(util::utf8_to_wide(path).c_str(), L"abN");
    }

    // ---------------------------------------------------------------------
    // Processes
    // ---------------------------------------------------------------------

    std::string read_inherited(long long fd_or_handle)
    {
        const HANDLE h = reinterpret_cast<HANDLE>(static_cast<std::intptr_t>(fd_or_handle));
        std::string out;
        char buf[256];
        DWORD n = 0;
        while (::ReadFile(h, buf, sizeof(buf), &n, nullptr) && n > 0)
            out.append(buf, n);
        ::CloseHandle(h); // the wrapped child never inherits it
        return out;
    }

    std::ptrdiff_t read_stdin(void *buf, std::size_t len)
    {
        DWORD n = 0;
        const DWORD want = len > 0x10000 ? 0x10000 : static_cast<DWORD>(len);
        if (::ReadFile(::GetStdHandle(STD_INPUT_HANDLE), buf, want, &n, nullptr))
            return static_cast<std::ptrdiff_t>(n);
        const DWORD e = ::GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF)
            return 0;
        errno = win::errno_from_win32(e);
        return -1;
    }

    namespace
    {
        BOOL WINAPI ignore_console_event(DWORD) { return TRUE; }
    } // namespace

    int run_in_place(const std::vector<std::string> &args)
    {
        if (args.empty())
        {
            errno = EINVAL;
            return -1;
        }
        const std::string program = win::find_program(args[0]);
        if (program.empty())
        {
            errno = ENOENT;
            return -1;
        }
        std::wstring cmdline = util::command_line(args);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        // Inheriting handles passes the standard handles on (the SDK's
        // sockets and y-run's own files are not inheritable).
        if (!::CreateProcessW(util::utf8_to_wide(program).c_str(), cmdline.data(), nullptr, nullptr, TRUE, 0,
                              nullptr, nullptr, &si, &pi))
        {
            errno = win::errno_from_win32(::GetLastError());
            return -1;
        }
        // Ctrl+C reaches the program, which shares the console; this process
        // only waits for it.
        ::SetConsoleCtrlHandler(ignore_console_event, TRUE);
        ::WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        ::GetExitCodeProcess(pi.hProcess, &code);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        return static_cast<int>(code);
    }

    struct PipedChild::State
    {
        std::mutex mu; // in
        HANDLE in = nullptr;
        HANDLE out = nullptr;
        HANDLE process = nullptr;
    };

    PipedChild::PipedChild() : state_(new State) {}

    PipedChild::~PipedChild()
    {
        close_input();
        if (state_->out)
            ::CloseHandle(state_->out);
        if (state_->process)
        {
            ::WaitForSingleObject(state_->process, INFINITE);
            ::CloseHandle(state_->process);
        }
        delete state_;
    }

    bool PipedChild::start(const std::vector<std::string> &args)
    {
        const std::string program = args.empty() ? std::string{} : win::find_program(args[0]);
        if (program.empty())
        {
            errno = args.empty() ? EINVAL : ENOENT;
            return false;
        }
        std::wstring cmdline = util::command_line(args);

        // The program's ends are inheritable, and the attribute list names
        // them: nothing else of this process goes along.
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
        HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
        auto close_all = [&]
        {
            for (const HANDLE h : {in_r, in_w, out_r, out_w})
                if (h)
                    ::CloseHandle(h);
        };
        if (!::CreatePipe(&in_r, &in_w, &sa, 0) || !::CreatePipe(&out_r, &out_w, &sa, 0) ||
            !::SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0) ||
            !::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0))
        {
            const DWORD error = ::GetLastError();
            close_all();
            errno = win::errno_from_win32(error);
            return false;
        }
        HANDLE err = nullptr;
        if (const HANDLE h = ::GetStdHandle(STD_ERROR_HANDLE); h && h != INVALID_HANDLE_VALUE)
            ::DuplicateHandle(::GetCurrentProcess(), h, ::GetCurrentProcess(), &err, 0, TRUE, DUPLICATE_SAME_ACCESS);
        std::vector<HANDLE> inherit = {in_r, out_w};
        if (err)
            inherit.push_back(err);

        SIZE_T bytes = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<char> storage(bytes);
        auto *attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        PROCESS_INFORMATION pi{};
        BOOL ok = ::InitializeProcThreadAttributeList(attrs, 1, 0, &bytes);
        DWORD error = ok ? 0 : ::GetLastError();
        if (ok)
        {
            STARTUPINFOEXW si{};
            si.StartupInfo.cb = sizeof(si);
            si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            si.StartupInfo.hStdInput = in_r;
            si.StartupInfo.hStdOutput = out_w;
            si.StartupInfo.hStdError = err;
            si.lpAttributeList = attrs;
            ok = ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit.data(),
                                             inherit.size() * sizeof(HANDLE), nullptr, nullptr) &&
                 ::CreateProcessW(util::utf8_to_wide(program).c_str(), cmdline.data(), nullptr, nullptr, TRUE,
                                  EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr, &si.StartupInfo,
                                  &pi);
            error = ok ? 0 : ::GetLastError();
            ::DeleteProcThreadAttributeList(attrs);
        }
        if (err)
            ::CloseHandle(err);
        if (!ok)
        {
            close_all();
            errno = win::errno_from_win32(error);
            return false;
        }
        ::CloseHandle(in_r);
        ::CloseHandle(out_w);
        ::CloseHandle(pi.hThread);
        state_->process = pi.hProcess;
        state_->in = in_w;
        state_->out = out_r;
        return true;
    }

    bool PipedChild::write(const std::string &data)
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        std::size_t done = 0;
        while (done < data.size())
        {
            DWORD n = 0;
            if (!state_->in || !::WriteFile(state_->in, data.data() + done, static_cast<DWORD>(data.size() - done), &n, nullptr))
                return false;
            done += n;
        }
        return true;
    }

    void PipedChild::close_input()
    {
        std::lock_guard<std::mutex> lk(state_->mu);
        if (state_->in)
            ::CloseHandle(state_->in);
        state_->in = nullptr;
    }

    std::string PipedChild::read_all(std::size_t max)
    {
        std::string all;
        char buf[4096];
        while (state_->out && all.size() < max)
        {
            DWORD n = 0;
            const DWORD want = static_cast<DWORD>(std::min(sizeof(buf), max - all.size()));
            if (!::ReadFile(state_->out, buf, want, &n, nullptr) || n == 0)
                break;
            all.append(buf, n);
        }
        return all;
    }

    namespace
    {
        BOOL WINAPI probe_console_event(DWORD type)
        {
            // Ctrl+C and Ctrl+Break are the program's; the probe stays.
            return type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT;
        }

        // The console-mode probe: runs inside the program's pseudo console
        // (started by PtyChild) and answers each byte on its standard input
        // with one line on its standard output:
        //   "<input mode, hex> <pid> <pid> ..."   the console's processes,
        //                                         the most recent first
        //   "?"                                    the mode cannot be read
        int console_probe()
        {
            ::SetConsoleCtrlHandler(probe_console_event, TRUE);
            const HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
            const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
            const HANDLE con = ::CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            const DWORD self = ::GetCurrentProcessId();
            char c = 0;
            DWORD n = 0;
            while (::ReadFile(in, &c, 1, &n, nullptr) && n == 1)
            {
                std::string line;
                DWORD mode = 0;
                if (con != INVALID_HANDLE_VALUE && ::GetConsoleMode(con, &mode))
                {
                    char hex[16];
                    std::snprintf(hex, sizeof(hex), "%lx", static_cast<unsigned long>(mode));
                    line = hex;
                    DWORD pids[64];
                    const DWORD count = ::GetConsoleProcessList(pids, 64);
                    for (DWORD i = 0; i < count && i < 64; ++i)
                    {
                        if (pids[i] != self)
                            line += " " + std::to_string(pids[i]);
                    }
                }
                else
                    line = "?";
                line.push_back('\n');
                DWORD wrote = 0;
                if (!::WriteFile(out, line.data(), static_cast<DWORD>(line.size()), &wrote, nullptr))
                    break;
            }
            return 0;
        }
    } // namespace

    bool run_internal_command(int argc, char **argv, int &exit_code)
    {
        if (argc >= 2 && std::strcmp(argv[1], win::kConsoleProbe) == 0)
        {
            exit_code = console_probe();
            return true;
        }
        return false;
    }

    // ---------------------------------------------------------------------
    // The ask socket
    // ---------------------------------------------------------------------

    namespace
    {
        // The user SID of a process's token, as bytes.
        std::string token_user(HANDLE process)
        {
            HANDLE token = nullptr;
            if (!::OpenProcessToken(process, TOKEN_QUERY, &token))
                return {};
            std::string out;
            DWORD need = 0;
            ::GetTokenInformation(token, TokenUser, nullptr, 0, &need);
            if (need > 0)
            {
                std::string buf(need, '\0');
                if (::GetTokenInformation(token, TokenUser, buf.data(), need, &need))
                {
                    const auto *user = reinterpret_cast<const TOKEN_USER *>(buf.data());
                    if (::IsValidSid(user->User.Sid))
                        out.assign(static_cast<const char *>(user->User.Sid), ::GetLengthSid(user->User.Sid));
                }
            }
            ::CloseHandle(token);
            return out;
        }
    } // namespace

    unsigned long peer_process_id(int fd)
    {
        ULONG pid = 0;
        DWORD got = 0;
        if (::WSAIoctl(static_cast<SOCKET>(fd), SIO_AF_UNIX_GETPEERPID, nullptr, 0, &pid, sizeof(pid), &got,
                       nullptr, nullptr) != 0)
            return 0;
        return pid;
    }

    bool peer_is_same_user(int fd)
    {
        const unsigned long pid = peer_process_id(fd);
        if (pid == 0)
            return false;
        static const std::string self = token_user(::GetCurrentProcess());
        if (self.empty())
            return false;
        const HANDLE peer = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!peer)
            return false;
        const std::string other = token_user(peer);
        ::CloseHandle(peer);
        return !other.empty() && other == self;
    }

} // namespace yrun::os
