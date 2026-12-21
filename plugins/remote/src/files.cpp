// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Files between the phone and the wrapped program — see files.h.
#include "files.h"

#include "common.h"
#include "output.h" // human_bytes

#include "platform/platform.h"

#include "agent/plugin_util.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace yrun
{
    namespace
    {
        bool is_dir(const std::string &path)
        {
            return os::is_dir(path);
        }

        std::string join_path(const std::string &dir, const std::string &name)
        {
            if (dir.empty())
                return name;
            const char last = dir.back();
            return last == '/' || last == os::path_separator() ? dir + name : dir + os::path_separator() + name;
        }

        std::string extension(std::string_view name)
        {
            const auto dot = name.rfind('.');
            if (dot == std::string_view::npos || dot == 0 || dot + 1 == name.size())
                return {};
            return lower(name.substr(dot + 1));
        }

        std::string extension_for_mime(const std::string &mime)
        {
            static const std::pair<const char *, const char *> kTable[] = {
                {"image/jpeg", "jpg"},
                {"image/png", "png"},
                {"image/gif", "gif"},
                {"image/webp", "webp"},
                {"image/heic", "heic"},
                {"image/heif", "heif"},
                {"audio/aac", "aac"},
                {"audio/mp4", "m4a"},
                {"audio/mpeg", "mp3"},
                {"audio/wav", "wav"},
                {"audio/opus", "opus"},
                {"audio/flac", "flac"},
                {"video/mp4", "mp4"},
                {"video/quicktime", "mov"},
                {"application/pdf", "pdf"},
                {"text/plain", "txt"},
            };
            const std::string m = lower(mime);
            for (const auto &[type, ext] : kTable)
            {
                if (m == type)
                    return ext;
            }
            return "bin";
        }

        // A component of a file name: no control characters, no slashes, and
        // none of the characters Windows refuses in a name (a ':' there would
        // even write to an alternate data stream), on every platform alike.
        std::string clean_component(std::string_view s)
        {
            std::string out;
            for (const char ch : s)
            {
                const auto u = static_cast<unsigned char>(ch);
                if (u < 0x20 || u == 0x7f || ch == '/' || ch == '\\')
                    continue;
                out.push_back(std::string_view("<>:\"|?*").find(ch) == std::string_view::npos ? ch : '_');
            }
            std::string name = trim(utf8_sanitize(out));
            // Windows drops trailing dots and spaces.
            while (!name.empty() && (name.back() == '.' || name.back() == ' '))
                name.pop_back();
            return name;
        }

        // CON, NUL, COM1, ... name a device on Windows, with any extension.
        bool reserved_device_name(const std::string &name)
        {
            const std::string stem = lower(name.substr(0, name.find('.')));
            static const char *const kNames[] = {"con", "prn", "aux", "nul"};
            for (const char *n : kNames)
            {
                if (stem == n)
                    return true;
            }
            return stem.size() == 4 && (starts_with(stem, "com") || starts_with(stem, "lpt")) &&
                   stem[3] >= '1' && stem[3] <= '9';
        }
    } // namespace

    std::string put_directory(const std::string &spec, const std::string &cwd, std::string *err)
    {
        auto fail = [&](const std::string &why)
        {
            if (err)
                *err = why;
            return std::string{};
        };
        if (spec == "cwd")
        {
            if (cwd.empty() || !is_dir(cwd))
                return fail("the program's current directory could not be found");
            return cwd;
        }
        if (spec == "tmp")
            return os::private_files_dir(err);
        const std::string path = resolve_path(spec, cwd);
        if (!is_dir(path))
            return fail("the directory " + path + " does not exist");
        return path;
    }

    std::string safe_file_name(std::string_view name, const std::string &mime, std::uint64_t unix_time)
    {
        // The last path component only, whichever separator the phone used.
        const auto cut = name.find_last_of("/\\");
        std::string base = clean_component(cut == std::string_view::npos ? name : name.substr(cut + 1));
        if (base == "." || base == "..")
            base.clear();
        if (reserved_device_name(base))
            base.insert(0, "_");
        if (base.empty())
        {
            const std::string m = lower(mime);
            const char *kind = starts_with(m, "image/") ? "image" : starts_with(m, "audio/") ? "audio"
                                                                                             : "file";
            char stamp[32];
            const std::time_t t = static_cast<std::time_t>(unix_time);
            std::tm tm{};
            agent::plugin::util::local_time(t, tm);
            std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
            return std::string(kind) + "-" + stamp + "." + extension_for_mime(mime);
        }
        constexpr std::size_t kMaxName = 200;
        if (base.size() > kMaxName)
        {
            const std::string ext = extension(base);
            const std::size_t keep = ext.size() < 20 ? ext.size() + 1 : 0; // ".ext"
            const std::string stem = base.substr(0, base.size() - keep);
            base = stem.substr(0, utf8_safe_cut(stem, kMaxName - keep)) + base.substr(base.size() - keep);
        }
        return base;
    }

    std::optional<SavedFile> save_new_file(const std::string &dir, const std::string &name,
                                           const std::string &bytes, bool private_file,
                                           std::string *err)
    {
        const auto dot = name.rfind('.');
        const bool has_ext = dot != std::string::npos && dot > 0;
        const std::string stem = has_ext ? name.substr(0, dot) : name;
        const std::string ext = has_ext ? name.substr(dot) : std::string{};
        for (int n = 1; n <= 999; ++n)
        {
            const std::string candidate = n == 1 ? name : stem + " (" + std::to_string(n) + ")" + ext;
            const std::string path = dir.size() > 1 ? join_path(dir, candidate) : dir + candidate;
            int error = 0;
            switch (os::write_new_file(path, bytes, private_file, &error))
            {
            case os::NewFile::Created:
                return SavedFile{path, candidate, bytes.size()};
            case os::NewFile::Exists:
                continue;
            case os::NewFile::Failed:
                break;
            }
            if (err)
                *err = "cannot write " + path + ": " + std::strerror(error);
            return std::nullopt;
        }
        if (err)
            *err = "too many files named " + name + " in " + dir;
        return std::nullopt;
    }

    std::string resolve_path(const std::string &arg, const std::string &cwd)
    {
        if (arg == "~")
            return os::home_dir();
        if (starts_with(arg, "~/") || (os::path_separator() != '/' && starts_with(arg, std::string("~") + os::path_separator())))
            return os::home_dir() + arg.substr(1);
        if (os::is_absolute_path(arg))
            return arg;
        return join_path(cwd.empty() ? "." : cwd, arg);
    }

    std::optional<std::string> read_file_for_phone(const std::string &path, const std::string &shown,
                                                   std::size_t max_bytes, std::string *err)
    {
        auto fail = [&](const std::string &why) -> std::optional<std::string>
        {
            if (err)
                *err = why;
            return std::nullopt;
        };
        std::string out;
        std::uint64_t size = 0;
        int error = 0;
        switch (os::read_regular_file(path, max_bytes, out, size, &error))
        {
        case os::ReadFile::Ok:
            return out;
        case os::ReadFile::Missing:
            return fail("no such file: " + shown);
        case os::ReadFile::Directory:
            return fail(shown + " is a directory. Name a file inside it.");
        case os::ReadFile::NotRegular:
            return fail(shown + " is not a regular file.");
        case os::ReadFile::TooBig:
            return fail(shown + " is " + human_bytes(static_cast<std::size_t>(size)) +
                        "; files up to " + human_bytes(max_bytes) + " can be sent.");
        case os::ReadFile::Empty:
            return fail(shown + " is empty.");
        case os::ReadFile::Failed:
            break;
        }
        return fail("cannot read " + shown + ": " + std::strerror(error));
    }

    std::string mime_for_name(std::string_view name)
    {
        static const std::pair<const char *, const char *> kTable[] = {
            // Pictures the apps show inline.
            {"jpg", "image/jpeg"},
            {"jpeg", "image/jpeg"},
            {"png", "image/png"},
            {"gif", "image/gif"},
            {"webp", "image/webp"},
            {"heic", "image/heic"},
            {"heif", "image/heif"},
            // Documents and text the phone can preview.
            {"pdf", "application/pdf"},
            {"txt", "text/plain"},
            {"log", "text/plain"},
            {"md", "text/markdown"},
            {"csv", "text/csv"},
            {"tsv", "text/tab-separated-values"},
            {"json", "application/json"},
            {"xml", "application/xml"},
            {"yaml", "text/plain"},
            {"yml", "text/plain"},
            {"toml", "text/plain"},
            {"ini", "text/plain"},
            {"html", "text/html"},
            {"htm", "text/html"},
            {"css", "text/css"},
            {"js", "text/plain"},
            {"ts", "text/plain"},
            {"py", "text/plain"},
            {"sh", "text/plain"},
            {"c", "text/plain"},
            {"h", "text/plain"},
            {"cpp", "text/plain"},
            {"hpp", "text/plain"},
            {"swift", "text/plain"},
            {"kt", "text/plain"},
            {"java", "text/plain"},
            {"go", "text/plain"},
            {"rs", "text/plain"},
            {"rtf", "application/rtf"},
            {"doc", "application/msword"},
            {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
            {"xls", "application/vnd.ms-excel"},
            {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
            {"ppt", "application/vnd.ms-powerpoint"},
            {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
            {"key", "application/vnd.apple.keynote"},
            {"pages", "application/vnd.apple.pages"},
            {"numbers", "application/vnd.apple.numbers"},
            // Archives and media, as files.
            {"zip", "application/zip"},
            {"gz", "application/gzip"},
            {"tgz", "application/gzip"},
            {"tar", "application/x-tar"},
            {"mp3", "audio/mpeg"},
            {"m4a", "audio/mp4"},
            {"aac", "audio/aac"},
            {"wav", "audio/wav"},
            {"mp4", "video/mp4"},
            {"mov", "video/quicktime"},
        };
        const std::string ext = extension(name);
        for (const auto &[e, mime] : kTable)
        {
            if (ext == e)
                return mime;
        }
        return "application/octet-stream";
    }

    std::optional<std::string> expand_put_prompt(const std::string &tmpl, const std::string &text,
                                                 const std::vector<std::string> &paths, const std::string &quote)
    {
        std::string files;
        for (const auto &p : paths)
        {
            if (!files.empty())
                files.push_back(' ');
            // Only simple shell words can be left bare. Single quotes keep
            // expansions, globbing, operators and history characters literal.
            const bool needs = p.empty() ||
                               p.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./-") !=
                                   std::string::npos;
            if (!needs)
            {
                files += p;
                continue;
            }
            // Aider reads "a b" as one argument and any other run of
            // non-blanks as one, quotes and backslashes included; there is
            // no escape for a double quote inside double quotes.
            if (quote == "double")
            {
                if (p.find('"') == std::string::npos)
                    files += "\"" + p + "\"";
                else if (p[0] != '"' && std::all_of(p.begin(), p.end(), [](char ch)
                                                     { return ch > ' ' && ch < 0x7f; }))
                    files += p; // a word of its own as it is
                else
                    return std::nullopt;
                continue;
            }
            files.push_back('\'');
            for (const char ch : p)
            {
                if (ch == '\'')
                    files += "'\\''"; // close the quote, escape the apostrophe, reopen it
                else
                    files.push_back(ch);
            }
            files.push_back('\'');
        }
        std::string out;
        for (std::size_t i = 0; i < tmpl.size();)
        {
            if (tmpl.compare(i, 7, "{files}") == 0)
            {
                out += files;
                i += 7;
            }
            else if (tmpl.compare(i, 6, "{text}") == 0)
            {
                out += text;
                i += 6;
            }
            else
                out.push_back(tmpl[i++]);
        }
        return trim(out);
    }

} // namespace yrun
