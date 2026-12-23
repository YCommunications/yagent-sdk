// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Shared plugin helpers. Contract and scope rule: agent/plugin_util.h.
//
// The first half (base64, SSE) is pure string work. The second half is the
// operating-system layer: each helper is ONE function with its POSIX and its
// Windows body side by side, so nothing outside this file (and
// plugin_ipc.cpp) needs an #ifdef.
#include "agent/plugin_util.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <streambuf>
#include <system_error>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// bcrypt.h needs windows.h above it (NTSTATUS).
#include <bcrypt.h>
#include <io.h>
#else
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace agent::plugin::util
{
    namespace
    {
        constexpr char kB64Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        // Reverse table populated at static-init time. Non-alphabet bytes map to
        // 0xFF so the decoder rejects them in one comparison. constexpr, so there is
        // no initialisation race no matter which thread decodes first (B2).
        struct B64Dec
        {
            std::uint8_t v[256];
            constexpr B64Dec() : v{}
            {
                for (int i = 0; i < 256; ++i)
                    v[i] = 0xFF;
                for (int i = 0; i < 64; ++i)
                    v[static_cast<std::uint8_t>(kB64Alphabet[i])] =
                        static_cast<std::uint8_t>(i);
            }
        };
        constexpr B64Dec kB64Dec{};

        // Pull the `data:` field out of one SSE line, minus the single optional
        // leading space. Returns false for any other field or a comment.
        bool sse_data_line(const std::string &frame, std::size_t begin,
                           std::size_t end, std::string &out)
        {
            std::string line = frame.substr(begin, end - begin);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.rfind("data:", 0) != 0)
                return false;
            out = line.substr(5);
            if (!out.empty() && out.front() == ' ')
                out.erase(0, 1);
            return true;
        }

    } // namespace

    // ---------------------------------------------------------------------------
    // base64
    // ---------------------------------------------------------------------------

    std::string base64_encode(const std::uint8_t *data, std::size_t len)
    {
        std::string out;
        if (!data || len == 0)
            return out;
        out.reserve(((len + 2) / 3) * 4);

        std::size_t i = 0;
        while (i + 3 <= len)
        {
            const std::uint32_t v =
                (static_cast<std::uint32_t>(data[i]) << 16) |
                (static_cast<std::uint32_t>(data[i + 1]) << 8) |
                static_cast<std::uint32_t>(data[i + 2]);
            out.push_back(kB64Alphabet[(v >> 18) & 0x3F]);
            out.push_back(kB64Alphabet[(v >> 12) & 0x3F]);
            out.push_back(kB64Alphabet[(v >> 6) & 0x3F]);
            out.push_back(kB64Alphabet[v & 0x3F]);
            i += 3;
        }

        if (i < len)
        {
            const std::size_t rem = len - i;
            std::uint32_t v = static_cast<std::uint32_t>(data[i]) << 16;
            if (rem == 2)
                v |= static_cast<std::uint32_t>(data[i + 1]) << 8;
            out.push_back(kB64Alphabet[(v >> 18) & 0x3F]);
            out.push_back(kB64Alphabet[(v >> 12) & 0x3F]);
            if (rem == 2)
            {
                out.push_back(kB64Alphabet[(v >> 6) & 0x3F]);
                out.push_back('=');
            }
            else
            {
                out.push_back('=');
                out.push_back('=');
            }
        }
        return out;
    }

    std::optional<std::vector<std::uint8_t>> base64_decode(std::string_view encoded)
    {
        std::vector<std::uint8_t> out;
        out.reserve((encoded.size() / 4) * 3);

        std::uint32_t buf = 0;
        int bits = 0;
        for (char c : encoded)
        {
            if (c == '=' || c == '\n' || c == '\r' || c == ' ' || c == '\t')
                continue;
            const std::uint8_t v = kB64Dec.v[static_cast<std::uint8_t>(c)];
            if (v == 0xFF)
                return std::nullopt;
            buf = (buf << 6) | v;
            bits += 6;
            if (bits >= 8)
            {
                bits -= 8;
                out.push_back(static_cast<std::uint8_t>((buf >> bits) & 0xFF));
            }
        }
        return out;
    }

    // ---------------------------------------------------------------------------
    // Server-Sent Events
    // ---------------------------------------------------------------------------

    std::vector<std::string> feed_sse(std::string *buffer, std::string_view chunk)
    {
        std::vector<std::string> out;
        if (!buffer)
            return out;
        if (!chunk.empty())
            buffer->append(chunk.data(), chunk.size());

        for (;;)
        {
            // Events are delimited by a blank line. Prefer whichever of "\n\n"
            // and "\r\n\r\n" comes first, so a CRLF stream is not split inside
            // its own delimiter.
            std::size_t sep = buffer->find("\n\n");
            std::size_t sep_len = 2;
            const std::size_t crlf = buffer->find("\r\n\r\n");
            if (crlf != std::string::npos &&
                (sep == std::string::npos || crlf < sep))
            {
                sep = crlf;
                sep_len = 4;
            }
            if (sep == std::string::npos)
                break;

            const std::string frame = buffer->substr(0, sep);
            buffer->erase(0, sep + sep_len);

            std::string data;
            std::size_t pos = 0;
            while (pos < frame.size())
            {
                const std::size_t eol = frame.find('\n', pos);
                const std::size_t end = (eol == std::string::npos) ? frame.size() : eol;
                std::string part;
                if (sse_data_line(frame, pos, end, part))
                {
                    if (!data.empty())
                        data.push_back('\n');
                    data += part;
                }
                if (eol == std::string::npos)
                    break;
                pos = eol + 1;
            }
            if (!data.empty())
                out.push_back(std::move(data));
        }
        return out;
    }

    std::string extract_jsonrpc_body(const std::string &body)
    {
        if (body.find("data:") == std::string::npos)
            return body;

        std::string out;
        std::size_t pos = 0;
        while (pos < body.size())
        {
            const std::size_t eol = body.find('\n', pos);
            const std::size_t end = (eol == std::string::npos) ? body.size() : eol;
            std::string part;
            if (sse_data_line(body, pos, end, part))
                out += part;
            if (eol == std::string::npos)
                break;
            pos = eol + 1;
        }
        return out.empty() ? body : out;
    }

    // ===========================================================================
    // Operating system
    // ===========================================================================

    namespace
    {
        namespace fs = std::filesystem;

        // State shared by the stop / reload helpers and the Windows service
        // glue. Lock-free atomics: the POSIX signal handlers write them.
        std::atomic<bool> g_stop_requested{false};
        std::atomic<bool> g_reload_requested{false};
        std::atomic<bool> g_reload_enabled{false};

#ifdef _WIN32
        // ---- Windows only ------------------------------------------------------

        // UTF-8 std::string -> std::filesystem::path without going through
        // the process code page.
        fs::path to_fs_path(const std::string &utf8) { return fs::path(utf8_to_wide(utf8)); }

        std::string env_utf8(const wchar_t *name)
        {
            const DWORD need = ::GetEnvironmentVariableW(name, nullptr, 0);
            if (need == 0)
                return {};
            std::wstring buf(need, L'\0');
            const DWORD got = ::GetEnvironmentVariableW(name, buf.data(), need);
            if (got == 0 || got >= need)
                return {};
            buf.resize(got);
            return wide_to_utf8(buf);
        }

        // "Access is denied." for a GetLastError() value, without the
        // trailing line break FormatMessage adds.
        std::string system_error_text(DWORD code)
        {
            wchar_t *raw = nullptr;
            const DWORD n = ::FormatMessageW(
                FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                    FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, code, 0, reinterpret_cast<wchar_t *>(&raw), 0, nullptr);
            std::wstring text = (n && raw) ? std::wstring(raw, n) : L"";
            if (raw)
                ::LocalFree(raw);
            while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' ||
                                     text.back() == L' '))
                text.pop_back();
            if (text.empty())
                return "error " + std::to_string(code);
            return wide_to_utf8(text);
        }

        void set_error(std::string *error, const std::string &what, DWORD code)
        {
            if (error)
                *error = what + ": " + system_error_text(code);
        }

        // Console control events: Ctrl+C, Ctrl+Break, the window closing,
        // logoff, shutdown. Runs on a thread Windows creates for the purpose.
        BOOL WINAPI on_console_event(DWORD event)
        {
            switch (event)
            {
            case CTRL_C_EVENT:
            case CTRL_BREAK_EVENT:
                g_stop_requested.store(true);
                return TRUE;
            case CTRL_CLOSE_EVENT:
            case CTRL_LOGOFF_EVENT:
            case CTRL_SHUTDOWN_EVENT:
                g_stop_requested.store(true);
                // Windows ends the process as soon as this handler returns
                // (and after about five seconds regardless). Hold it so that
                // main() gets to finish its clean shutdown; the process exits
                // from main() well before this returns.
                ::Sleep(4500);
                return TRUE;
            default:
                return FALSE;
            }
        }

        // ---- the service ------------------------------------------------------

        struct ServiceState
        {
            std::wstring name;
            const std::function<int()> *body = nullptr;
            SERVICE_STATUS_HANDLE handle = nullptr;
            DWORD checkpoint = 0;
            bool ran = false;
            int exit_code = 1;
        };
        ServiceState g_service;

        void report_service_state(DWORD state, int exit_code = 0, DWORD wait_hint_ms = 0)
        {
            if (!g_service.handle)
                return;
            SERVICE_STATUS status{};
            status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
            status.dwCurrentState = state;
            if (state == SERVICE_RUNNING)
            {
                status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
                if (g_reload_enabled.load())
                    status.dwControlsAccepted |= SERVICE_ACCEPT_PARAMCHANGE;
            }
            if (exit_code != 0)
            {
                // A service-specific code: with "failure actions on non-crash
                // failures" enabled, the SCM restarts the service on it —
                // the equivalent of systemd's Restart=on-failure.
                status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
                status.dwServiceSpecificExitCode = static_cast<DWORD>(exit_code);
            }
            status.dwWaitHint = wait_hint_ms;
            if (state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING)
                status.dwCheckPoint = ++g_service.checkpoint;
            ::SetServiceStatus(g_service.handle, &status);
        }

        DWORD WINAPI on_service_control(DWORD control, DWORD, LPVOID, LPVOID)
        {
            switch (control)
            {
            case SERVICE_CONTROL_STOP:
            case SERVICE_CONTROL_SHUTDOWN:
                report_service_state(SERVICE_STOP_PENDING, 0, 30000);
                g_stop_requested.store(true);
                return NO_ERROR;
            case SERVICE_CONTROL_PARAMCHANGE:
                if (g_reload_enabled.load())
                    g_reload_requested.store(true);
                return NO_ERROR;
            case SERVICE_CONTROL_INTERROGATE:
                return NO_ERROR;
            default:
                return ERROR_CALL_NOT_IMPLEMENTED;
            }
        }

        void WINAPI service_main(DWORD, LPWSTR *)
        {
            g_service.handle = ::RegisterServiceCtrlHandlerExW(
                g_service.name.c_str(), on_service_control, nullptr);
            if (!g_service.handle)
                return;
            // Like systemd's Type=simple: the service counts as started the
            // moment its process runs. The daemon's own start-up (directory
            // bootstrap) can take longer than the SCM is willing to wait.
            report_service_state(SERVICE_RUNNING);
            int rc = 1;
            try
            {
                rc = (*g_service.body)();
            }
            catch (...)
            {
                rc = 1;
            }
            g_service.ran = true;
            g_service.exit_code = rc;
            report_service_state(SERVICE_STOPPED, rc);
        }
