// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Shared helpers — see common.h.
#include "common.h"

#include "platform/platform.h"

#include "agent/plugin_util.h"

#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace yrun
{
    namespace util = agent::plugin::util;

    std::uint64_t unix_now()
    {
        return static_cast<std::uint64_t>(std::time(nullptr));
    }

    std::uint64_t mono_ms()
    {
        using namespace std::chrono;
        return static_cast<std::uint64_t>(
            duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    }

    std::string random_code(std::size_t n)
    {
        static constexpr char kAlphabet[] = "23456789ABCDEFGHJKMNPQRSTVWXYZ"; // 30 symbols
        std::string out;
        out.reserve(n);
        while (out.size() < n)
        {
            unsigned char buf[32];
            if (!util::random_bytes(buf, sizeof(buf)))
                std::abort(); // never hand out predictable handles
            for (unsigned char b : buf)
            {
                if (out.size() >= n)
                    break;
                if (b >= 240) // 240 = 8 * 30: reject to keep the distribution flat
                    continue;
                out.push_back(kAlphabet[b % 30]);
            }
        }
        return out;
    }

    bool ensure_private_dir(const std::string &path)
    {
        return os::ensure_private_dir(path);
    }

    std::string runtime_dir()
    {
        const std::string dir = os::runtime_base_dir();
        return ensure_private_dir(dir) ? dir : std::string{};
    }

    std::string state_dir()
    {
        const std::string dir = os::state_base_dir();
        ensure_private_dir(dir);
        return dir;
    }

    std::string config_dir()
    {
        return os::config_base_dir();
    }

    std::string agent_socket_path(const std::string &agent_name)
    {
        return runtime_dir() + os::path_separator() + agent_name + ".sock";
    }

    std::string self_exe_dir()
    {
        return util::parent_dir(self_exe_path());
    }

    std::string self_exe_path()
    {
        return util::executable_path();
    }

    std::string trim(std::string_view s)
    {
        std::size_t b = 0, e = s.size();
        while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
            ++b;
        while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
            --e;
        return std::string(s.substr(b, e - b));
    }

    std::vector<std::string> split(std::string_view s, char sep)
    {
        std::vector<std::string> out;
        std::size_t start = 0;
        while (true)
        {
            const auto pos = s.find(sep, start);
            if (pos == std::string_view::npos)
            {
                out.emplace_back(s.substr(start));
                return out;
            }
            out.emplace_back(s.substr(start, pos - start));
            start = pos + 1;
        }
    }

    bool starts_with(std::string_view s, std::string_view prefix)
    {
        return s.substr(0, prefix.size()) == prefix;
    }

    std::string lower(std::string_view s)
    {
        std::string out(s);
        for (auto &c : out)
        {
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        }
        return out;
    }

    namespace
    {
        // Length of the well-formed UTF-8 sequence starting at s[i], or 0.
        std::size_t utf8_seq_len(std::string_view s, std::size_t i)
        {
            const auto c = static_cast<unsigned char>(s[i]);
            std::size_t n = 0;
            std::uint32_t min = 0;
            if (c < 0x80)
                return 1;
            if ((c & 0xE0) == 0xC0)
            {
                n = 2;
                min = 0x80;
            }
            else if ((c & 0xF0) == 0xE0)
            {
                n = 3;
                min = 0x800;
            }
            else if ((c & 0xF8) == 0xF0)
            {
                n = 4;
                min = 0x10000;
            }
            else
                return 0;
            if (i + n > s.size())
                return 0;
            std::uint32_t cp = c & (0xFF >> (n + 1));
            for (std::size_t k = 1; k < n; ++k)
            {
                const auto cc = static_cast<unsigned char>(s[i + k]);
                if ((cc & 0xC0) != 0x80)
                    return 0;
                cp = (cp << 6) | (cc & 0x3F);
            }
            if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                return 0;
            return n;
        }
    } // namespace

    std::size_t utf8_safe_cut(std::string_view s, std::size_t max_bytes)
    {
        if (s.size() <= max_bytes)
            return s.size();
        std::size_t cut = max_bytes;
        // Step back over continuation bytes to the start of a sequence.
        while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
            --cut;
        return cut;
    }

    std::size_t utf8_invalid_bytes(std::string_view s)
    {
        std::size_t bad = 0;
        for (std::size_t i = 0; i < s.size();)
        {
            const std::size_t n = utf8_seq_len(s, i);
            if (n == 0)
            {
                ++bad;
                ++i;
            }
            else
            {
                i += n;
            }
        }
        return bad;
    }

    std::string utf8_sanitize(std::string_view s)
    {
        std::string out;
        out.reserve(s.size());
        for (std::size_t i = 0; i < s.size();)
        {
            const std::size_t n = utf8_seq_len(s, i);
            if (n == 0)
            {
                out += "\xEF\xBF\xBD";
                ++i;
            }
            else
            {
                out.append(s.substr(i, n));
                i += n;
            }
        }
        return out;
    }

    namespace
    {
        // Phone keyboards' "smart punctuation": curly quotes and dashes.
        constexpr std::string_view kLdquo = "\xE2\x80\x9C";  // “
        constexpr std::string_view kRdquo = "\xE2\x80\x9D";  // ”
        constexpr std::string_view kBdquo = "\xE2\x80\x9E";  // „
        constexpr std::string_view kLsquo = "\xE2\x80\x98";  // ‘
        constexpr std::string_view kRsquo = "\xE2\x80\x99";  // ’
        constexpr std::string_view kEmDash = "\xE2\x80\x94"; // —
        constexpr std::string_view kEnDash = "\xE2\x80\x93"; // –

        // If s[i..] starts a quote, its kind ('"' or '\'') and byte length.
        bool quote_at(std::string_view s, std::size_t i, char &kind, std::size_t &len)
        {
            if (s[i] == '"' || s[i] == '\'')
            {
                kind = s[i];
                len = 1;
                return true;
            }
            for (auto q : {kLdquo, kRdquo, kBdquo})
            {
                if (s.substr(i, q.size()) == q)
                {
                    kind = '"';
                    len = q.size();
                    return true;
                }
            }
            for (auto q : {kLsquo, kRsquo})
            {
                if (s.substr(i, q.size()) == q)
                {
                    kind = '\'';
                    len = q.size();
                    return true;
                }
            }
            return false;
        }
    } // namespace

    std::vector<std::string> tokenize(std::string_view s)
    {
        std::vector<std::string> out;
        std::string cur;
        bool in_token = false;
        char quote = 0;
        for (std::size_t i = 0; i < s.size();)
        {
            char kind = 0;
            std::size_t len = 0;
            const char c = s[i];
            if (quote)
            {
                if (quote_at(s, i, kind, len) && kind == quote)
                {
                    quote = 0;
                    i += len;
                    continue;
                }
                if (quote == '"' && c == '\\' && i + 1 < s.size())
                {
                    cur.push_back(s[i + 1]);
                    i += 2;
                    continue;
                }
                cur.push_back(c);
                ++i;
                continue;
            }
            if (quote_at(s, i, kind, len))
            {
                quote = kind;
                in_token = true;
                i += len;
                continue;
            }
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            {
                if (in_token)
                {
                    out.push_back(cur);
                    cur.clear();
                    in_token = false;
                }
                ++i;
                continue;
            }
            cur.push_back(c);
            in_token = true;
            ++i;
        }
        if (in_token)
            out.push_back(cur);
        return out;
    }

    std::string option_dashes(std::string_view tok)
    {
        for (auto dash : {kEmDash, kEnDash})
        {
            if (tok.substr(0, dash.size()) == dash)
                return "--" + std::string(tok.substr(dash.size()));
        }
        return std::string(tok);
    }

    std::string strip_outer_quotes(std::string_view s)
    {
        if (s.size() < 2)
            return std::string(s);
        char open_kind = 0, close_kind = 0;
        std::size_t open_len = 0, close_len = 0;
        if (!quote_at(s, 0, open_kind, open_len))
            return std::string(s);
        // Find a quote of the same kind that ends the string.
        for (std::size_t back = 1; back <= 3 && back < s.size(); ++back)
        {
            const std::size_t at = s.size() - back;
            if (at >= open_len && quote_at(s, at, close_kind, close_len) &&
                at + close_len == s.size() && close_kind == open_kind)
                return std::string(s.substr(open_len, at - open_len));
        }
        return std::string(s);
    }

    std::string ascii_punctuation(std::string_view s)
    {
        std::string out;
        out.reserve(s.size());
        for (std::size_t i = 0; i < s.size();)
        {
            char kind = 0;
            std::size_t len = 0;
            if (static_cast<unsigned char>(s[i]) == 0xE2 && quote_at(s, i, kind, len))
            {
                out.push_back(kind);
                i += len;
            }
            else if (s.substr(i, kEmDash.size()) == kEmDash)
            {
                out += "--";
                i += kEmDash.size();
            }
            else if (s.substr(i, kEnDash.size()) == kEnDash)
            {
                out += "-";
                i += kEnDash.size();
            }
            else if (s.substr(i, 3) == "\xE2\x80\xA6") // …
            {
                out += "...";
                i += 3;
            }
            else
            {
                out.push_back(s[i]);
                ++i;
            }
        }
        return out;
    }

    bool is_terminal_report(std::string_view s)
    {
        std::size_t i = 0;
        while (i < s.size())
        {
            if (s[i] != '\x1b' || i + 1 >= s.size())
                return false;
            const char kind = s[i + 1];
            if (kind == '[')
            {
                std::size_t j = i + 2;
                while (j < s.size() && static_cast<unsigned char>(s[j]) >= 0x20 &&
                       static_cast<unsigned char>(s[j]) <= 0x3F)
                    ++j;
                if (j >= s.size())
                    return false;
                const char fin = s[j];
                const std::string_view params = s.substr(i + 2, j - i - 2);
                if (params.empty() && fin == 'M' && j + 3 < s.size())
                {
                    i = j + 4; // X10 mouse: ESC [ M and three coordinate bytes
                    continue;
                }
                const bool mouse = !params.empty() && params[0] == '<' && (fin == 'M' || fin == 'm'); // SGR
                const bool focus = params.empty() && (fin == 'I' || fin == 'O');
                const bool report = fin == 'R' || fin == 'n' ||
                                    (fin == 'c' && !params.empty() && (params[0] == '?' || params[0] == '>')) ||
                                    (fin == 'u' && !params.empty() && params[0] == '?') ||
                                    (fin == 'y' && !params.empty() && params[0] == '?');
                if (!focus && !report && !mouse)
                    return false;
                i = j + 1;
            }
            else if (kind == ']' || kind == 'P')
            {
                // OSC / DCS reply, ended by BEL or ST.
                std::size_t j = i + 2;
                while (j < s.size() && s[j] != '\x07' &&
                       !(s[j] == '\x1b' && j + 1 < s.size() && s[j + 1] == '\\'))
                    ++j;
                if (j >= s.size())
                    return false;
                i = j + (s[j] == '\x07' ? 1 : 2);
            }
            else
                return false;
        }
        return !s.empty();
    }

    LineLog::~LineLog()
    {
        if (fp_)
            std::fclose(fp_);
    }

    bool LineLog::open(const std::string &path, bool echo_stderr)
    {
        std::lock_guard<std::mutex> lk(mu_);
        echo_ = echo_stderr;
        path_ = path;
        if (fp_)
            std::fclose(fp_);
        fp_ = os::open_append_private(path);
        return fp_ != nullptr;
    }

    void LineLog::write(const std::string &line)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (fp_)
        {
            std::fputs(line.c_str(), fp_);
            std::fputc('\n', fp_);
            std::fflush(fp_);
        }
        if (echo_)
        {
            std::fputs(line.c_str(), stderr);
            std::fputc('\n', stderr);
        }
    }

    LineLog &diag()
    {
        static LineLog log;
        return log;
    }

    void logf(const char *fmt, ...)
    {
        char msg[2048];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        util::local_time(now, tm);
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
        diag().write(std::string(stamp) + " [y-run] " + msg);
    }

} // namespace yrun