#else
        // ---- POSIX only --------------------------------------------------------

        fs::path to_fs_path(const std::string &utf8) { return fs::path(utf8); }

        void on_stop_signal(int) { g_stop_requested.store(true); }
        void on_reload_signal(int) { g_reload_requested.store(true); }

        void set_error(std::string *error, const std::string &what, int err)
        {
            if (error)
                *error = what + ": " + std::strerror(err);
        }
#endif
    } // namespace

    // ---------------------------------------------------------------------------
    // Random bytes
    // ---------------------------------------------------------------------------

    bool random_bytes(void *out, std::size_t len)
    {
        if (len == 0)
            return true;
        if (!out)
            return false;
#if defined(_WIN32)
        auto *p = static_cast<unsigned char *>(out);
        while (len > 0)
        {
            // BCryptGenRandom takes a 32-bit count.
            const ULONG n = len > 0x40000000u ? 0x40000000u : static_cast<ULONG>(len);
            if (::BCryptGenRandom(nullptr, p, n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
                return false;
            p += n;
            len -= n;
        }
        return true;
#elif defined(__APPLE__)
        arc4random_buf(out, len);
        return true;
#else
        const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return false;
        auto *p = static_cast<unsigned char *>(out);
        std::size_t got = 0;
        while (got < len)
        {
            const ssize_t n = ::read(fd, p + got, len - got);
            if (n <= 0)
            {
                if (n < 0 && errno == EINTR)
                    continue;
                ::close(fd);
                return false;
            }
            got += static_cast<std::size_t>(n);
        }
        ::close(fd);
        return true;
#endif
    }

    // ---------------------------------------------------------------------------
    // Time
    // ---------------------------------------------------------------------------

    bool utc_time(std::time_t t, std::tm &out)
    {
#ifdef _WIN32
        return ::gmtime_s(&out, &t) == 0;
#else
        return ::gmtime_r(&t, &out) != nullptr;
#endif
    }

    bool local_time(std::time_t t, std::tm &out)
    {
#ifdef _WIN32
        return ::localtime_s(&out, &t) == 0;
#else
        return ::localtime_r(&t, &out) != nullptr;
#endif
    }

    // ---------------------------------------------------------------------------
    // Files
    // ---------------------------------------------------------------------------

    bool restrict_to_owner(const std::string &path)
    {
#ifdef _WIN32
        // The directory's ACL already decides who reaches this file.
        (void)path;
        return true;
#else
        struct stat st{};
        if (::stat(path.c_str(), &st) != 0)
            return false;
        return ::chmod(path.c_str(), S_ISDIR(st.st_mode) ? 0700 : 0600) == 0;
#endif
    }

    bool make_private_dir(const std::string &path, std::string *error)
    {
        std::error_code ec;
        fs::create_directories(to_fs_path(path), ec);
        if (ec)
        {
            if (error)
                *error = "mkdir " + path + ": " + ec.message();
            return false;
        }
        restrict_to_owner(path); // best-effort
        return true;
    }

    bool atomic_write_file(const std::string &path, std::string_view contents,
                           const AtomicWriteOptions &options, std::string *error)
    {
        if (error)
            error->clear();
        const std::string tmp = path + ".tmp";
#ifdef _WIN32
        const std::wstring wtmp = utf8_to_wide(tmp);
        const std::wstring wpath = utf8_to_wide(path);

        const HANDLE h = ::CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
        {
            set_error(error, "open " + tmp, ::GetLastError());
            return false;
        }

        const char *p = contents.data();
        std::size_t left = contents.size();
        while (left > 0)
        {
            const DWORD chunk = left > 0x40000000u ? 0x40000000u : static_cast<DWORD>(left);
            DWORD wrote = 0;
            if (!::WriteFile(h, p, chunk, &wrote, nullptr) || wrote == 0)
            {
                const DWORD err = ::GetLastError();
                ::CloseHandle(h);
                ::DeleteFileW(wtmp.c_str());
                set_error(error, "write " + tmp, err);
                return false;
            }
            p += wrote;
            left -= wrote;
        }

        if (options.sync && !::FlushFileBuffers(h))
        {
            const DWORD err = ::GetLastError();
            ::CloseHandle(h);
            ::DeleteFileW(wtmp.c_str());
            set_error(error, "fsync " + tmp, err);
            return false;
        }
        if (!::CloseHandle(h))
        {
            const DWORD err = ::GetLastError();
            ::DeleteFileW(wtmp.c_str());
            set_error(error, "close " + tmp, err);
            return false;
        }

        // The replace. Unlike rename(2), it fails while anyone has the target
        // open without sharing delete access — a reader in another process,
        // a virus scanner. Those go away quickly, so try again for a while.
        const DWORD flags = MOVEFILE_REPLACE_EXISTING |
                            (options.sync ? MOVEFILE_WRITE_THROUGH : 0);
        DWORD err = 0;
        for (int attempt = 0; attempt < 20; ++attempt)
        {
            if (::MoveFileExW(wtmp.c_str(), wpath.c_str(), flags))
                return true;
            err = ::GetLastError();
            if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED &&
                err != ERROR_LOCK_VIOLATION)
                break;
            ::Sleep(25);
        }
        ::DeleteFileW(wtmp.c_str());
        set_error(error, "rename " + tmp + " -> " + path, err);
        return false;
#else
        const mode_t mode = static_cast<mode_t>(options.mode);
        const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
        if (fd < 0)
        {
            set_error(error, "open " + tmp, errno);
            return false;
        }

        // chmod again — open() honours umask, so the mode passed above may
        // have been masked off (and an existing temp file keeps its own).
        ::fchmod(fd, mode);

        const char *p = contents.data();
        std::size_t left = contents.size();
        while (left > 0)
        {
            const ssize_t n = ::write(fd, p, left);
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                const int err = errno;
                ::close(fd);
                ::unlink(tmp.c_str());
                set_error(error, "write " + tmp, err);
                return false;
            }
            p += static_cast<std::size_t>(n);
            left -= static_cast<std::size_t>(n);
        }

        // Crash-safety contract when `sync` is asked for: a successful return
        // guarantees that (a) the file contents are durable on disk, and (b)
        // the rename has been committed to the parent directory. Both fsyncs
        // are required — fsync(file) makes the data durable, and fsync(dir)
        // makes the directory entry that points at the new inode durable.
        // Without (b), a crash between rename and dir-flush can leave the
        // path pointing at the old (or no) inode after reboot.
        if (options.sync && ::fsync(fd) != 0)
        {
            // EINVAL on some pseudo-filesystems is benign; everything else is
            // a durability failure we don't want to paper over.
            if (errno != EINVAL)
            {
                const int err = errno;
                ::close(fd);
                ::unlink(tmp.c_str());
                set_error(error, "fsync " + tmp, err);
                return false;
            }
        }
        if (::close(fd) != 0)
        {
            const int err = errno;
            ::unlink(tmp.c_str());
            set_error(error, "close " + tmp, err);
            return false;
        }

        if (::rename(tmp.c_str(), path.c_str()) != 0)
        {
            const int err = errno;
            ::unlink(tmp.c_str());
            set_error(error, "rename " + tmp + " -> " + path, err);
            return false;
        }

        if (options.sync)
        {
            // fsync the parent directory so the rename is durable. Best-effort:
            // on FAT/NFS/etc. the fsync may be a no-op or return EINVAL, which
            // is OK — the data is already durable. A real failure narrows the
            // crash window but does not undo the write, so it is reported as
            // a warning and the call still succeeds: callers would otherwise
            // retry against already-correct on-disk state.
            const auto slash = path.find_last_of('/');
            const std::string parent =
                slash == std::string::npos ? "." : (slash == 0 ? "/" : path.substr(0, slash));
            const int dfd = ::open(parent.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY);
            if (dfd >= 0)
            {
                if (::fsync(dfd) != 0 && errno != EINVAL)
                    set_error(error, "fsync dir " + parent, errno);
                ::close(dfd);
            }
        }
        return true;
#endif
    }

    // ---------------------------------------------------------------------------
    // Locations
    // ---------------------------------------------------------------------------

    std::string executable_path()
    {
#if defined(_WIN32)
        std::wstring buf(MAX_PATH, L'\0');
        for (;;)
        {
            const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(),
                                                 static_cast<DWORD>(buf.size()));
            if (n == 0)
                return {};
            if (n < buf.size())
            {
                buf.resize(n);
                return wide_to_utf8(buf);
            }
            if (buf.size() >= 32768)
                return {};
            buf.resize(buf.size() * 2); // truncated: the path is longer
        }
#else
        char buf[PATH_MAX] = {0};
#if defined(__APPLE__)
        std::uint32_t size = sizeof(buf);
        if (_NSGetExecutablePath(buf, &size) != 0)
            return {};
#else
        const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
        if (n <= 0)
            return {};
        buf[n] = '\0';
#endif
        char real[PATH_MAX] = {0};
        if (!::realpath(buf, real))
            return {};
        return real;
#endif
    }

    std::string parent_dir(const std::string &path)
    {
#ifdef _WIN32
        const auto slash = path.find_last_of("/\\");
#else
        const auto slash = path.rfind('/');
#endif
        return slash == std::string::npos ? std::string{} : path.substr(0, slash);
    }

    bool is_executable_file(const std::string &path)
    {
        if (path.empty())
            return false;
#ifdef _WIN32
        const DWORD attrs = ::GetFileAttributesW(utf8_to_wide(path).c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
        struct stat st{};
        return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
               ::access(path.c_str(), X_OK) == 0;
#endif
    }

    std::string temp_dir()
    {
#ifdef _WIN32
        wchar_t buf[MAX_PATH + 2] = {0};
        const DWORD n = ::GetTempPathW(MAX_PATH + 1, buf);
        std::string dir = (n > 0 && n <= MAX_PATH + 1) ? wide_to_utf8(std::wstring(buf, n))
                                                       : std::string("C:\\Windows\\Temp");
        while (dir.size() > 3 && (dir.back() == '\\' || dir.back() == '/'))
            dir.pop_back();
        return dir;
#else
        std::string dir;
        if (const char *t = std::getenv("TMPDIR"); t && *t)
            dir = t;
        else
            dir = "/tmp";
        while (dir.size() > 1 && dir.back() == '/')
            dir.pop_back();
        return dir;
#endif
    }

    std::string user_data_dir(const AppDirNames &names)
    {
#if defined(_WIN32)
        std::string base = env_utf8(L"LOCALAPPDATA");
        if (base.empty())
            base = temp_dir();
        base += "\\Y-agent";
        return names.windows.empty() ? base : base + "\\" + names.windows;
#else
        const std::string fallback =
            "/tmp/" + names.xdg + "-" + std::to_string(::getuid());
#if defined(__APPLE__)
        if (const char *home = std::getenv("HOME"); home && *home)
        {
            return (fs::path(home) / "Library" / "Application Support" / names.mac)
                .string();
        }
        return fallback;
#else
        if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
        {
            return (fs::path(xdg) / names.xdg).string();
        }
        if (const char *home = std::getenv("HOME"); home && *home)
        {
            return (fs::path(home) / ".local" / "share" / names.xdg).string();
        }
        return fallback;
#endif
#endif
    }

    // ---------------------------------------------------------------------------
    // Environment
    // ---------------------------------------------------------------------------

    bool set_env(const std::string &name, const std::string &value)
    {
#ifdef _WIN32
        // The wide form: correct whatever the process code page is. The CRT
        // keeps std::getenv's narrow copy in step.
        return ::_wputenv_s(utf8_to_wide(name).c_str(), utf8_to_wide(value).c_str()) == 0;
#else
        return ::setenv(name.c_str(), value.c_str(), 1) == 0;
#endif
    }

    bool unset_env(const std::string &name)
    {
#ifdef _WIN32
        return ::_wputenv_s(utf8_to_wide(name).c_str(), L"") == 0;
#else
        return ::unsetenv(name.c_str()) == 0;
#endif
    }

    // ---------------------------------------------------------------------------
    // Terminal
    // ---------------------------------------------------------------------------

    Terminal prepare_terminal()
    {
        Terminal t;
#ifdef _WIN32
        const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        const HANDLE err = ::GetStdHandle(STD_ERROR_HANDLE);
        DWORD out_mode = 0, err_mode = 0;
        const bool out_is_console = out && out != INVALID_HANDLE_VALUE &&
                                    ::GetConsoleMode(out, &out_mode);
        const bool err_is_console = err && err != INVALID_HANDLE_VALUE &&
                                    ::GetConsoleMode(err, &err_mode);
        t.is_terminal = out_is_console;
        t.utf8_known = true;
        if (!out_is_console && !err_is_console)
        {
            // Redirected to a file or a pipe: the bytes are UTF-8 as written.
            t.utf8 = true;
            return t;
        }

        // The code page belongs to the console, not to this process: remember
        // the one we found, once, and put it back on the way out — at a normal
        // exit and when Ctrl+C ends the process.
        static UINT original_cp = 0;
        static std::atomic<bool> hooked{false};
        const UINT current = ::GetConsoleOutputCP();
        if (current == CP_UTF8)
        {
            t.utf8 = true;
        }
        else if (::SetConsoleOutputCP(CP_UTF8))
        {
            t.utf8 = true;
            if (!hooked.exchange(true))
            {
                original_cp = current;
                std::atexit([]
                            { ::SetConsoleOutputCP(original_cp); });
                ::SetConsoleCtrlHandler(
                    [](DWORD) -> BOOL
                    {
                        ::SetConsoleOutputCP(original_cp);
                        return FALSE; // not handled: the next handler decides
                    },
                    TRUE);
            }
        }

        if (out_is_console)
        {
            t.ansi = (out_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0 ||
                     ::SetConsoleMode(out, out_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
        }
        if (err_is_console && !(err_mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING))
            ::SetConsoleMode(err, err_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        return t;
#else
        t.is_terminal = ::isatty(STDOUT_FILENO) != 0;
        t.ansi = t.is_terminal;
        return t;
#endif
    }

    bool terminal_size(int &cols, int &rows)
    {
#ifdef _WIN32
        CONSOLE_SCREEN_BUFFER_INFO info{};
        const HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
        if (!out || out == INVALID_HANDLE_VALUE ||
            !::GetConsoleScreenBufferInfo(out, &info))
            return false;
        // The visible window, not the scroll-back buffer.
        const int c = info.srWindow.Right - info.srWindow.Left + 1;
        const int r = info.srWindow.Bottom - info.srWindow.Top + 1;
        if (c <= 0 || r <= 0)
            return false;
        cols = c;
        rows = r;
        return true;
#else
        struct winsize ws{};
        if (::ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) != 0)
            return false;
        if (ws.ws_col == 0 || ws.ws_row == 0)
            return false;
        cols = ws.ws_col;
        rows = ws.ws_row;
        return true;
#endif
    }

    // ---------------------------------------------------------------------------
    // Stop and reload requests
    // ---------------------------------------------------------------------------

    void install_stop_handlers(bool restart_syscalls)
    {
#ifdef _WIN32
        (void)restart_syscalls;
        ::SetConsoleCtrlHandler(on_console_event, TRUE);
#else
        struct sigaction sa{};
        sa.sa_handler = on_stop_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = restart_syscalls ? SA_RESTART : 0;
        ::sigaction(SIGINT, &sa, nullptr);
        ::sigaction(SIGTERM, &sa, nullptr);
        // Ignore SIGPIPE so a half-closed peer surfaces as write() returning
        // EPIPE instead of killing the process.
        struct sigaction ign{};
        ign.sa_handler = SIG_IGN;
        sigemptyset(&ign.sa_mask);
        ::sigaction(SIGPIPE, &ign, nullptr);
#endif
    }

    bool stop_requested() { return g_stop_requested.load(); }

    void request_stop() { g_stop_requested.store(true); }

    bool wait_for_stop(std::chrono::milliseconds timeout)
    {
        // A signal handler cannot notify a condition variable, so this polls.
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!g_stop_requested.load())
        {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
            std::this_thread::sleep_for(
                std::min<std::chrono::milliseconds>(left, std::chrono::milliseconds(50)));
        }
        return g_stop_requested.load();
    }

    void install_reload_handler()
    {
        const bool was_enabled = g_reload_enabled.exchange(true);
#ifdef _WIN32
        // run_service() reports "running" before it calls the body, which is
        // where a program opts in: say again which controls are accepted, or
        // the SCM refuses `sc control <name> paramchange`.
        if (!was_enabled && g_service.handle && !g_stop_requested.load())
            report_service_state(SERVICE_RUNNING);
#else
        (void)was_enabled;
        struct sigaction sa{};
        sa.sa_handler = on_reload_signal;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGHUP, &sa, nullptr);
#endif
    }

    bool take_reload_request() { return g_reload_requested.exchange(false); }

    // ---------------------------------------------------------------------------
    // Running as a service
    // ---------------------------------------------------------------------------

    int run_service(const std::string &name, const std::function<int()> &body)
    {
#ifdef _WIN32
        g_service = ServiceState{};
        g_service.name = utf8_to_wide(name);
        g_service.body = &body;
        SERVICE_TABLE_ENTRYW table[] = {
            {g_service.name.data(), service_main},
            {nullptr, nullptr},
        };
        // Returns when the service has stopped. Fails at once with
        // ERROR_FAILED_SERVICE_CONTROLLER_CONNECT when the process was started
        // from a console rather than by the Service Control Manager.
        if (!::StartServiceCtrlDispatcherW(table))
            return -1;
        return g_service.ran ? g_service.exit_code : 1;
#else
        (void)name;
        return body();
#endif
    }

    bool redirect_output_to_logs(const std::string &dir, const std::string &name,
                                 std::string *error)
    {
        std::error_code ec;
        fs::create_directories(to_fs_path(dir), ec);
        if (ec)
        {
            if (error)
                *error = "mkdir " + dir + ": " + ec.message();
            return false;
        }
#ifdef _WIN32
        const std::string base = dir + "\\" + name;
#else
        const std::string base = dir + "/" + name;
#endif
        struct Stream
        {
            std::FILE *file;
            const char *suffix;
        };
        for (const Stream &s : {Stream{stderr, ".err.log"}, Stream{stdout, ".out.log"}})
        {
            const std::string path = base + s.suffix;
            // Binary append: the same bytes the other platforms write (LF line
            // ends), readable by anything that tails the file while we hold it.
#ifdef _WIN32
            const bool ok = ::_wfreopen(utf8_to_wide(path).c_str(), L"ab", s.file) != nullptr;
#else
            const bool ok = std::freopen(path.c_str(), "ab", s.file) != nullptr;
#endif
            if (!ok)
            {
                if (error)
                    *error = "open " + path + ": " + std::strerror(errno);
                return false;
            }
            // Every line reaches the file as it is written: a crash loses nothing.
            std::setvbuf(s.file, nullptr, _IONBF, 0);
        }
#ifdef _WIN32
        // Code that writes to the Win32 handles directly follows the files too.
        ::SetStdHandle(STD_ERROR_HANDLE,
                       reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stderr))));
        ::SetStdHandle(STD_OUTPUT_HANDLE,
                       reinterpret_cast<HANDLE>(::_get_osfhandle(::_fileno(stdout))));
#endif
        return true;
    }

    namespace
    {
        std::string host_name()
        {
#ifdef _WIN32
            std::string name = env_utf8(L"COMPUTERNAME");
#else
            char buf[256] = {0};
            std::string name = ::gethostname(buf, sizeof(buf) - 1) == 0 ? buf : "";
            // The short name, as syslog writes it.
            if (const auto dot = name.find('.'); dot != std::string::npos)
                name.resize(dot);
#endif
            for (char &c : name)
                if (c == ' ')
                    c = '-';
            return name.empty() ? "localhost" : name;
        }

        long process_id()
        {
#ifdef _WIN32
            return static_cast<long>(::GetCurrentProcessId());
#else
            return static_cast<long>(::getpid());
#endif
        }

        // "2026-12-21T10:22:33.123-05:00", local time.
        std::string log_timestamp()
        {
            using namespace std::chrono;
            const auto since = system_clock::now().time_since_epoch();
            const std::time_t t = static_cast<std::time_t>(duration_cast<seconds>(since).count());
            const int ms = static_cast<int>(duration_cast<milliseconds>(since).count() % 1000);
            std::tm tm{};
            char date[32] = {0};
            char zone[8] = {0};
            if (!local_time(t, tm) ||
                std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &tm) == 0)
                return "-";
            // The offset from the two calendar times: strftime's %z is a name
            // on some Windows runtimes.
            std::tm utc{};
            utc_time(t, utc);
            int minutes = (tm.tm_hour - utc.tm_hour) * 60 + (tm.tm_min - utc.tm_min);
            if (tm.tm_year != utc.tm_year)
                minutes += tm.tm_year > utc.tm_year ? 1440 : -1440;
            else if (tm.tm_yday != utc.tm_yday)
                minutes += tm.tm_yday > utc.tm_yday ? 1440 : -1440;
            const int abs = minutes < 0 ? -minutes : minutes;
            std::snprintf(zone, sizeof(zone), "%c%02d:%02d", minutes < 0 ? '-' : '+',
                          (abs / 60) % 100, abs % 60);
            char out[64];
            std::snprintf(out, sizeof(out), "%s.%03d%s", date, ms, zone);
            return out;
        }

        // Standard error goes to the systemd journal: $JOURNAL_STREAM is then
        // "<device>:<inode>" of it (systemd.exec(5)).
        bool stderr_is_journal()
        {
#ifdef _WIN32
            return false;
#else
            const char *stream = std::getenv("JOURNAL_STREAM");
            struct stat st{};
            if (!stream || ::fstat(STDERR_FILENO, &st) != 0)
                return false;
            return std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino) == stream;
#endif
        }

        // Collects each thread's text until its line ends, then hands the
        // stamped line to the real buffer in one piece.
        class StampingBuf : public std::streambuf
        {
        public:
            StampingBuf(std::streambuf *out, const std::string &program)
                : out_(out), tag_(" " + host_name() + " " + program + "[" +
                                  std::to_string(process_id()) + "]: ") {}

        protected:
            int_type overflow(int_type c) override
            {
                if (traits_type::eq_int_type(c, traits_type::eof()))
                    return traits_type::not_eof(c);
                const char ch = traits_type::to_char_type(c);
                xsputn(&ch, 1);
                return c;
            }

            std::streamsize xsputn(const char *s, std::streamsize n) override
            {
                std::lock_guard<std::mutex> lk(mu_);
                std::string_view text(s, static_cast<std::size_t>(n));
                const auto id = std::this_thread::get_id();
                for (;;)
                {
                    const auto eol = text.find('\n');
                    if (eol == std::string_view::npos)
                        break;
                    std::string line;
                    if (const auto it = partial_.find(id); it != partial_.end())
                    {
                        line = std::move(it->second);
                        partial_.erase(it);
                    }
                    line.append(text.substr(0, eol));
                    text.remove_prefix(eol + 1);
                    if (line.empty())
                        continue; // a blank line says nothing in a log
                    line = log_timestamp() + tag_ + line + "\n";
                    out_->sputn(line.data(), static_cast<std::streamsize>(line.size()));
                    out_->pubsync();
                }
                if (!text.empty())
                    partial_[id].append(text);
                return n;
            }

            // std::cerr flushes after every `<<`; an unfinished line waits.
            int sync() override { return 0; }

        private:
            std::streambuf *out_;
            const std::string tag_;
            std::mutex mu_;
            std::map<std::thread::id, std::string> partial_;
        };
    } // namespace

    void stamp_log_lines(const std::string &program)
    {
        static std::atomic<bool> done{false};
        if (stderr_is_journal() || done.exchange(true))
            return;
        // Never freed: threads and destructors may log until the very end.
        std::cerr.rdbuf(new StampingBuf(std::cerr.rdbuf(), program));
    }

#ifdef _WIN32
    // ---------------------------------------------------------------------------
    // Windows only: UTF-8 <-> UTF-16
    // ---------------------------------------------------------------------------

    std::wstring utf8_to_wide(std::string_view utf8)
    {
        if (utf8.empty())
            return {};
        const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(),
                                            static_cast<int>(utf8.size()), nullptr, 0);
        if (n <= 0)
            return {};
        std::wstring wide(static_cast<std::size_t>(n), L'\0');
        ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                              wide.data(), n);
        return wide;
    }

    std::string wide_to_utf8(std::wstring_view wide)
    {
        if (wide.empty())
            return {};
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(),
                                            static_cast<int>(wide.size()), nullptr, 0,
                                            nullptr, nullptr);
        if (n <= 0)
            return {};
        std::string utf8(static_cast<std::size_t>(n), '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                              utf8.data(), n, nullptr, nullptr);
        return utf8;
    }

    std::wstring command_line(const std::vector<std::string> &args)
    {
        std::wstring out;
        for (const auto &arg : args)
        {
            if (!out.empty())
                out.push_back(L' ');
            const std::wstring a = utf8_to_wide(arg);
            if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos)
            {
                out += a;
                continue;
            }
            // Backslashes are literal except before a quote: double them
            // there (and before the closing quote), then escape the quote.
            out.push_back(L'"');
            std::size_t backslashes = 0;
            for (const wchar_t c : a)
            {
                if (c == L'\\')
                {
                    ++backslashes;
                    continue;
                }
                if (c == L'"')
                    out.append(backslashes * 2 + 1, L'\\');
                else
                    out.append(backslashes, L'\\');
                backslashes = 0;
                out.push_back(c);
            }
            out.append(backslashes * 2, L'\\');
            out.push_back(L'"');
        }
        return out;
    }
#endif
} // namespace agent::plugin::util
