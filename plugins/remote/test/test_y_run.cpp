// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// y-run unit tests — a small self-contained harness so the archive builds and
// tests with nothing but a compiler. Covers the deterministic pieces:
// command parsing, the single claim arbiter and
// typed fields, the terminal sanitizer, the screen model, guessed-prompt
// detection (with Claude Code dialog fixtures), output splitting/limits,
// profiles and the JSON codec. `--ask-sink` serves test_profile_hooks.cjs.
#include "ask_socket.h"
#include "asks.h"
#include "control.h"
#include "detect.h"
#include "files.h"
#include "json.h"
#include "mcp.h"
#include "output.h"
#include "parser.h"
#include "profile.h"
#include "pty_child.h"
#include "screen.h"
#include "common.h"
#include "platform/platform.h"

#include "agent/plugin_ipc.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <regex>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace
{
    int g_failures = 0;
    int g_checks = 0;
    const char *g_case = "";

#define CHECK(cond)                                                                           \
    do                                                                                        \
    {                                                                                         \
        ++g_checks;                                                                           \
        if (!(cond))                                                                          \
        {                                                                                     \
            ++g_failures;                                                                     \
            std::fprintf(stderr, "FAIL [%s] %s:%d: %s\n", g_case, __FILE__, __LINE__, #cond); \
        }                                                                                     \
    } while (0)

    struct Case
    {
        const char *name;
        std::function<void()> fn;
    };
    std::vector<Case> &cases()
    {
        static std::vector<Case> c;
        return c;
    }
    struct Register
    {
        Register(const char *n, std::function<void()> f) { cases().push_back({n, std::move(f)}); }
    };
#define TEST(name)                           \
    static void name();                      \
    static Register reg_##name(#name, name); \
    static void name()

    using namespace yrun;

    std::string join(const std::vector<std::string> &v)
    {
        std::string out;
        for (const auto &s : v)
            out += s + "\n";
        return out;
    }

    Profile test_profile()
    {
        std::string err;
        auto p = load_profile("generic", &err);
        CHECK(p.has_value());
        return *p;
    }

    // ------------------------------------------------------------------ json

    TEST(json_round_trip)
    {
        std::string err;
        auto v = json::Value::parse(R"({"a":1,"b":[true,null,"x\né"],"c":{"d":-2.5}})", &err);
        CHECK(v.has_value());
        CHECK(v->get_int("a") == 1);
        CHECK(v->find("b")->items().size() == 3);
        CHECK(v->find("b")->items()[2].as_string() == "x\n\xC3\xA9");
        CHECK(v->dump() == R"({"a":1,"b":[true,null,"x\né"],"c":{"d":-2.5}})");
        CHECK(!json::Value::parse("{\"a\":}", &err));
        CHECK(!json::Value::parse("[1,2", &err));
        CHECK(!json::Value::parse("{} x", &err));
        CHECK(json::quote("a\"b\x01") == "\"a\\\"b\\u0001\"");
    }

    // --------------------------------------------------------------- control

    TEST(control_parsing)
    {
        auto c = parse_command("run the tests please");
        CHECK(c.kind == CommandKind::Prompt);
        CHECK(c.text == "run the tests please");

        c = parse_command("/compact now");
        CHECK(c.kind == CommandKind::ChildCommand);
        CHECK(c.text == "/compact now");

        c = parse_command("//answer is my own command");
        CHECK(c.kind == CommandKind::ChildCommand);
        CHECK(c.text == "/answer is my own command");

        c = parse_command("/answer yremote_R7K4Q9 --select 3 --text \"My database\"");
        CHECK(c.kind == CommandKind::Answer);
        CHECK(c.handle == "yremote_R7K4Q9");
        CHECK(c.selects == std::vector<std::string>{"3"});
        CHECK(c.answer_text == "My database");

        c = parse_command("/answer yremote_X 2");
        CHECK(c.selects == std::vector<std::string>{"2"});
        CHECK(parse_command("/answer").kind == CommandKind::Invalid);
        for (const auto *flag : {"--select", "--text", "--field"})
        {
            c = parse_command(std::string("/answer yremote_X ") + flag);
            CHECK(c.kind == CommandKind::Invalid);
            CHECK(c.error.find("requires a value") != std::string::npos);
        }

        c = parse_command("/input r-ABC123 --text \"continue\"");
        CHECK(c.kind == CommandKind::Input);
        CHECK(c.handle == "r-ABC123");
        CHECK(c.text == "continue");
        c = parse_command("/input r-ABC123 two words");
        CHECK(c.text == "two words");

        c = parse_command("/stop r-ABC123");
        CHECK(c.kind == CommandKind::Stop);
        CHECK(c.handle == "r-ABC123");
        // Not a run handle: the child's own /stop command.
        c = parse_command("/stop the world");
        CHECK(c.kind == CommandKind::ChildCommand);
        CHECK(parse_command("/kill").kind == CommandKind::Kill);

        // Keys: /esc, /ctrl <key> (also "^C"), an optional run handle.
        c = parse_command("/esc");
        CHECK(c.kind == CommandKind::Control && c.text == "\x1b" && c.handle.empty());
        c = parse_command("/esc r-ABC123");
        CHECK(c.kind == CommandKind::Control && c.handle == "r-ABC123" && c.text == "\x1b");
        c = parse_command("/esc now"); // always the terminal's: Esc, then text
        CHECK(c.kind == CommandKind::Control && c.presses.size() == 2 && c.presses[1].bytes == "now");
        c = parse_command("/ctrl c");
        CHECK(c.kind == CommandKind::Control && c.text == "\x03");
        CHECK(parse_command("/ctrl Z").text == "\x1a");
        CHECK(parse_command("/ctrl ^C").text == "\x03");
        CHECK(parse_command("/ctrl \\").text == "\x1c"); // ^\ (quit)
        CHECK(parse_command("/ctrl ?").text == "\x7f");
        c = parse_command("/ctrl d r-ABC123");
        CHECK(c.kind == CommandKind::Control && c.text == "\x04" && c.handle == "r-ABC123");
        CHECK(parse_command("/ctrl").kind == CommandKind::Invalid);
        CHECK(parse_command("/ctrl cc").kind == CommandKind::Invalid);
        CHECK(parse_command("/ctrl 5").kind == CommandKind::Invalid);
        CHECK(parse_command("/ctrl 5").error.find("usage: /ctrl <key>") != std::string::npos);
        c = parse_command("/ctrl c and more");
        CHECK(c.kind == CommandKind::Control && c.text == "\x03"
                                                          "and more");
        CHECK(is_mutating(CommandKind::Control));
        c = parse_command("/screen");
        CHECK(c.kind == CommandKind::Screen);
        CHECK(c.text.empty()); // toggle
        c = parse_command("/screen show");
        CHECK(c.kind == CommandKind::Screen && c.text == "show");
        c = parse_command("/screen Hide"); // a phone may capitalise it
        CHECK(c.kind == CommandKind::Screen && c.text == "hide");
        CHECK(parse_command("/screen 2").kind == CommandKind::ChildCommand);
        CHECK(parse_command("/status").kind == CommandKind::Status);
        CHECK(parse_command("/resume").kind == CommandKind::Resume);
        CHECK(parse_command("/usr/bin/env").kind == CommandKind::ChildCommand);

        // Our command names and options in any case; the rest keeps its own.
        c = parse_command("/Ctrl C");
        CHECK(c.kind == CommandKind::Control && c.text == "\x03");
        CHECK(parse_command("/CTRL c").text == "\x03");
        CHECK(parse_command("/Esc").kind == CommandKind::Control);
        c = parse_command("/Answer yremote_R7K4Q9 --Select 3 --TEXT \"My Database\" --Field Env=Prod");
        CHECK(c.kind == CommandKind::Answer);
        CHECK(c.handle == "yremote_R7K4Q9");
        CHECK(c.selects == std::vector<std::string>{"3"});
        CHECK(c.answer_text == "My Database");
        CHECK((c.fields == std::vector<std::pair<std::string, std::string>>{{"Env", "Prod"}}));
        c = parse_command("/Input r-ABC123 --Text Continue");
        CHECK(c.kind == CommandKind::Input && c.text == "Continue");
        CHECK(parse_command("/Stop r-abc123").kind == CommandKind::Stop);
        CHECK(parse_command("/Screen Show").text == "show");
        CHECK(parse_command("/STATUS").kind == CommandKind::Status);
        CHECK(parse_command("/Help").kind == CommandKind::Help);
        c = parse_command("/Compact Now");
        CHECK(c.kind == CommandKind::ChildCommand && c.text == "/Compact Now");
        CHECK(!is_mutating(CommandKind::Screen));
        CHECK(is_mutating(CommandKind::Prompt));
    }

    TEST(control_key_sequences)
    {
        auto keys = [](const std::string &body)
        {
            const auto c = parse_command(body);
            return c.kind == CommandKind::Control ? c.text : "<" + std::string(command_name(c.kind)) + ">";
        };
        auto names = [](const std::string &body)
        {
            std::string out;
            for (const auto &p : parse_command(body).presses)
                out += (out.empty() ? "" : " ") + (p.name.empty() ? "\"" + p.bytes + "\"" : p.name);
            return out;
        };
        // Return is CR: what the key sends (the terminal makes it \n for a
        // program reading lines). \n would be Ctrl-J, a new line in Claude.
        CHECK(keys("/return") == "\r");
        CHECK(keys("\\return") == "\r");
        CHECK(keys("/Enter") == "\r");
        CHECK(keys("/tab") == "\t");
        // Arrows, on their own too.
        CHECK(keys("/up") == "\x1b[A");
        CHECK(keys("/DOWN") == "\x1b[B");
        CHECK(keys("\\right") == "\x1b[C");
        CHECK(keys("/left") == "\x1b[D");
        CHECK(names("/up /up /return r-ABC123") == "Up Up Return");
        CHECK(parse_command("/up /up /return r-ABC123").handle == "r-ABC123");
        CHECK(names("/return r-ABC123") == "Return");
        CHECK(parse_command("/return r-ABC123").handle == "r-ABC123");

        // Several Ctrl keys, any case, written \ or /.
        CHECK(keys("\\ctrl X \\ctrl S") == "\x18\x13");
        CHECK(names("\\ctrl X \\ctrl S") == "^X ^S");
        CHECK(keys("/CTRL x /Ctrl s") == "\x18\x13");
        CHECK(keys("\\ctrl-x\\ctrl-s") == "\x18\x13");
        // Anything between the modifier and its key.
        for (const char *b : {"/ctrl c", "/ctrl+c", "\\ctrl-C", "\\Ctrl_c", "\\ctrl:c", "\\ctrl + c", "\\ctrl ^C",
                              "\\ctrl^C", "\\ctrl\xE2\x80\x94"
                                          "c"})
            CHECK(keys(b) == "\x03");
        CHECK(keys("\\ctrl \\") == "\x1c"); // ^\, the key itself
        CHECK(keys("\\ctrl+^") == "\x1e");
        CHECK(keys("\\ctrl space") == std::string(1, '\0'));
        CHECK(keys("\\ctrl+up") == "\x1b[1;5A");

        // Shift, Alt (Meta: Esc first), Cmd (sent as Alt), and chains.
        CHECK(keys("/shift tab") == "\x1b[Z");
        CHECK(keys("\\Shift+Tab") == "\x1b[Z");
        CHECK(names("\\shift+tab") == "Shift+Tab");
        CHECK(keys("\\shift a") == "A");
        CHECK(keys("\\shift-up") == "\x1b[1;2A");
        CHECK(keys("\\shift+enter") == "\x1b\r");
        CHECK(keys("/alt b") == "\x1b"
                                "b");
        CHECK(keys("\\alt+B") == "\x1b"
                                 "B"); // Alt keeps the case: Alt+Shift+b
        CHECK(keys("/alt enter") == "\x1b\r");
        CHECK(keys("\\alt+.") == "\x1b.");
        CHECK(keys("\\alt backspace") == "\x1b\x7f");
        CHECK(keys("\\cmd+b") == "\x1b"
                                 "b");
        CHECK(names("\\cmd+b") == "Alt+b");
        CHECK(keys("\\ctrl+alt+x") == "\x1b\x18");
        CHECK(names("\\ctrl+alt+x") == "Ctrl+Alt+X");
        CHECK(keys("\\alt ctrl left") == "\x1b[1;7D");

        // Keys and text in one message: Esc, ":q!", Return (exit vi).
        auto c = parse_command("\\esc :q! \\return");
        CHECK(c.kind == CommandKind::Control);
        CHECK(names("\\esc :q! \\return") == "Esc \":q!\" Return");
        CHECK((c.presses.size() == 3 && c.presses[0].bytes == "\x1b" && c.presses[1].bytes == ":q!" &&
               c.presses[2].bytes == "\r"));
        CHECK(names("/esc :wq /return") == "Esc \":wq\" Return");
        // As the phone's command bar builds it: one key after another.
        CHECK(names("/esc /ctrl c /ctrl c /return") == "Esc ^C ^C Return");
        CHECK(keys("/esc /ctrl c /ctrl c /return") == "\x1b\x03\x03\r");
        CHECK(names("/esc /down /down /tab /return") == "Esc Down Down Tab Return");
        CHECK(names("\\esc:q!\\return") == "Esc \":q!\" Return");
        CHECK(names("\\esc\n:q!\n\\return") == "Esc \":q!\" Return"); // a phone's line breaks separate
        CHECK(names("\\ctrl+u echo  a b \\return") == "^U \"echo  a b\" Return");
        CHECK(names("\\esc :e src/tab \\return") == "Esc \":e src/tab\" Return"); // /key only as a word
        CHECK(names("\\esc :e /tmp/x \\return") == "Esc \":e /tmp/x\" Return");
        c = parse_command("\\esc :q! \\return r-ABC123");
        CHECK(c.handle == "r-ABC123");
        CHECK(c.presses.size() == 3);
        c = parse_command("\\esc :e r-notes.txt");
        CHECK(c.handle.empty());
        CHECK(c.presses.back().bytes == ":e r-notes.txt");

        // Not keys: other words, a key word inside a prompt, the escape.
        CHECK(keys("/escape") == "<command>");
        CHECK(keys("/tabs") == "<command>");
        CHECK(keys("/alternate") == "<command>");
        CHECK(keys("/upgrade") == "<command>");
        CHECK(keys("/up2") == "<command>");
        CHECK(keys("//esc") == "<command>");
        CHECK(keys("\\n is a newline") == "<prompt>");
        CHECK(keys("explain \\tab please") == "<prompt>");
        CHECK(keys("\\ctrlc") == "<prompt>");

        // Ours, but no key it can send.
        for (const char *b : {"/ctrl", "/ctrl 5", "/ctrl cc", "/ctrl+tab", "/shift 1", "/alt", "\\ctrl alt",
                              "\\esc \\ctrl 5", "\\esc a\nb \\return", "\\esc a\tb"})
            CHECK(keys(b) == "<invalid>");
        CHECK(parse_command("/ctrl+tab").error.find("Ctrl+Tab cannot be sent") != std::string::npos);
        CHECK(parse_command("\\esc a\nb").error.find("\\return") != std::string::npos);
    }

    TEST(control_tolerates_phone_punctuation)
    {
        // iOS "smart punctuation": -- becomes an em dash, quotes curl.
        auto c = parse_command("/input r-38EED9 \xE2\x80\x94text \xE2\x80\x9Cls -la\xE2\x80\x9D");
        CHECK(c.kind == CommandKind::Input);
        CHECK(c.handle == "r-38EED9");
        CHECK(c.text == "ls -la");
        c = parse_command("/input r-38EED9 --text 'pwd'");
        CHECK(c.text == "pwd");
        c = parse_command("/answer yremote_X \xE2\x80\x94select 3 \xE2\x80\x94text \xE2\x80\x9CMy database\xE2\x80\x9D");
        CHECK(c.kind == CommandKind::Answer);
        CHECK(c.selects == std::vector<std::string>{"3"});
        CHECK(c.answer_text == "My database");
        // A lone em dash in ordinary text is not an option.
        c = parse_command("/input r-38EED9 echo a \xE2\x80\x94 b");
        CHECK(c.text == "echo a \xE2\x80\x94 b");
        CHECK(parse_command("/stop R-38EED9").kind == CommandKind::Stop);
    }

    TEST(punctuation_helpers)
    {
        CHECK(ascii_punctuation("echo \xE2\x80\x9Chi\xE2\x80\x9D \xE2\x80\x98x\xE2\x80\x99 \xE2\x80\x94"
                                "all \xE2\x80\x93n\xE2\x80\xA6") ==
              "echo \"hi\" 'x' --all -n...");
        CHECK(ascii_punctuation("plain ascii") == "plain ascii");
        CHECK(strip_outer_quotes("\xE2\x80\x9Cls\xE2\x80\x9D") == "ls");
        CHECK(strip_outer_quotes("\"ls\"") == "ls");
        CHECK(strip_outer_quotes("\"ls") == "\"ls");
        CHECK(option_dashes("\xE2\x80\x94select") == "--select");
        CHECK(tokenize("a \xE2\x80\x9C"
                       "b c\xE2\x80\x9D d") == (std::vector<std::string>{"a", "b c", "d"}));
        std::string err;
        CHECK(load_profile("shell", &err)->ascii_punctuation);
        CHECK(!load_profile("generic", &err)->ascii_punctuation);
    }

    TEST(profile_for_command_picks_the_programs_profile)
    {
        using V = std::vector<std::string>;
        CHECK(profile_for_command(V{"claude"}) == "claude");
        CHECK(profile_for_command(V{"codex"}) == "codex");
        CHECK(profile_for_command(V{"/usr/local/bin/codex", "resume", "--last"}) == "codex");
        CHECK(profile_for_command(V{"codex", "-p", "review", "fix the tests"}) == "codex");
        CHECK(profile_for_command(V{"codex", "--", "login"}) == "codex");
        CHECK(profile_for_command(V{"codex", "exec", "explain this diff"}) == "generic");
        CHECK(profile_for_command(V{"codex", "--cd", "project", "review"}) == "generic");
        CHECK(profile_for_command(V{"codex", "login"}) == "generic");
        CHECK(profile_for_command(V{"codex", "--remote=unix://"}) == "generic");
        CHECK(profile_for_command(V{"copilot"}) == "copilot");
        CHECK(profile_for_command(V{"/opt/homebrew/bin/copilot", "--continue"}) == "copilot");
        CHECK(profile_for_command(V{"copilot", "--model", "test", "-i", "help"}) == "copilot");
        CHECK(profile_for_command(V{"copilot", "-C", "project", "login"}) == "generic");
        CHECK(profile_for_command(V{"copilot", "-p", "summarize"}) == "generic");
        CHECK(profile_for_command(V{"copilot", "--prompt=hello"}) == "generic");
        CHECK(profile_for_command(V{"copilot", "--acp"}) == "generic");
        CHECK(profile_for_command(V{"copilot", "--connect=abcd"}) == "generic");
        CHECK(profile_for_command(V{"agy"}) == "agy");
        CHECK(profile_for_command(V{"/opt/bin/agy", "--model", "login", "-c"}) == "agy");
        CHECK(profile_for_command(V{"agy", "-i", "help", "--mode=plan"}) == "agy");
        CHECK(profile_for_command(V{"agy", "-p", "summarize"}) == "generic");
        CHECK(profile_for_command(V{"agy", "--print=hello"}) == "generic");
        CHECK(profile_for_command(V{"agy", "--add-dir", "x", "acp"}) == "generic");
        CHECK(profile_for_command(V{"agy", "--hub"}) == "generic");
        CHECK(profile_for_command(V{"agy", "--server"}) == "generic");
        CHECK(profile_for_command(V{"agy", "--no-server"}) == "agy");
        CHECK(profile_for_command(V{"/usr/local/bin/aider", "--no-pretty"}) == "aider");
        CHECK(profile_for_command(V{"my_agent.py"}) == "generic");
        CHECK(profile_for_command(V{"python3", "x.py"}) == "generic");
        CHECK(profile_for_command(V{"generic"}) == "generic");
        CHECK(profile_for_command(V{}) == "generic");
        const bool windows = os::platform_id() == "windows";
        // shell.json is for macOS and Linux; cmd and powershell for Windows.
        const std::string shell = windows ? "generic" : "shell";
        CHECK(profile_for_command(V{"zsh"}) == shell);
        CHECK(profile_for_command(V{"/bin/bash", "-l"}) == shell);
        CHECK(profile_for_command(V{"-zsh"}) == shell);
        CHECK(profile_for_command(V{"bash", "--login", "--norc"}) == shell);
        // A POSIX shell's options are case-sensitive: -C is noclobber.
        CHECK(profile_for_command(V{"bash", "-C"}) == shell);
        CHECK(profile_for_command(V{"bash", "-lC"}) == shell);
        // A shell running a command or a script runs a program, not a prompt.
        CHECK(profile_for_command(V{"/bin/sh", "-c", "read x"}) == "generic");
        CHECK(profile_for_command(V{"bash", "-lc", "make"}) == "generic");
        CHECK(profile_for_command(V{"bash", "build.sh"}) == "generic");
        CHECK(profile_for_command(V{"pwsh"}) == (windows ? "powershell" : "generic"));
        CHECK(profile_for_command(V{"powershell", "-Command", "dir"}) == "generic");
        CHECK(profile_for_command(V{"cmd"}) == (windows ? "cmd" : "generic"));
        CHECK(profile_for_command(V{"cmd", "/c", "dir"}) == "generic");
        CHECK(is_interactive_shell(V{"cmd", "/k", "echo hi"}));
        CHECK(!is_interactive_shell(V{"claude"}));
    }

    // ------------------------------------------------------------------ asks

    Ask make_ask(AskRegistry &reg, std::uint64_t now)
    {
        Ask a;
        a.id = "yremote_TEST01";
        a.run = "r-RUN001";
        a.kind = "choice";
        a.question = "Which database?";
        a.options = {{"pg", "Postgres"}, {"sqlite", "SQLite"}};
        a.allow_other = true;
        a.sessions = {"s1", "s2"};
        a.expires_mono = now + 60000;
        a.expires_unix = 1000 + 60;
        reg.create(a);
        return a;
    }

    TEST(asks_single_arbiter)
    {
        AskRegistry reg;
        make_ask(reg, 0);
        // Invalid, then valid: exactly one claim.
        auto r = reg.claim("yremote_TEST01", "s1", "r-RUN001", {"7"}, "", 10);
        CHECK(!r.ok);
        CHECK(r.error == "invalid_selection");
        r = reg.claim("yremote_TEST01", "s1", "r-RUN001", {"2"}, "", 10);
        CHECK(r.ok);
        CHECK(r.ask->selected == std::vector<std::string>{"sqlite"});
        // Second phone at the same moment: already answered.
        r = reg.claim("yremote_TEST01", "s2", "r-RUN001", {"1"}, "", 11);
        CHECK(!r.ok);
        CHECK(r.error == "already_answered");
    }

    TEST(asks_validation)
    {
        AskRegistry reg;
        make_ask(reg, 0);
        CHECK(reg.claim("yremote_NOPE", "s1", "r-RUN001", {"1"}, "", 1).error == "unknown_request");
        CHECK(reg.find("YREMOTE_test01") == reg.find("yremote_TEST01")); // typed in any case
        CHECK(reg.find("YREMOTE_test01") != nullptr);
        CHECK(reg.claim("yremote_TEST01", "s9", "r-RUN001", {"1"}, "", 1).error == "not_for_this_session");
        CHECK(reg.claim("yremote_TEST01", "s1", "r-OLDRUN", {"1"}, "", 1).error == "stale_run");
        CHECK(reg.claim("yremote_TEST01", "s1", "r-RUN001", {"1", "2"}, "", 1).error == "invalid_selection");
        // "Other" needs text; with text it is accepted.
        CHECK(reg.claim("yremote_TEST01", "s1", "r-RUN001", {}, "", 1).error == "invalid_selection");
        auto r = reg.claim("yremote_TEST01", "s1", "r-RUN001", {}, "MariaDB", 1);
        CHECK(r.ok);
        CHECK(r.ask->selected == std::vector<std::string>{"other"});
        CHECK(r.ask->text == "MariaDB");
    }

    TEST(asks_expiry_and_keys)
    {
        AskRegistry reg;
        make_ask(reg, 0);
        CHECK(reg.next_deadline() == 60000);
        CHECK(reg.claim("yremote_TEST01", "s1", "r-RUN001", {"PG"}, "", 60001).error == "expired");
        AskRegistry reg2;
        make_ask(reg2, 0);
        auto r = reg2.claim("yremote_TEST01", "s1", "r-RUN001", {"PG"}, "", 5);
        CHECK(r.ok);                        // option keys match case-insensitively
        CHECK(reg2.expire(100000).empty()); // claimed asks do not expire
    }

    TEST(asks_keep_claim_while_waiting_for_text_field)
    {
        AskRegistry reg;
        make_ask(reg, 0);
        auto claim = reg.claim("yremote_TEST01", "s1", "r-RUN001", {}, "MariaDB", 1);
        CHECK(claim.ok);
        for (std::size_t i = 0; i < AskRegistry::kMaxKept; ++i)
        {
            Ask closed;
            closed.id = "closed_" + std::to_string(i);
            closed.state = AskState::Applied;
            reg.create(std::move(closed));
        }
        CHECK(reg.size() == AskRegistry::kMaxKept);
        CHECK(reg.find("yremote_TEST01") == claim.ask);
        CHECK(reg.claim("yremote_TEST01", "s2", "r-RUN001", {"1"}, "", 2).error == "already_answered");
    }

    TEST(asks_rendering)
    {
        AskRegistry reg;
        Ask a = make_ask(reg, 0);
        const std::string text = render_ask_text(a, "builder", 1000);
        CHECK(text.find("Request yremote_TEST01") != std::string::npos);
        CHECK(text.find("1) Postgres\n2) SQLite\n3) Other") != std::string::npos);
        CHECK(text.find("/builder /answer yremote_TEST01 --select N") != std::string::npos);
        auto card = ask_card(a, "builder");
        CHECK(card.get_string("type") == "ask");
        CHECK(card.get_string("origin") == "api");
        CHECK(card.get_string("state") == "pending");
        CHECK(!card.contains("deny"));
        Ask approval;
        approval.options = {{"approve", "Approve"}, {"deny", "Deny"}};
        CHECK(ask_card(approval, "x").get_string("deny") == "deny");
    }

    TEST(asks_subject)
    {
        CHECK(valid_subject("user-42"));
        CHECK(valid_subject("ana@example.com"));
        CHECK(valid_subject(std::string(kMaxSubjectBytes, 'x')));
        CHECK(!valid_subject(""));
        CHECK(!valid_subject(std::string(kMaxSubjectBytes + 1, 'x')));
        CHECK(!valid_subject("a\nb"));
        CHECK(!valid_subject("a\x7f"));
        AskRegistry reg;
        Ask a = make_ask(reg, 0);
        CHECK(!ask_card(a, "approvals").contains("subject")); // none: no field
        a.subject = "user-42";
        CHECK(ask_card(a, "approvals").get_string("subject") == "user-42");
    }

    // -------------------------------------------------------------- sanitizer

    std::vector<std::string> sanitize(const std::string &raw, std::string *partial = nullptr)
    {
        TermSanitizer s;
        std::vector<std::string> lines;
        s.feed(raw, lines);
        if (partial)
            *partial = s.partial();
        return lines;
    }

    TEST(sanitizer_survives_broken_sequences)
    {
        // A string that is never closed (a stray "ESC ]" in a file being
        // printed) ends with its line, not with the session's output.
        CHECK(join(sanitize("a\n\x1b]junk\nline2\nline3\n")) == "a\n\nline2\nline3\n");
        // CAN and SUB cancel a string or a sequence.
        CHECK(join(sanitize("\x1b]0;title\x18x\n")) == "x\n");
        CHECK(join(sanitize("\x1b[31\x1ay\n")) == "y\n");
        // A control inside a sequence is executed and the sequence goes on
        // (here to its final byte, "t", as on a terminal).
        CHECK(join(sanitize("one\x1b[3\ntwo\n")) == "one\nwo\n");
        // An ESC inside a sequence starts a new one.
        CHECK(join(sanitize("x\x1b[\x1b[31mred\n")) == "xred\n");
    }

    TEST(sanitizer_controls)
    {
        // Colours and cursor motion vanish.
        CHECK(join(sanitize("\x1b[1;32mok\x1b[0m done\n")) == "ok done\n");
        // Spinners collapse to their final state.
        CHECK(join(sanitize("working |\rworking /\rworking -\rworking done\n")) == "working done\n");
        // CRLF is a newline, not an overwrite.
        CHECK(join(sanitize("a\r\nb\r\n")) == "a\nb\n");
        // Title (OSC 0) and clipboard (OSC 52) never leave; hyperlink text stays.
        CHECK(join(sanitize("\x1b]0;evil title\x07x\n")) == "x\n");
        CHECK(join(sanitize("\x1b]52;c;c2VjcmV0\x1b\\y\n")) == "y\n");
        CHECK(join(sanitize("\x1b]8;;https://example.com\x1b\\link\x1b]8;;\x1b\\\n")) == "link\n");
        // Backspace edits.
        CHECK(join(sanitize("abc\b\bX\n")) == "aX\n");
        // A prompt without newline is the partial line.
        std::string partial;
        sanitize("Continue? [y/N] ", &partial);
        CHECK(partial == "Continue? [y/N] ");
        // Escape sequences split across feeds.
        TermSanitizer s;
        std::vector<std::string> lines;
        s.feed("\x1b[3", lines);
        s.feed("1mred\x1b", lines);
        s.feed("[0m\n", lines);
        CHECK(join(lines) == "red\n");
    }

    TEST(sanitizer_cr_returns_to_the_terminal_row)
    {
        auto wrapped = [](const std::string &raw)
        {
            TermSanitizer s;
            s.set_cols(10);
            std::vector<std::string> lines;
            s.feed(raw, lines);
            return join(lines);
        };
        // A line editor's echo, wrapped at the margin by readline (" \r") and
        // by zle (" \r", erase, redraw), keeps its first row.
        CHECK(wrapped("$ echo abc \rdefghijk\r\n") == "$ echo abcdefghijk\n");
        CHECK(wrapped("$ echo abc \r\x1b[Kd\rdefghijk\r\n") == "$ echo abcdefghijk\n");
        // A row that is merely full has not wrapped: a CR rewrites it.
        CHECK(wrapped("0123456789\rdone\n") == "done\n");
        CHECK(wrapped("working |\rworking done\n") == "working done\n");
        // Wide characters take two columns.
        const std::string wide = "\xE6\x97\xA5"; // 日
        CHECK(wrapped(wide + wide + wide + wide + wide + "\rx\n") == "x\n");
        CHECK(wrapped(wide + wide + wide + wide + wide + " \rx\n") == wide + wide + wide + wide + wide + "x\n");
    }

    TEST(sanitizer_expands_tabs_to_the_terminal_stops)
    {
        // `ls` aligns its columns with tabs; they go as the spaces the
        // terminal shows (stops of 8), not as tabs the phones lay out at
        // stops of their own.
        CHECK(join(sanitize("a\tbb\tccc\n1234567\tx\n12345678\ty\n")) ==
              "a       bb      ccc\n1234567 x\n12345678        y\n");
        const std::string wide = "\xE6\x97\xA5"; // 日: two columns
        CHECK(join(sanitize(wide + "\tz\n")) == wide + "      z\n");
        // After a CR a tab only moves the cursor: the columns it passed stay.
        CHECK(join(sanitize("ab\tcd\r\tx\n")) == "ab      x\n");
        CHECK(join(sanitize("ab\tcd\r\x1b[10Ce\n")) == "ab      cde\n");
        auto wrapped = [](const std::string &raw)
        {
            TermSanitizer s;
            s.set_cols(10);
            std::vector<std::string> lines;
            s.feed(raw, lines);
            return join(lines);
        };
        // Stops count from the start of the terminal row, and the right
        // margin stops a tab.
        CHECK(wrapped("abcdefghijk\tl\n") == "abcdefghijk       l\n");
        CHECK(wrapped("abcdef\tg\n") == "abcdef  g\n");
        CHECK(wrapped("abcdefghi\tj\n") == "abcdefghij\n");
    }

    TEST(sanitizer_alt_screen_and_long_lines)
    {
        TermSanitizer s;
        std::vector<std::string> lines;
        s.feed("\x1b[?1049h", lines);
        CHECK(s.alt_screen());
        s.feed("\x1b[?1049l", lines);
        CHECK(!s.alt_screen());
        // One huge line with no newline stays bounded.
        std::string huge(TermSanitizer::kMaxLineBytes * 3 + 10, 'x');
        lines.clear();
        s.feed(huge, lines);
        CHECK(lines.size() == 3);
        CHECK(s.partial().size() == 10);
    }

    TEST(sanitizer_caps_cursor_counts)
    {
        // A crafted count (a file shown with `cat`) moves the cursor no
        // further than a terminal would, and allocates nothing like it.
        auto run = [](int cols, bool rendered, const std::string &raw, std::size_t *bytes)
        {
            TermSanitizer s;
            s.set_cols(cols);
            if (rendered)
                s.set_rendered(true, 24);
            std::vector<std::string> lines;
            s.feed(raw, lines);
            std::size_t n = s.partial().size();
            for (const auto &l : lines)
                n += l.size();
            *bytes = n;
            return s.partial();
        };
        std::size_t bytes = 0;
        // Width known: forward stops at the last column.
        CHECK(run(80, false, "\r\x1b[300000000Cx", &bytes) == std::string(79, ' ') + "x");
        CHECK(run(80, false, "\r\x1b[2147483647Cx", &bytes) == std::string(79, ' ') + "x");
        CHECK(run(80, false, "\r\x1b[99999999999999999999Cx", &bytes) == std::string(79, ' ') + "x");
        // Width unknown: bounded by the line cap.
        run(0, false, "\r\x1b[300000000Cx", &bytes);
        CHECK(bytes <= TermSanitizer::kMaxLineBytes + 1);
        run(0, false, "\r\x1b[2147483647C\x1b[2147483647C\x1b[2147483647Cx", &bytes);
        CHECK(bytes <= TermSanitizer::kMaxLineBytes + 1);
        // A rendering terminal's CUF (runs of spaces) and CUP stay bounded too.
        std::string many;
        for (int i = 0; i < 1000; ++i)
            many += "\x1b[2147483647C";
        run(80, true, "a" + many + "b", &bytes);
        CHECK(bytes <= 81);
        run(0, true, "a" + many + "b", &bytes);
        CHECK(bytes <= TermSanitizer::kMaxLineBytes + 2);
        CHECK(run(80, true, "\x1b[2147483647;2147483647Hx", &bytes).size() <= 81);
        // Ordinary counts are unchanged.
        CHECK(run(80, false, "ab\r\x1b[4Cx", &bytes) == "ab  x");
    }

    TEST(sanitizer_line_editor_redraws)
    {
        auto run = [](const std::string &raw)
        {
            TermSanitizer s;
            s.set_cols(80);
            std::vector<std::string> lines;
            s.feed(raw, lines);
            return join(lines);
        };
        // prompt_toolkit reserves rows under its prompt (newlines, then back
        // up): they were never output.
        CHECK(run("Add file? [Yes]: \r\r\n\r\r\n\r\r\n\x1b[3A\x1b[18Cy\r\n") == "Add file? [Yes]: \ny\n");
        // Blank lines that text follows are kept (a row of spaces is blank).
        CHECK(run("a\n\n\nb\n") == "a\n\n\nb\n");
        CHECK(run("a\n   \nb\n") == "a\n\nb\n");
        CHECK(run(">\r\r\n\r\r\n \r\r\n\x1b[0m \x08\x1b[3Ax\n") == ">\nx\n");
        // Up onto rows already mirrored: an unchanged redraw is not mirrored
        // again, a changed row is (prompt_toolkit redrawing a long prompt;
        // rich's live window rewriting its last lines).
        CHECK(run("> long prompt\r\r\n\r\r\n\r\r\n \x1b[3A\x1b[13D> long prompt\r\r\nanswer\r\n") ==
              "> long prompt\nanswer\n");
        CHECK(run("one\ntwo\nthr\x1b[2A\rone\ntwo!\nthree\n") == "one\ntwo\ntwo!\nthree\n");
        CHECK(run("one\ntwo\n\x1b[2A\rONE\ntwo\nnext\n") == "one\ntwo\nONE\nnext\n");
        // Back to the start of the row (as far as the cursor came, or CHA 1)
        // and the prompt drawn again: one copy, not two.
        CHECK(run("> hi\x1b[4D> hi there\r\n") == "> hi there\n");
        CHECK(run("> hi\x1b[1G> hi there\r\n") == "> hi there\n");
        // A shorter move is an edit inside the line: left alone.
        CHECK(run("abc\x1b[1Dd\n") == "abcd\n");
        // Back to after the prompt (CR, then forward) and the rest typed in
        // place: the prompt and the first key stay (goose echoing typed text).
        CHECK(run("\r\x1b[K> R\r\x1b[3Cun this\r\n") == "> Run this\n");
        CHECK(run("> \x1b[2mEnter to send\x1b[0m\r\x1b[2CRun\r\n") == "> Run\n");
        CHECK(run("ab\r\x1b[4Cx\n") == "ab  x\n");
    }

    // ------------------------------------------------------------- formatting

    TEST(format_splits_at_lines_and_never_inside_utf8)
    {
        std::vector<std::string> lines;
        for (int i = 0; i < 200; ++i)
            lines.push_back("line " + std::to_string(i) + " \xC3\xA9\xC3\xA9\xC3\xA9 " + std::string(20, 'z'));
        auto msgs = format_output(lines, "box", 1000);
        CHECK(msgs.size() > 1);
        for (std::size_t i = 0; i < msgs.size(); ++i)
        {
            CHECK(msgs[i].size() <= 1000);
            CHECK(msgs[i].rfind("box \xC2\xB7 " + std::to_string(i + 1) + "/" + std::to_string(msgs.size()), 0) == 0);
            CHECK(msgs[i].find("\n```\n") != std::string::npos);
            CHECK(msgs[i].size() >= 3 && msgs[i].compare(msgs[i].size() - 3, 3, "```") == 0);
            CHECK(utf8_invalid_bytes(msgs[i]) == 0);
        }
        // Deterministic.
        CHECK(format_output(lines, "box", 1000) == msgs);
        // One long line: hard split, still valid UTF-8.
        std::string longline;
        for (int i = 0; i < 2000; ++i)
            longline += "\xE2\x82\xAC"; // €
        msgs = format_output({longline}, "box", 700);
        CHECK(msgs.size() > 1);
        for (const auto &m : msgs)
            CHECK(utf8_invalid_bytes(m) == 0);
        // A single small batch has no part counter.
        CHECK(format_output({"hi"}, "box", 4000) == std::vector<std::string>{"box\n```\nhi\n```"});
    }

    TEST(format_drops_blank_messages_and_runs)
    {
        // Nothing but blank or whitespace-only lines: no message at all.
        CHECK(format_output({}, "aider", 4000).empty());
        CHECK(format_output({"", "      ", "\t", ""}, "aider", 4000).empty());
        // At most one blank line in a row, none at either end.
        CHECK(format_output({"", "  ", "a", "", "    ", "", "b", "   ", ""}, "aider", 4000) ==
              std::vector<std::string>{"aider\n```\na\n\nb\n```"});
        std::vector<std::string> padded(5000, "      ");
        padded.push_back("text");
        CHECK(format_output(padded, "aider", 4000) == std::vector<std::string>{"aider\n```\ntext\n```"});
        // Answers too.
        CHECK(format_answer("Done.\n\n\n\n   \n\nNext.\n\n\n", "claude", 16384, 4) ==
              std::vector<std::string>{"Done.\n\nNext."});
        CHECK(format_answer("\n\n  \n\t\n", "claude", 16384, 4).empty());
    }

    TEST(pipeline_sends_no_blank_messages)
    {
        // A burst of blank and space-only lines, flushed on its own, sends
        // nothing; the text after it goes without them.
        OutputPipeline p(test_profile(), "aider");
        std::string blank;
        for (int i = 0; i < 3000; ++i)
            blank += i % 2 ? "\r\n" : "      \r\n";
        p.on_bytes(blank, 0);
        CHECK(p.poll(5000).empty());
        p.on_bytes("\r\n\r\n\r\nanswer\r\n\r\n\r\n\r\nmore\r\n", 6000);
        CHECK(p.poll(9000) == std::vector<std::string>{"aider\n```\nanswer\n\nmore\n```"});
    }

    TEST(pipeline_sends_long_lines_as_terminal_rows)
    {
        // A paragraph streamed as one line (aider's answers) goes out as the
        // rows a terminal that wide showed — never one row thousands wide.
        OutputPipeline p(test_profile(), "aider");
        p.set_cols(20);
        p.on_bytes(std::string(45, 'a') + "\r\nshort\r\n", 0);
        CHECK(p.poll(5000) == std::vector<std::string>{"aider\n```\n" + std::string(20, 'a') + "\n" +
                                                       std::string(20, 'a') + "\n" + std::string(5, 'a') +
                                                       "\nshort\n```"});
        // Columns, not bytes: a wide character that does not fit starts the next row.
        p.on_bytes(std::string(19, 'b') + "\xE5\xAD\x97" + "c\r\n", 6000); // 字
        CHECK(p.poll(11000) == std::vector<std::string>{"aider\n```\n" + std::string(19, 'b') + "\n\xE5\xAD\x97" +
                                                        "c\n```"});
        // Width unknown: as it came.
        OutputPipeline wide(test_profile(), "aider");
        wide.on_bytes(std::string(300, 'z') + "\r\n", 0);
        CHECK(wide.poll(5000) == std::vector<std::string>{"aider\n```\n" + std::string(300, 'z') + "\n```"});
    }

    TEST(neutralize_untrusted_output)
    {
        const std::string n = neutralize("```\n[[approve:x]]\n> PRIORITY high");
        CHECK(n.find("```") == std::string::npos);
        CHECK(n.find("[[") == std::string::npos);
        CHECK(n.find("\n> PRIORITY") == std::string::npos);
        CHECK(n.find("PRIORITY high") != std::string::npos);
    }

    // --------------------------------------------------------------- pipeline

    TEST(pipeline_idle_flush_includes_prompt)
    {
        OutputPipeline p(test_profile(), "box");
        p.on_bytes("building...\nContinue? [y/N] ", 1000);
        CHECK(p.poll(3900).empty()); // not idle yet: the quiet gap is 3 s
        auto msgs = p.poll(4000);
        CHECK(msgs.size() == 1);
        CHECK(!msgs.empty() && msgs[0].find("Continue? [y/N]") != std::string::npos);
        CHECK(p.last_line() == "Continue? [y/N] ");
    }

    TEST(zz_debug_cmd_pipeline)
    {
        std::string err;
        const auto profile = load_profile("cmd", &err);
        CHECK(profile.has_value());
        OutputPipeline p(*profile, "box");
        p.set_cols(120);
        p.set_rendered(true, 40);
        auto show = [&](const char *what, std::uint64_t t)
        {
            for (const auto &m : p.poll(t))
            {
                std::string e = m;
                for (std::size_t i; (i = e.find('\n')) != std::string::npos;)
                    e.replace(i, 1, " | ");
                std::printf("[%s] MSG: %s\n", what, e.c_str());
            }
            std::printf("[%s] prompt=<%s>\n", what, p.shell_prompt().c_str());
        };
        p.on_bytes("\x1b[?9001h\x1b[?1004h\x1b[?25l\x1b[2J\x1b[m\x1b[HMicrosoft Windows [Version 10.0.28000.3501]\x1b]0;C:\\WINDOWS\\SYSTEM32\\cmd.exe\x07\x1b[?25h\x1b[?25l\r\n(c) Microsoft Corporation. All rights reserved.\x1b[4;1HC:\\Users\\x>\x1b[?25h", 100);
        show("start", 2000);
        p.on_input("echo answer-from-phone", 2100);
        p.on_bytes("echo answer-from-phone\r\n\x1b[?25lanswer-from-phone\x1b[8;1HC:\\Users\\x>\x1b[?25h", 2200);
        show("echo", 4000);
        p.on_input("cd \\", 4100);
        p.on_bytes("cd \\\r\n\r\nC:\\>", 4200);
        show("cd", 6000);
        p.on_input("dir /b", 6100);
        p.on_bytes("dir /b\r\n\x1b[?25lBootDebuggerFiles.ini\r\nDVD\r\nResources\x1b[22;1HC:\\>\x1b[?25h", 6200);
        show("dir", 8000);
    }

    TEST(pipeline_shell_replies_omit_prompt_except_for_empty_output)
    {
        std::string err;
        const auto profile = load_profile("shell", &err);
        CHECK(profile.has_value());
        OutputPipeline p(*profile, "box");
        const std::string prompt = "(base) Users-MacBook-Pro-2:claude-play user$ ";
        CHECK(p.shell_prompt().empty());
        p.on_bytes(prompt, 100);
        CHECK(p.next_deadline() == 3100);
        CHECK(p.poll(3100).empty());   // the prompt alone is not a message
        CHECK(p.next_deadline() == 0); // taken: no timer left behind
        CHECK(p.shell_prompt() == "(base) Users-MacBook-Pro-2:claude-play user$");
        p.on_input("ls", 3200);
        p.on_bytes("l", 3201);
        CHECK(p.poll(6300).empty()); // incomplete echo is not sent as a fragment
        // The prompt back ends the reply: it goes at once, no quiet gap.
        p.on_bytes("s\r\n__pycache__\tagent.py\tREADME.md\trequirements.txt\r\n" + prompt, 6400);
        CHECK(p.poll(6400) == format_output({"__pycache__     agent.py        README.md       requirements.txt"}, "box", 4000));
        // Output with no final newline is kept, without the following prompt.
        p.on_input("printf foo", 6500);
        p.on_bytes("printf foo\r\nfoo" + prompt, 6600);
        CHECK(p.poll(6600) == format_output({"foo"}, "box", 4000));
        // A silent command in another folder replies with the new prompt
        // (the same prompt, another folder: also the end), which also
        // appears in the status.
        const std::string src = "(base) Users-MacBook-Pro-2:src user$ ";
        p.on_input("cd src", 6700);
        p.on_bytes("cd src\r\n" + src, 6800);
        CHECK(p.poll(6800) == format_output({src}, "box", 4000));
        CHECK(p.shell_prompt() == "(base) Users-MacBook-Pro-2:src user$");
        // The prompt printed again — Enter on the computer (before and after
        // the prompt was taken), ^C, a resize's redraw — is no message either.
        p.on_bytes("\r\n" + src + "\r\n" + src + "^C\r\n" + src + "\r" + src, 6900);
        CHECK(p.poll(6900).empty());
        CHECK(p.poll(10000).empty());
        CHECK(p.next_deadline() == 0);
        // Real output, even output that looks like a prompt, is kept.
        p.on_input("echo '$'", 10900);
        p.on_bytes("echo '$'\r\n$\r\n" + src, 11000);
        CHECK(p.poll(11000) == format_output({"$"}, "box", 4000));
        CHECK(p.poll(15000).empty());
        CHECK(p.poll(16000, true).empty());

        // A response may be flushed before the command finishes: after the
        // quiet gap, not after a shorter pause.
        p.on_input("slow", 17000);
        p.on_bytes("slow\r\nfirst line\r\n", 17100);
        CHECK(p.poll(20000).empty());
        CHECK(p.poll(20100) == format_output({"first line"}, "box", 4000));
        p.on_bytes(src, 20200);
        CHECK(p.poll(20200).empty());

        // A program waiting for input is not at the shell prompt.
        p.on_input("ask", 22000);
        p.on_bytes("ask\r\nfirst line\r\nenter your name: ", 22100);
        CHECK(p.poll(24000).empty());
        CHECK(p.poll(25100) == format_output({"first line", "enter your name: "}, "box", 4000));

        // Blank output is still an empty reply.
        p.on_input("blank", 26000);
        p.on_bytes("blank\r\n \r\n" + src, 26100);
        CHECK(p.poll(26100) == format_output({src}, "box", 4000));

        // A progress line ending in "%" is not the prompt.
        p.on_input("dl", 27000);
        p.on_bytes("dl\r\nfetching\r\n 45%", 27100);
        CHECK(p.poll(27200).empty());
    }

    TEST(pipeline_shell_prompt_left_out_unless_shown)
    {
        std::string err;
        auto profile = load_profile("shell", &err);
        CHECK(profile.has_value());
        profile->line_output.show_prompt = false;
        profile->line_output.show_prompt_if_empty = false;
        OutputPipeline p(*profile, "box");
        const std::string prompt = "user@host:~$ ";
        p.on_bytes(prompt, 100);
        CHECK(p.poll(3200).empty());
        CHECK(p.next_deadline() == 0);             // a hidden prompt must not cause a busy loop
        CHECK(p.last_line() == prompt);            // retained for terminal inspection
        CHECK(p.shell_prompt() == "user@host:~$"); // and still known, for the status
        p.on_input("ls", 3300);
        p.on_bytes("ls\r\nREADME.md\r\n" + prompt, 3400);
        CHECK(p.poll(3400) == format_output({"README.md"}, "box", 4000)); // the prompt is back
        CHECK(p.poll(3500).empty());
        CHECK(p.poll(9000, true).empty());
    }

    TEST(pipeline_untaken_partial_sets_no_deadline)
    {
        // A partial line poll() will not take must not leave a deadline in the
        // past: the wrapper's loop would wake at once, over and over (a busy
        // loop on an idle full-screen program).
        OutputPipeline screen(test_profile(), "tui");
        screen.set_screen_mode(true, false);
        screen.on_bytes("\x1b[2J\x1b[H> Welcome\r\n\r\n  ? for shortcuts", 100);
        CHECK(screen.poll(5000).empty());
        CHECK(screen.next_deadline() == 0);

        OutputPipeline alt(test_profile(), "tui");
        alt.on_bytes("\x1b[?1049h\x1b[Htop - 12:00\x1b[5;1HPID USER", 100);
        CHECK(alt.poll(5000).empty());
        CHECK(alt.next_deadline() == 0);

        // Held while someone types on the computer; once they stop, it goes.
        OutputPipeline typing(test_profile(), "box");
        typing.on_bytes("Name? ", 100);
        CHECK(typing.poll(5000, false, /*hold_partial*/ true).empty());
        CHECK(typing.next_deadline(/*hold_partial*/ true) == 0);
        CHECK(typing.next_deadline() == 3100);
        CHECK(typing.poll(5000).size() == 1);
    }

    TEST(pipeline_line_editor_echo_is_omitted)
    {
        // aider (prompt_toolkit): its prompt, the rows it reserves below it
        // (newlines, a space, back up), then the echo of the phone's prompt.
        std::string err;
        const auto profile = load_profile("aider", &err);
        CHECK(profile.has_value());
        OutputPipeline p(*profile, "aider");
        p.set_cols(100);
        p.on_bytes("Repo-map: disabled\r\n\r\n\x1b[J>\r\r\n\r\r\n\r\r\n\x1b[0m \x08\x1b[3A\x1b[2C"
                   "\r\r\n\r\r\n\r\r\n\x1b[0m \x1b[0m\r\r\n\r\r\n\x1b[0m \x08\x1b[6A\x1b[2C",
                   100);
        CHECK(p.poll(3200) == format_output({"Repo-map: disabled", "", ">"}, "aider", 4000));
        const std::string text = "What does sub return?";
        p.on_input(text, 3300);
        p.on_bytes("\x1b[2D\x1b[J> " + text + "\x1b[21D\r\r\n\x1b[J\r\nIt returns a - b.\r\n", 3400);
        CHECK(p.poll(6500) == format_output({"", "It returns a - b."}, "aider", 4000));
    }

    TEST(pipeline_cleanup_preserves_real_output)
    {
        Profile profile = test_profile();
        profile.line_output.strip_input_echo = true;
        profile.line_output.prompt_patterns = {"^.*[$#%>] *$"};
        OutputPipeline p(profile, "box");
        p.on_bytes("user@host:~$ ", 100);
        p.poll(3200);
        // Remove exactly one echo. Actual output equal to the input survives,
        // as does a complete output line that happens to resemble a prompt.
        p.on_input("hello", 3300);
        p.on_bytes("hello\r\nhello\r\nprice $ \r\nuser@host:/tmp$ ", 3400);
        CHECK(p.poll(3400) == format_output({"hello", "price $ "}, "box", 4000));

        // A changed working directory/prompt is recognised. No-newline output
        // before that same prompt is preserved, not swallowed with the prompt.
        p.on_input("printf value", 4100);
        p.on_bytes("printf value\r\nvalueuser@host:/tmp$ ", 4200);
        CHECK(p.poll(6000) == format_output({"value"}, "box", 4000));
        CHECK(p.poll(8000).empty());
        CHECK(p.last_line() == "user@host:/tmp$ ");

        // If the next line is not the input echo, do not search later lines.
        p.on_input("later", 8100);
        p.on_bytes("\rfirst\r\nlater\r\nContinue? [y/N] ", 8200);
        CHECK(p.poll(11300) == format_output({"first", "later", "Continue? [y/N] "}, "box", 4000));
    }

    TEST(pipeline_cleanup_is_profile_driven)
    {
        Profile profile = test_profile();
        profile.line_output.strip_input_echo = true;
        profile.line_output.prompt_patterns = {"^ready\\([^)]+\\): $"};
        profile.redact = {"secret"};
        OutputPipeline p(profile, "repl");
        // The prompt and echo can arrive together, before any idle flush.
        p.on_input("secret", 100);
        const std::string transcript = "\x1b[32mready(db): \x1b[0msecret\r\nsecret\r\nready(other): ";
        for (std::size_t i = 0; i < transcript.size(); ++i)
            p.on_bytes(transcript.substr(i, 1), 101 + i);
        CHECK(p.poll(3300) == format_output({"[redacted]"}, "repl", 4000));
        CHECK(p.last_line() == "ready(other): ");

        Profile raw = test_profile();
        raw.line_output = {};
        OutputPipeline unchanged(raw, "raw");
        unchanged.on_input("ls", 100);
        unchanged.on_bytes("ls\r\nfile\r\n$ ", 101);
        CHECK(unchanged.poll(3200) == format_output({"ls", "file", "$ "}, "raw", 4000));
    }

    TEST(pipeline_echo_matching_is_bounded)
    {
        Profile profile = test_profile();
        profile.line_output.strip_input_echo = true;
        OutputPipeline p(profile, "box");
        p.on_input("hello", 100);
        p.on_bytes("hello", 200);
        CHECK(p.poll(2000).empty());
        CHECK(p.next_deadline() == 5100);
        CHECK(p.poll(5100) == format_output({"hello"}, "box", 4000));
        // No late suppression when input was never echoed.
        p.on_bytes("hello\n", 6000);
        CHECK(p.poll(9100) == format_output({"hello"}, "box", 4000));

        p.on_bytes("Progress: ", 9200);
        p.on_input("go", 9300);
        p.on_bytes("go\nfinished\n", 9400);
        CHECK(p.poll(12500) == format_output({"Progress: ", "finished"}, "box", 4000));
    }

    TEST(pipeline_echo_typed_before_the_prompt_survives_a_slow_redraw)
    {
        // PowerShell under ConPTY: the phone's text arrives before the first
        // prompt; PSReadLine, still loading, repaints the line (from the
        // prompt's last cell) only after an idle flush would have run. The
        // prompt followed by the start of the pending echo is held, not sent.
        std::string err;
        const auto profile = load_profile("powershell", &err);
        CHECK(profile.has_value());
        OutputPipeline p(*profile, "ps");
        p.set_cols(120);
        p.set_rendered(true, 40);
        const std::string text = "'{0}-from-phone' -f (6*7)";
        p.on_input(text, 100);
        p.on_bytes("\x1b[?25l\x1b[2J\x1b[m\x1b[HPS C:\\work>\x1b[1C\x1b]0;powershell.exe\x07\x1b[?25h", 200);
        CHECK(p.poll(2000).empty());
        p.on_bytes("\x1b[?25l\x1b[91m\x1b[1;11H> \x1b[36m'{0}-from-phone' \x1b[90m-\x1b[?25h", 2100);
        CHECK(p.poll(3700).empty());
        p.on_bytes("\x1b[?25l\x1b[m\x1b[1;11H> \x1b[36m'{0}-from-phone' \x1b[90m-f \x1b[37m(\x1b[97m6\x1b[90m*\x1b[97m7"
                   "\x1b[37m)\x1b[?25h\x1b[m\r\n42-from-phone\r\nPS C:\\work> ",
                   3800);
        CHECK(p.poll(6900) == format_output({"42-from-phone"}, "ps", 4000));
    }

    // `ps -Al` and friends: output that comes fast, in many reads, over more
    // than a second, with pauses shorter than the quiet gap.
    std::string ps_lines(int from, int to)
    {
        std::string s;
        for (int i = from; i < to; ++i)
            s += "  501 " + std::to_string(1000 + i) + "     1   0  31  0 410259728  12345 -      Ss   ??  0:00.0" +
                 std::to_string(i % 10) + " /usr/libexec/process-" + std::to_string(i) + "\r\n";
        return s;
    }

    TEST(pipeline_burst_is_one_message)
    {
        Profile prof = test_profile();
        OutputPipeline p(prof, "box");
        // 300 lines in 30 reads, 100 ms apart (3 s in all): one message, in order.
        std::uint64_t t = 0;
        for (int k = 0; k < 30; ++k, t += 100)
        {
            p.on_bytes(ps_lines(k * 10, k * 10 + 10), t);
            CHECK(p.poll(t).empty());
            CHECK(p.next_deadline() > t);
        }
        const auto msgs = p.poll(t - 100 + 3000);
        CHECK(msgs.size() == 1);
        const std::string &m = msgs.empty() ? std::string() : msgs[0];
        CHECK(m.find("process-0\n") != std::string::npos && m.find("process-299\n") != std::string::npos);
        CHECK(m.find("process-150\n") != std::string::npos);
        CHECK(m.find("omitted") == std::string::npos);
        CHECK(m.find(" 1/") == std::string::npos); // never a part
        CHECK(m.find("process-10\n") < m.find("process-11\n"));
        CHECK(p.next_deadline() == 0);
    }

    TEST(pipeline_long_burst_keeps_head_and_tail)
    {
        Profile prof = test_profile();
        OutputPipeline p(prof, "box");
        p.on_bytes(ps_lines(0, 2000), 0); // 2000 lines (~180 KB) at once
        const auto msgs = p.poll(3000);
        CHECK(msgs.size() == 1);
        const std::string &m = msgs.empty() ? std::string() : msgs[0];
        CHECK(m.size() <= prof.limits.message_bytes);
        CHECK(m.find("process-0\n") != std::string::npos);                                       // the start
        CHECK(m.find("process-1999\n") != std::string::npos);                                    // the end
        CHECK(m.find("process-1000\n") == std::string::npos);                                    // the middle is left out...
        CHECK(m.find("lines (") != std::string::npos && m.find("omitted") != std::string::npos); // ...marked
        CHECK(m.find("omitted") > m.find("process-0\n") && m.find("omitted") < m.find("process-1999\n"));
        std::size_t rows = 0;
        for (const char c : m)
            rows += c == '\n';
        CHECK(rows <= static_cast<std::size_t>(prof.limits.message_lines) + 4);

        // By line count alone: 600 short lines keep 250 + 250, the middle marked.
        OutputPipeline q(prof, "box");
        std::string text;
        for (int i = 0; i < 600; ++i)
            text += "n" + std::to_string(i) + "\n";
        q.on_bytes(text, 0);
        const auto lines = q.poll(3000);
        CHECK(lines.size() == 1);
        const std::string &l = lines.empty() ? std::string() : lines[0];
        CHECK(l.find("\nn249\n") != std::string::npos && l.find("\nn250\n") == std::string::npos);
        CHECK(l.find("\nn349\n") == std::string::npos && l.find("\nn350\n") != std::string::npos);
        CHECK(l.find("[\xE2\x80\xA6 100 lines") != std::string::npos);
        CHECK(l.find("\nn599\n```") != std::string::npos);
        CHECK(q.stats().lines_omitted == 100);
    }

    TEST(pipeline_quiet_gap_ends_a_message)
    {
        Profile prof = test_profile();
        prof.limits.idle_flush_ms = 4000; // the user's choice
        OutputPipeline p(prof, "box");
        // A build: output, a 3.5 s pause (shorter than the gap), more output.
        p.on_bytes("compiling a\r\ncompiling b\r\n", 0);
        CHECK(p.poll(3500).empty());
        p.on_bytes("testing\r\n", 3500);
        CHECK(p.poll(4100).empty());
        auto msgs = p.poll(5000); // the longest a message collects
        CHECK(msgs.size() == 1);
        CHECK(!msgs.empty() && msgs[0].find("compiling a") != std::string::npos && msgs[0].find("testing") != std::string::npos);
        // Then a pause longer than the gap: what came before it goes alone.
        p.on_bytes("test 1 ok\r\n", 5100);
        CHECK(p.poll(9000).empty());
        msgs = p.poll(9100);
        CHECK(msgs.size() == 1 && msgs[0].find("test 1 ok") != std::string::npos);
        p.on_bytes("test 2 ok\r\n", 15000);
        msgs = p.poll(19000);
        CHECK(msgs.size() == 1 && msgs[0].find("test 2 ok") != std::string::npos && msgs[0].find("test 1") == std::string::npos);
    }

    TEST(pipeline_endless_output_is_split_and_bounded)
    {
        Profile prof = test_profile();
        prof.limits.messages_per_minute = 1000;
        OutputPipeline p(prof, "box");
        // A line every 50 ms for 60 s: a message every batch_max_ms.
        std::size_t messages = 0;
        std::uint64_t t = 0;
        for (int i = 0; i < 1200; ++i, t += 50)
        {
            p.on_bytes("tick " + std::to_string(i) + "\n", t);
            const auto msgs = p.poll(t);
            for (const auto &m : msgs)
                CHECK(m.size() <= prof.limits.message_bytes);
            messages += msgs.size();
        }
        CHECK(messages >= 10 && messages <= 13);
        messages += p.poll(t + 3000).size();
        CHECK(p.stats().lines_omitted == 0);

        // Like `yes`: 4 MB as fast as it comes. One message, its size bounded,
        // its middle counted, not kept.
        OutputPipeline y(prof, "box");
        const std::string chunk = []
        {
            std::string s;
            for (int i = 0; i < 8192; ++i)
                s += "y\n";
            return s;
        }();
        std::size_t ys = 0;
        for (int i = 0; i < 256; ++i)
        {
            y.on_bytes(chunk, static_cast<std::uint64_t>(i) * 5);
            ys += y.poll(static_cast<std::uint64_t>(i) * 5).size();
        }
        ys += y.poll(60000, true).size();
        CHECK(ys == 1);
        CHECK(y.stats().lines_omitted > 1000000);
        CHECK(y.stats().bytes_sent <= prof.limits.message_bytes);
    }

    TEST(pipeline_budget_is_per_prompt)
    {
        // Past the prompt's budget of bytes sent, a program that keeps
        // printing gets no more messages until it pauses; a new prompt
        // starts a fresh budget.
        Profile prof = test_profile();
        prof.limits.prompt_budget_bytes = 3000;
        prof.limits.messages_per_minute = 1000;
        OutputPipeline p(prof, "box");
        const std::string row = std::string(100, 'x') + "\n";
        std::vector<std::string> msgs;
        std::uint64_t t = 0;
        for (int i = 0; i < 300; ++i, t += 100) // 30 s, never quiet
        {
            p.on_bytes(std::to_string(i) + row, t);
            for (auto &m : p.poll(t))
                msgs.push_back(std::move(m));
        }
        CHECK(msgs.size() == 1); // at batch_max_ms; then the budget is spent
        for (auto &m : p.poll(t + 3000))
            msgs.push_back(std::move(m)); // the rest once quiet: head and tail
        CHECK(msgs.size() == 2);
        CHECK(msgs.size() == 2 && msgs[1].find("\n299xx") != std::string::npos);
        p.new_prompt();
        p.on_bytes("next\n", t + 4000);
        for (std::uint64_t u = t + 4000; u < t + 4000 + 6000; u += 100)
        {
            p.on_bytes("more\n", u);
            for (auto &m : p.poll(u))
                msgs.push_back(std::move(m));
        }
        CHECK(msgs.size() == 3); // split again
    }

    TEST(pipeline_paces_instead_of_dropping)
    {
        Profile prof = test_profile();
        prof.limits.messages_per_minute = 2;
        OutputPipeline p(prof, "box");
        std::vector<std::string> msgs;
        // Five outputs, each after a pause longer than the quiet gap.
        for (int i = 0; i < 5; ++i)
        {
            const std::uint64_t t = static_cast<std::uint64_t>(i) * 4000;
            p.on_bytes("output " + std::to_string(i) + "\n", t);
            for (auto &m : p.poll(t + 3000))
                msgs.push_back(std::move(m));
        }
        CHECK(msgs.size() == 2);
        // The rest waits for the minute — collected into one message, not
        // a queue — with no busy polling meanwhile.
        CHECK(p.next_deadline() >= 60000);
        CHECK(p.poll(30000).empty());
        for (auto &m : p.poll(63100))
            msgs.push_back(std::move(m));
        CHECK(msgs.size() == 3);
        const std::string all = join(msgs);
        for (int i = 0; i < 5; ++i)
            CHECK(all.find("output " + std::to_string(i)) != std::string::npos);
        CHECK(msgs.size() == 3 && msgs[2].find("output 2") < msgs[2].find("output 4"));
    }

    TEST(pipeline_question_is_not_held_by_the_rate)
    {
        // Output that keeps pausing uses up the minute; the question the
        // program then stops at goes out at once, not up to a minute later.
        Profile prof = test_profile();
        prof.limits.messages_per_minute = 12;
        OutputPipeline p(prof, "box");
        std::uint64_t t = 0;
        for (int i = 0; i < prof.limits.messages_per_minute; ++i, t += 4000)
        {
            p.on_bytes("step " + std::to_string(i) + "\n", t);
            CHECK(p.poll(t + 3100).size() == 1);
        }
        p.on_bytes("done\nenter your name: ", t);
        CHECK(p.next_deadline() == t + 3000);
        CHECK(p.poll(t + 3100) == format_output({"done", "enter your name: "}, "box", prof.limits.message_bytes));

        // Once per prompt: another line it pauses on waits for the minute.
        p.on_bytes("Alex\r\nloading ", t + 4000);
        CHECK(p.poll(t + 7100).empty());
        CHECK(p.next_deadline() >= 60000);
        // Input starts a new prompt: its question goes out at once again,
        // after what was waiting.
        p.new_prompt();
        p.on_bytes("ok\r\ncity? ", t + 8000);
        CHECK(p.poll(t + 11100) ==
              format_output({"Alex", "loading ", "ok", "city? "}, "box", prof.limits.message_bytes));
    }

    TEST(pipeline_keeps_text_around_binary)
    {
        // `cat` of a binary file: the line before it, the binary, and the
        // shell's prompt after it, all in one read.
        Profile prof = test_profile();
        OutputPipeline p(prof, "box");
        std::string bin(2048, '\0');
        for (std::size_t i = 0; i < bin.size(); ++i)
            bin[i] = static_cast<char>(i % 100 == 0 ? '\n' : (i * 37 + 0x80));
        p.on_bytes("header line\r\n" + bin + "\r\nafter it\r\n$ ", 0);
        const auto msgs = p.poll(3000);
        CHECK(msgs.size() == 1);
        const std::string m = msgs.empty() ? std::string() : msgs[0];
        CHECK(m.find("header line") != std::string::npos);
        CHECK(m.find("not shown]") != std::string::npos);
        CHECK(m.find("after it") != std::string::npos);
        CHECK(p.last_line() == "$ ");
    }

    TEST(pipeline_binary_and_redaction)
    {
        Profile prof = test_profile();
        prof.redact = {"sk-[A-Za-z0-9]+"};
        OutputPipeline p(prof, "box");
        std::string bin(4096, '\0');
        for (std::size_t i = 0; i < bin.size(); ++i)
            bin[i] = static_cast<char>(i * 37 + 0x80);
        p.on_bytes(bin, 0);
        p.on_bytes("key sk-abc123XYZ ok\n", 10);
        auto msgs = p.poll(5000);
        CHECK(msgs.size() == 1);
        CHECK(msgs[0].find("[binary output: 4.0 KB not shown]") != std::string::npos);
        CHECK(msgs[0].find("sk-abc") == std::string::npos);
        CHECK(msgs[0].find("[redacted]") != std::string::npos);
        CHECK(p.tail(5).back().find("[redacted]") != std::string::npos);
    }

    TEST(pipeline_redacts_across_wrapped_rows)
    {
        Profile prof = test_profile();
        prof.redact = {"sk-[A-Za-z0-9]+"};
        OutputPipeline p(prof, "box");
        // A key the terminal broke over three rows, then a row of its own.
        const auto rows = p.redact_rows({"key sk-abc", "defghij123", "4 ok", "sk-z next"},
                                        {true, true, false, false});
        CHECK(rows.size() == 4);
        CHECK(rows[0] == "key [redacted]");
        CHECK(rows[1].empty());
        CHECK(rows[2] == " ok");
        CHECK(rows[3] == "[redacted] next");
        // Without the flags each row stands alone, and the tail would leak.
        const auto apart = p.redact_rows({"key sk-abc", "defghij123"}, {});
        CHECK(apart[0] == "key [redacted]" && apart[1] == "defghij123");
        // From the screen model itself.
        Screen sc(10, 4);
        sc.feed("key sk-abcdefghij1234\r\n");
        for (const auto &r : p.redact_rows(sc.text_rows(), sc.wrapped_rows()))
        {
            CHECK(r.find("abc") == std::string::npos);
            CHECK(r.find("123") == std::string::npos);
        }
    }

    TEST(pipeline_redacts_card_text_across_wrapped_rows)
    {
        Profile prof = test_profile();
        prof.redact = {"TEST[0-9]{12}"};
        OutputPipeline p(prof, "box");
        // 24 columns: the value is cut after "TEST12345".
        Screen sc(24, 6);
        sc.feed("Example input: TEST123456789012\r\nContinue? [y/N] ");
        const auto rows = sc.text_rows();
        const auto hits = p.redact_hits(rows, sc.wrapped_rows());
        CHECK(!hits.empty());
        // The rows as a parser takes them for a card, and the two joined.
        CHECK(p.redact_screen_text("Example input: TEST12345", rows, hits) == "Example input: [redacted]");
        CHECK(p.redact_screen_text("6789012", rows, hits) == "[redacted]");
        CHECK(p.redact_screen_text("Example input: TEST12345 6789012", rows, hits) ==
              "Example input: [redacted] [redacted]");
        CHECK(p.redact_screen_text("Continue? [y/N]", rows, hits) == "Continue? [y/N]");
        // Nothing matched on the screen: redact() as before.
        CHECK(p.redact_hits({"no value here"}, {}).empty());
        CHECK(p.redact_screen_text("key TEST123456789012", {}, {}) == "key [redacted]");
    }

    TEST(pipeline_alt_screen_not_mirrored)
    {
        OutputPipeline p(test_profile(), "box");
        p.on_bytes("\x1b[?1049h\x1b[H top - 12:00 up\n load avg\n", 0);
        CHECK(p.poll(5000).empty()); // the wrapper sends snapshots instead
    }

    TEST(pipeline_screen_mode)
    {
        OutputPipeline p(test_profile(), "box");
        p.on_bytes("before\n", 0);
        p.set_screen_mode(true, /*keep_pending*/ true); // a full-screen program starts
        p.on_bytes("redraw 1\n", 10);
        auto msgs = p.poll(5000);
        CHECK(msgs.size() == 1);
        CHECK(msgs[0].find("before") != std::string::npos);
        CHECK(msgs[0].find("redraw") == std::string::npos);
        p.set_screen_mode(false, false);
        // An in-place redraw that started as lines is dropped on the switch.
        p.on_bytes("half a frame\n", 6000);
        p.set_screen_mode(true, /*keep_pending*/ false);
        CHECK(p.poll(9000).empty());
        p.set_screen_mode(false, false);
        p.on_bytes("after\n", 9100);
        msgs = p.poll(12100);
        CHECK(msgs.size() == 1 && msgs[0].find("after") != std::string::npos);
    }

    TEST(format_snapshot_keeps_the_bottom)
    {
        std::vector<std::string> rows;
        for (int i = 0; i < 400; ++i)
            rows.push_back("row " + std::to_string(i) + " ```" + std::string(20, 'x'));
        const std::string msg = format_snapshot(rows, "claude \xC2\xB7 screen", 1000);
        CHECK(msg.size() <= 1000);
        CHECK(msg.rfind("claude \xC2\xB7 screen\n```\n\xE2\x80\xA6\n", 0) == 0); // top cut, marked
        CHECK(msg.find("row 399") != std::string::npos);
        CHECK(msg.find("row 0 ") == std::string::npos);
        CHECK(msg.find("```x") == std::string::npos); // fences inside rows neutralised
        CHECK(format_snapshot({}, "h", 500).find("(blank screen)") != std::string::npos);
    }

    // ----------------------------------------------------------------- screen

    std::string rep(const std::string &s, int n)
    {
        std::string out;
        for (int i = 0; i < n; ++i)
            out += s;
        return out;
    }

    const std::string kRule = "\xE2\x94\x80"; // ─
    const std::string kSide = "\xE2\x94\x82"; // │
    const std::string kSel = "\xE2\x9D\xAF";  // ❯

    TEST(screen_text_wrap_and_wide)
    {
        Screen sc(40, 10);
        sc.feed("hello\r\nworld\r\n");
        CHECK(sc.row_text(0) == "hello");
        CHECK(sc.row_text(1) == "world");
        CHECK(sc.cursor_row() == 2 && sc.cursor_col() == 0);
        // Deferred autowrap: exactly `cols` characters do not wrap yet.
        Screen w(10, 4);
        w.feed("0123456789");
        CHECK(w.cursor_row() == 0);
        w.feed("A");
        CHECK(w.row_text(0) == "0123456789" && w.row_text(1) == "A");
        // Wide characters take two cells; one that does not fit wraps.
        Screen cjk(5, 3);
        cjk.feed("ab\xE4\xBD\xA0\xE5\xA5\xBD"); // ab你好
        CHECK(cjk.row_text(0) == "ab\xE4\xBD\xA0");
        CHECK(cjk.row_text(1) == "\xE5\xA5\xBD");
        // UTF-8 split across reads; colours dropped; titles never kept.
        Screen u(20, 3);
        u.feed("\x1b]0;secret title\x07\x1b[31mcaf\xC3");
        u.feed("\xA9\x1b[0m");
        CHECK(u.row_text(0) == "caf\xC3\xA9");
        // The DEC line-drawing set (ncurses borders).
        Screen dec(10, 2);
        dec.feed("\x1b(0lqk\x1b(B");
        CHECK(dec.row_text(0) == "\xE2\x94\x8C\xE2\x94\x80\xE2\x94\x90");
    }

    TEST(screen_marks_rows_the_terminal_wrapped)
    {
        Screen sc(10, 5);
        sc.feed("key sk-abcdefghij1234\r\nshort\r\n");
        CHECK(sc.row_text(0) == "key sk-abc" && sc.row_text(1) == "defghij123" && sc.row_text(2) == "4");
        auto w = sc.wrapped_rows();
        CHECK(w.size() == 5);
        CHECK(w[0] && w[1] && !w[2] && !w[3] && !w[4]);
        // Exactly `cols` characters and a newline: not wrapped.
        Screen exact(10, 3);
        exact.feed("0123456789\r\nx");
        CHECK(!exact.wrapped_rows()[0]);
        // The flag moves with its row when the screen scrolls...
        Screen scroll(10, 3);
        scroll.feed("x\r\n0123456789AB\r\nc");
        CHECK(scroll.row_text(0) == "0123456789");
        CHECK(scroll.wrapped_rows()[0] && !scroll.wrapped_rows()[1]);
        // ...and goes when the row is erased to its end.
        scroll.feed("\x1b[1;5H\x1b[K");
        CHECK(!scroll.wrapped_rows()[0]);
    }

    TEST(screen_cursor_erase_and_scroll)
    {
        Screen sc(40, 10);
        sc.feed("line1\r\nline2\r\nline3");
        sc.feed("\x1b[2;3HX");
        CHECK(sc.row_text(1) == "liXe2");
        sc.feed("\x1b[K");
        CHECK(sc.row_text(1) == "liX");
        sc.feed("\x1b[1;1H\x1b[2K");
        CHECK(sc.row_text(0).empty());
        sc.feed("\x1b[2J");
        CHECK(sc.row_text(2).empty());
        // Scrolling at the bottom keeps the newest rows.
        Screen bottom(10, 3);
        bottom.feed("a\r\nb\r\nc\r\nd");
        CHECK(bottom.row_text(0) == "b" && bottom.row_text(2) == "d");
        // A scroll region scrolls only inside it.
        Screen region(10, 5);
        region.feed("top\x1b[2;4r\x1b[2;1Hx\r\ny\r\nz\r\nw");
        CHECK(region.row_text(0) == "top");
        CHECK(region.row_text(1) == "y" && region.row_text(2) == "z" && region.row_text(3) == "w");
        // Insert / delete characters.
        Screen ed(10, 3);
        ed.feed("abcdef\x1b[1;3H\x1b[2@");
        CHECK(ed.row_text(0) == "ab  cdef");
        ed.feed("\x1b[3P");
        CHECK(ed.row_text(0) == "abdef");
    }

    TEST(screen_alt_screen_and_redraws)
    {
        Screen sc(20, 5);
        sc.feed("$ vim\r\n\x1b[?1049h\x1b[H~ editing");
        CHECK(sc.alt_screen());
        CHECK(sc.row_text(0) == "~ editing");
        sc.feed("\x1b[?1049l");
        CHECK(!sc.alt_screen());
        CHECK(sc.row_text(0) == "$ vim" && sc.cursor_row() == 1);
        // Ink-style redraw: erase the previous frame upwards, write the next.
        Screen ink(30, 8);
        ink.feed("\x1b[?25l> working 1\r\nstatus a\r\n");
        const auto before = ink.upward_moves();
        ink.feed("\x1b[2K\x1b[1A\x1b[2K\x1b[1A\x1b[2K\x1b[G> working 2\r\nstatus b\r\n");
        CHECK(ink.upward_moves() >= before + 2);
        CHECK(ink.row_text(0) == "> working 2" && ink.row_text(1) == "status b");
        CHECK(ink.row_text(2).empty());
        CHECK(!ink.cursor_visible());
        // Restoring a saved cursor is not a redraw.
        Screen keep(20, 5);
        keep.feed("a\r\nb\r\n\x1b"
                  "7\x1b[5;1Hbar\x1b"
                  "8");
        CHECK(keep.upward_moves() == 0 && keep.cursor_row() == 2);
    }

    TEST(screen_answers_queries_only_when_asked)
    {
        Screen sc(20, 5);
        sc.feed("ab\x1b[6n\x1b[c");
        CHECK(sc.take_responses().empty()); // a local terminal answers those
        sc.set_answer_queries(true);
        sc.feed("\x1b[6n\x1b[c\x1b[5n");
        CHECK(sc.take_responses() == "\x1b[1;3R\x1b[?1;2c\x1b[0n");
        CHECK(sc.take_responses().empty());
    }

    TEST(screen_resize_keeps_the_cursor_row)
    {
        Screen sc(20, 6);
        sc.feed("r1\r\nr2\r\nr3\r\nr4\r\nr5");
        sc.resize(10, 3);
        CHECK(sc.cursor_row() == 2);
        CHECK(sc.row_text(0) == "r3" && sc.row_text(2) == "r5");
    }

    TEST(screen_tracks_backgrounds)
    {
        Screen sc(40, 4);
        // Truecolour, palette, reverse video; a foreground colour whose
        // numbers look like SGR codes ("38;2;48;…") is not a background.
        sc.feed("\x1b[48;2;255;96;255mAB\x1b[0m C \x1b[41mD\x1b[49m \x1b[7mE\x1b[27m"
                "\x1b[38;2;48;5;100mF\x1b[m\xE6\x97\xA5G");
        const auto bg = sc.background_rows()[0];
        CHECK(sc.row_text(0) == "AB C D EF\xE6\x97\xA5G");
        CHECK(bg[0] != 0 && bg[0] == bg[1]);        // A B
        CHECK(bg[2] == 0 && bg[3] == 0);            // " C"
        CHECK(bg[5] != 0 && bg[5] != bg[0]);        // D
        CHECK(bg[7] == Screen::kReverseBackground); // E
        CHECK(bg[8] == 0);                          // F
        CHECK(bg[9] == 0 && bg[10] == 0);           // 日 (one entry), G
        // A synchronized update is visible while it lasts.
        CHECK(!sc.synchronized_update());
        sc.feed("\x1b[?2026h");
        CHECK(sc.synchronized_update());
        sc.feed("\x1b[?2026l");
        CHECK(!sc.synchronized_update());
    }

    TEST(phone_rows_tidy_a_tui)
    {
        const std::vector<std::string> rows = {
            "",
            "\xE2\x95\xAD" + rep(kRule, 40) + "\xE2\x95\xAE",
            kSide + " > hello" + std::string(30, ' ') + kSide,
            "\xE2\x95\xB0" + rep(kRule, 40) + "\xE2\x95\xAF",
            "",
            "",
            "  ? for shortcuts  " + rep(kRule, 30) + " end",
            "",
        };
        const auto out = phone_rows(rows);
        CHECK(out.size() == 5);
        CHECK(out[0] == rep(kRule, 8) && out[2] == rep(kRule, 8));
        CHECK(out[1] == "> hello");
        CHECK(out[3].empty());
        CHECK(out[4] == "  ? for shortcuts  " + rep(kRule, 8) + " end");
    }

    // ------------------------------------------------------- guessed prompts

    // Rows as a raw-mode program writes them.
    std::string crlf(const std::vector<std::string> &rows)
    {
        std::string out;
        for (std::size_t i = 0; i < rows.size(); ++i)
            out += (i ? "\r\n" : "") + rows[i];
        return out;
    }

    // Claude Code 2.x: a rule, then the dialog, drawn by Ink in place of the
    // spinner it replaces (erase upwards, rewrite), with colours.
    std::string claude2_permission()
    {
        const std::string frame1 = "\x1b[?25l\x1b[1m\xE2\x8F\xBA\x1b[22m I'll create the file.\r\n\r\n"
                                   "\x1b[38;2;215;119;87m\xE2\x9C\xBB\x1b[39m Thinking\xE2\x80\xA6 (esc to interrupt)\r\n";
        const std::string redraw = "\x1b[2K\x1b[1A\x1b[2K\x1b[G";
        return frame1 + redraw + crlf({
                                     rep(kRule, 100),
                                     " \x1b[1mBash command\x1b[22m",
                                     "",
                                     "   touch hello.txt",
                                     "   \x1b[2mCreate an empty file named hello.txt\x1b[22m",
                                     "",
                                     " Do you want to proceed?",
                                     " \x1b[36m" + kSel + " 1. Yes\x1b[39m",
                                     "   2. Yes, and don't ask again for touch commands in /Users/user/proj",
                                     "   3. No, and tell Claude what to do differently (\x1b[1mesc\x1b[22m)",
                                     "",
                                 });
    }

    std::string boxed(const std::string &content, int width)
    {
        // content is ASCII apart from the ❯ (one column, three bytes)
        int cols = 0;
        for (const char c : content)
            cols += (static_cast<unsigned char>(c) & 0xC0) != 0x80 ? 1 : 0;
        return kSide + " " + content + std::string(static_cast<std::size_t>(width - 4 - cols), ' ') + " " + kSide;
    }

    // Claude Code 1.x: the same dialog in a rounded box, one option wrapped.
    std::string claude1_permission()
    {
        const int w = 60;
        return crlf({
            "\xE2\x95\xAD" + rep(kRule, w - 2) + "\xE2\x95\xAE",
            boxed("Bash command", w),
            boxed("", w),
            boxed("  rm -rf build", w),
            boxed("  Remove the build directory", w),
            boxed("", w),
            boxed("Do you want to proceed?", w),
            boxed(kSel + " 1. Yes", w),
            boxed("  2. Yes, and don't ask again for rm commands in", w),
            boxed("     /Users/user/proj", w),
            boxed("  3. No, and tell Claude what to do differently (esc)", w),
            "\xE2\x95\xB0" + rep(kRule, w - 2) + "\xE2\x95\xAF",
        });
    }

    std::optional<DetectedPrompt> detect_bytes(const std::string &bytes, const AskRules &rules,
                                               int cols = 100, int rows = 30)
    {
        Screen sc(cols, rows);
        sc.feed(bytes);
        return detect_prompt(sc.text_rows(), sc.shown_cursor_row(), rules);
    }

    AskRules claude_rules()
    {
        std::string err;
        return load_profile("claude", &err)->asks;
    }

    TEST(detect_claude2_permission)
    {
        auto p = detect_bytes(claude2_permission(), claude_rules());
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "menu");
        CHECK(p->question == "Do you want to proceed?");
        CHECK(p->detail == (std::vector<std::string>{"Bash command", "touch hello.txt",
                                                     "Create an empty file named hello.txt"}));
        CHECK(p->labels.size() == 3);
        CHECK(p->labels[1] == "Yes, and don't ask again for touch commands in /Users/user/proj");
        CHECK(p->labels[2] == "No, and tell Claude what to do differently (esc)");
        CHECK(p->cursor == 0);
        CHECK(answer_keys(*p, 0, claude_rules(), false) == std::vector<std::string>{"1"});
        CHECK(answer_keys(*p, 2, claude_rules(), true) == std::vector<std::string>{"3"});
        CHECK(answer_keys(*p, 3, claude_rules(), false).empty());
        // The same dialog redrawn (a resize, a repaint): the same signature.
        auto again = detect_bytes(claude2_permission() + "\x1b[1;1H", claude_rules());
        CHECK(again && again->signature == p->signature);
    }

    TEST(detect_claude1_boxed_with_a_wrapped_option)
    {
        auto p = detect_bytes(claude1_permission(), claude_rules(), 60, 20);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->question == "Do you want to proceed?");
        CHECK(p->detail == (std::vector<std::string>{"Bash command", "rm -rf build", "Remove the build directory"}));
        CHECK(p->labels.size() == 3);
        CHECK(p->labels[1] == "Yes, and don't ask again for rm commands in /Users/user/proj");
    }

    TEST(detect_claude_trust_dialog)
    {
        const std::string bytes = crlf({
            rep(kRule, 80),
            " Do you trust the files in this folder?",
            "",
            " /Users/user/proj",
            "",
            " Claude Code may read, write, or execute files contained in this directory. This",
            " can pose security risks, so only use files from trusted sources.",
            "",
            " Learn more",
            "",
            " " + kSel + " 1. Yes, proceed",
            "   2. No, exit",
            "",
            " Enter to confirm \xC2\xB7 Esc to exit",
        });
        auto p = detect_bytes(bytes, claude_rules(), 80, 24);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->question == "Do you trust the files in this folder?");
        CHECK(p->labels == (std::vector<std::string>{"Yes, proceed", "No, exit"}));
        CHECK(std::find(p->detail.begin(), p->detail.end(), "/Users/user/proj") != p->detail.end());
    }

    // An answer quoting a dialog, on Claude's idle screen: its own input box
    // is below, so it waits for text, not for that menu.
    TEST(detect_claude_answer_quoting_a_dialog)
    {
        std::vector<std::string> rows = {
            "> show me what the permission prompt looks like",
            "",
            "\xE2\x8F\xBA Claude's permission prompt looks like this:",
            "",
            "    Do you want to proceed?",
            "    " + kSel + " 1. Yes",
            "      2. No",
            "",
        };
        CHECK(detect_bytes(crlf(rows), claude_rules(), 80, 20).has_value()); // nothing below: it could be one
        for (const std::string &r : {rep(kRule, 80), kSel + " ", rep(kRule, 80), std::string("  ? for shortcuts")})
            rows.push_back(r);
        CHECK(!detect_bytes(crlf(rows), claude_rules(), 80, 20));
        rows[9] = kSel + " fix it"; // something typed into the box
        CHECK(!detect_bytes(crlf(rows), claude_rules(), 80, 20));
    }

    // Claude Code 2.1.311's AskUserQuestion, as read from a live session:
    // a tab row, descriptions under the options, "Type something.", and
    // "Chat about this" below a rule.
    std::vector<std::string> claude_question(int selected, const std::string &typed = "")
    {
        auto opt = [&](int n, const std::string &label)
        { return (n == selected ? kSel + " " : std::string("  ")) + std::to_string(n) + ". " + label; };
        return {
            rep(kRule, 100),
            "\xE2\x86\x90  \xE2\x98\x90 Free text  \xE2\x98\x90 Delay  \xE2\x9C\x94 Submit  \xE2\x86\x92",
            "",
            "When you pick 'Type something.' on a card, how should the phone give the text?",
            "",
            opt(1, "Pick, then message"),
            "     Picking it focuses Claude's field.",
            opt(2, "Text box on the card"),
            "     The card itself gets a text field.",
            opt(3, typed.empty() ? "Type something." : typed),
            rep(kRule, 100),
            opt(4, "Chat about this"),
            "",
            "Enter to select \xC2\xB7 Tab/Arrow keys to navigate \xC2\xB7 Esc to cancel",
        };
    }

    TEST(detect_claude_question_with_text_and_chat_options)
    {
        auto p = detect_bytes(crlf(claude_question(1)), claude_rules());
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->question == "When you pick 'Type something.' on a card, how should the phone give the text?");
        // Each description is on the row under its label, at the label's
        // column: the label row did not reach the edge, so no wrapped label.
        CHECK(p->labels ==
              (std::vector<std::string>{"Pick, then message", "Text box on the card", "Type something.", "Chat about this"}));
        CHECK(p->descriptions == (std::vector<std::string>{"Picking it focuses Claude's field.",
                                                           "The card itself gets a text field.", "", ""}));
        CHECK(!p->multi && p->cursor == 0 && p->text_option == 2);
        CHECK(answer_keys(*p, 3, claude_rules(), false) == std::vector<std::string>{"4"});
        // Its tab row names the form, whatever the answered marks say.
        CHECK(p->form == "Free\x1etext\x1e"
                         "Delay\x1eSubmit");
        auto marked = claude_question(1);
        marked[1] = "\xE2\x86\x90  \xE2\x98\x92 Free text  \xE2\x98\x90 Delay  \xE2\x9C\x94 Submit  \xE2\x86\x92";
        auto answered = detect_bytes(crlf(marked), claude_rules());
        CHECK(answered && answered->form == p->form);

        // "Type something." selected (picked on the card): the field waits.
        auto field = detect_bytes(crlf(claude_question(3)), claude_rules());
        CHECK(field && field->cursor == 2 && field->text_option == 2 && field->signature == p->signature);
        // Text typed there replaces the label: still the text option, by
        // the menu before it — and only that menu, still selected there.
        auto typed = detect_bytes(crlf(claude_question(3, "Pick, then message - no app change")), claude_rules());
        CHECK(typed && typed->text_option == -1 && typed->cursor == 2);
        if (!typed)
            return;
        keep_text_option(*typed, field);
        CHECK(typed->text_option == 2);
        auto moved = detect_bytes(crlf(claude_question(2, "Pick, then message")), claude_rules());
        CHECK(moved.has_value());
        if (moved)
        {
            keep_text_option(*moved, field);
            CHECK(moved->text_option == -1);
        }
    }

    // A live test (2026-10-27): an AskUserQuestion question is the model's
    // own words and need not end in "?" ("Pick the third option…"). Its
    // free-text option makes it a question all the same.
    TEST(detect_claude_question_without_a_question_mark)
    {
        const std::vector<std::string> rows = {
            " \xE2\x98\x90 Order",
            "",
            "\xE2\x94\x82 Test 2 (single-select, 4 options): Pick the third option (Gamma) to check the option order "
            "on the card.",
            "",
            kSel + " 1. Alpha",
            "     First option",
            "  2. Beta",
            "     Second option",
            "  3. Gamma",
            "     Third option, pick this one",
            "  4. Delta",
            "     Fourth option",
            "  5. Type something.",
            rep(kRule, 135),
            "  6. Chat about this",
            "",
            "Enter to select \xC2\xB7 \xE2\x86\x91/\xE2\x86\x93 to navigate \xC2\xB7 Esc to cancel",
        };
        auto p = detect_bytes(crlf(rows), claude_rules(), 140, 24);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->question ==
              "Test 2 (single-select, 4 options): Pick the third option (Gamma) to check the option order on the card.");
        CHECK(p->labels == (std::vector<std::string>{"Alpha", "Beta", "Gamma", "Delta", "Type something.",
                                                     "Chat about this"}));
        CHECK(p->descriptions == (std::vector<std::string>{"First option", "Second option", "Third option, pick this one",
                                                           "Fourth option", "", ""}));
        CHECK(!p->multi && p->cursor == 0 && p->text_option == 4);
        // Without one, a selected numbered list needs its question mark.
        auto list = rows;
        list[12] = "  5. Epsilon";
        CHECK(!detect_bytes(crlf(list), claude_rules(), 140, 24));
    }

    TEST(detect_signature_ignores_ticking_context)
    {
        // A spinner's row or an elapsed time above the question changes every
        // second while the program waits: the question is the same one.
        auto rows = [](const std::string &tick, const std::string &secs)
        {
            return std::vector<std::string>{
                tick + " Thinking\xE2\x80\xA6 (" + secs + " \xC2\xB7 2.1k tokens)",
                "",
                "Run npm test in 3s or later?",
                "",
                kSel + " 1. Yes",
                "  2. No",
            };
        };
        const auto a = detect_bytes(crlf(rows("\xE2\x9C\xBB", "12s")), claude_rules(), 100, 24);
        const auto b = detect_bytes(crlf(rows("\xE2\x9C\xB6", "13s")), claude_rules(), 100, 24);
        const auto c = detect_bytes(crlf(rows("\xE2\xA0\x8B", "1m 4s")), claude_rules(), 100, 24);
        CHECK(a.has_value() && b.has_value() && c.has_value());
        CHECK(a && b && c && a->signature == b->signature && b->signature == c->signature);
        // The card still shows the row as drawn.
        CHECK(a && !a->detail.empty() && a->detail[0].find("12s") != std::string::npos);
        // Queued requests that differ only in their counter are not the same.
        CHECK(signature_row("Bash command \xC2\xB7 from the general-purpose agent   8 of 9") !=
              signature_row("Bash command \xC2\xB7 from the general-purpose agent   9 of 9"));
        CHECK(signature_row("rm -rf build5s") == "rm -rf build5s");
    }

    TEST(detect_claude_question_with_its_auto_continue_countdown)
    {
        // Claude Code 2.1.3xx counts down the last 20 s before it answers an
        // unanswered question itself, on a row under the dialog. The row
        // changes every second; the question (and its card) does not.
        std::vector<std::string> rows = {
            " \xE2\x98\x90 Order",
            "",
            "Which option should I take?",
            "",
            kSel + " 1. Alpha",
            "     First option",
            "  2. Beta",
            "     Second option",
            "  3. Type something.",
            rep(kRule, 135),
            "  4. Chat about this",
            "",
            "Enter to select \xC2\xB7 \xE2\x86\x91/\xE2\x86\x93 to navigate \xC2\xB7 Esc to cancel",
        };
        const auto plain = detect_bytes(crlf(rows), claude_rules(), 140, 24);
        CHECK(plain.has_value());
        for (const char *n : {"19", "9", "0"})
        {
            auto r = rows;
            r.push_back(std::string(100, ' ') + "auto-continue in " + n + "s \xC2\xB7 any key to stay");
            const auto p = detect_bytes(crlf(r), claude_rules(), 140, 24);
            CHECK(p.has_value());
            CHECK(plain && p && p->signature == plain->signature);
        }
    }

    // On a narrow terminal a label wraps at the label column, where its
    // description starts too: the row under a label that reached the edge
    // continues it; the first row under one that did not is the description,
    // which then takes every row after it.
    TEST(detect_claude_wrapped_label_then_its_description)
    {
        const std::vector<std::string> rows = {
            rep(kRule, 40),
            "Which build should the phone test?",
            "",
            kSel + " 1. Release with the new push wake and",
            "     file transfer",
            "     Ships to TestFlight tonight, with",
            "     notes.",
            "  2. Debug",
            "     Local only.",
            "  3. Type something.",
            rep(kRule, 40),
            "  4. Chat about this",
            "",
            "Enter to select \xC2\xB7 Esc to cancel",
        };
        auto p = detect_bytes(crlf(rows), claude_rules(), 40, 20);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->question == "Which build should the phone test?");
        CHECK(p->labels == (std::vector<std::string>{"Release with the new push wake and file transfer", "Debug",
                                                     "Type something.", "Chat about this"}));
        CHECK(p->descriptions ==
              (std::vector<std::string>{"Ships to TestFlight tonight, with notes.", "Local only.", "", ""}));
        CHECK(p->cursor == 0 && p->text_option == 2);
        // The same menu on a wide terminal: the label fits on its row and the
        // description reads the same.
        auto wide = rows;
        wide[0] = wide[10] = rep(kRule, 100);
        wide[3] = kSel + " 1. Release with the new push wake and file transfer";
        wide.erase(wide.begin() + 4);
        wide[4] = "     Ships to TestFlight tonight, with notes.";
        wide.erase(wide.begin() + 5);
        auto w = detect_bytes(crlf(wide), claude_rules(), 100, 20);
        CHECK(w && w->labels == p->labels && w->descriptions == p->descriptions && w->signature == p->signature);
        // A menu without descriptions has none (and its signature leaves them out).
        auto plain = detect_bytes(claude2_permission(), claude_rules());
        CHECK(plain && plain->descriptions.empty());
        // A long description (five rows here) is still one option: the menu
        // goes on under it. Before, a fourth row under a label lost the card.
        auto tall = rows;
        tall.erase(tall.begin() + 4, tall.begin() + 7);
        tall[3] = kSel + " 1. Release";
        tall.insert(tall.begin() + 4, {"     Ships to TestFlight tonight with", "     the push wake fix, the files fix",
                                       "     and the new question cards, once", "     the release notes are written",
                                       "     and checked."});
        auto t = detect_bytes(crlf(tall), claude_rules(), 40, 24);
        CHECK(t && t->labels == (std::vector<std::string>{"Release", "Debug", "Type something.", "Chat about this"}));
        CHECK(t && t->descriptions.size() == 4 &&
              t->descriptions[0] == "Ships to TestFlight tonight with the push wake fix, the files fix and the new "
                                    "question cards, once the release notes are written and checked.");
    }

    // The same question with multiSelect: checkboxes, descriptions under
    // their labels, an unnumbered Submit row.
    std::vector<std::string> claude_checkboxes(int selected, bool second_checked)
    {
        auto opt = [&](int n, const std::string &label)
        { return (n == selected ? kSel + " " : std::string("  ")) + std::to_string(n) + ". " + label; };
        return {
            "What else goes into this round of fixes?",
            "",
            opt(1, "[ ] Fake-card fix"),
            "         No card for a quoted dialog.",
            opt(2, second_checked ? "[\xE2\x9C\x94] Multi-select cards" : "[ ] Multi-select cards"),
            "         Toggle, then submit.",
            opt(3, "[ ] Faster live screen"),
            "         Snapshot after an answer.",
            opt(4, "[ ] Type something"),
            (selected == 5 ? kSel + "    " : std::string("     ")) + "Submit",
            rep(kRule, 100),
            "  5. Chat about this",
            "",
            "Enter to select \xC2\xB7 \xE2\x86\x91/\xE2\x86\x93 to navigate \xC2\xB7 Esc to cancel",
        };
    }

    TEST(detect_claude_multi_select_question)
    {
        auto p = detect_bytes(crlf(claude_checkboxes(1, true)), claude_rules());
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->multi && p->question == "What else goes into this round of fixes?");
        CHECK(p->labels == (std::vector<std::string>{"Fake-card fix", "Multi-select cards", "Faster live screen"}));
        CHECK(p->descriptions == (std::vector<std::string>{"No card for a quoted dialog.", "Toggle, then submit.",
                                                           "Snapshot after an answer."}));
        CHECK(p->checked == (std::vector<bool>{false, true, false}));
        CHECK(p->cursor == 0 && p->text_option == 3 && p->submit == 4);
        // Checking a box on the computer is the same prompt.
        auto unchecked = detect_bytes(crlf(claude_checkboxes(1, false)), claude_rules());
        CHECK(unchecked && unchecked->signature == p->signature && unchecked->checked[1] == false);

        const std::string down = "\x1b[B", enter = "\r";
        // 1 and 3 on, 2 off: Enter on each that changes, then on Submit.
        CHECK(answer_keys_multi(*p, {0, 2}, claude_rules()) ==
              (std::vector<std::string>{enter, down, enter, down, enter, down, down, enter}));
        // Already as chosen: straight to Submit.
        CHECK(answer_keys_multi(*p, {1}, claude_rules()) ==
              (std::vector<std::string>{down, down, down, down, enter}));
        CHECK(answer_keys_multi(*p, {3}, claude_rules()).empty()); // the text option is no checkbox
        // Submit selected: moving up from there.
        auto on_submit = detect_bytes(crlf(claude_checkboxes(5, false)), claude_rules());
        CHECK(on_submit && on_submit->cursor == 4);
        if (on_submit)
            CHECK(answer_keys_multi(*on_submit, {2}, claude_rules()) ==
                  (std::vector<std::string>{"\x1b[A", "\x1b[A", enter, down, down, enter}));
        // Single-choice keys do not answer it; nor checkbox keys a plain menu.
        auto single = detect_bytes(crlf(claude_question(1)), claude_rules());
        CHECK(single && answer_keys_multi(*single, {0}, claude_rules()).empty());
    }

    // As a phone missed it (2026-10-26): one question beside the Submit
    // tab, drawn in a left bar, its "?" followed by more text. No row ended
    // in "?", so the menu got the "input may be needed" notice, not a card.
    TEST(detect_claude_multi_select_question_with_text_after_its_question_mark)
    {
        const std::vector<std::string> rows = {
            "\xE2\x86\x90  \xE2\x98\x90 Features  \xE2\x9C\x94 Submit  \xE2\x86\x92",
            "",
            "\xE2\x94\x82 Test 2 (multi-select): which features should the test build enable? Pick two or more.",
            "",
            kSel + " 1. [ ] Push wake",
            "         Data-only push to wake the app for fetch.",
            "  2. [ ] File transfer",
            "         media/1 /put and /get, up to 10 MB.",
            "  3. [ ] Question cards",
            "         AskUserQuestion forwarded as phone cards.",
            "  4. [ ] Audit log",
            "         Write every remote input to the session log.",
            "  5. [ ] Type something",
            "     Submit",
            rep(kRule, 135),
            "  6. Chat about this",
            "",
            "Enter to select \xC2\xB7 \xE2\x86\x91/\xE2\x86\x93 to navigate \xC2\xB7 Esc to cancel",
        };
        auto p = detect_bytes(crlf(rows), claude_rules(), 140, 24);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->multi);
        CHECK(p->question == "Test 2 (multi-select): which features should the test build enable? Pick two or more.");
        CHECK(p->labels == (std::vector<std::string>{"Push wake", "File transfer", "Question cards", "Audit log"}));
        CHECK(p->descriptions == (std::vector<std::string>{"Data-only push to wake the app for fetch.",
                                                           "media/1 /put and /get, up to 10 MB.",
                                                           "AskUserQuestion forwarded as phone cards.",
                                                           "Write every remote input to the session log."}));
        CHECK(p->checked == std::vector<bool>(4, false));
        CHECK(p->cursor == 0 && p->text_option == 4 && p->submit == 5);
    }

    // A question with previews (a live test, 2026-10-26): each option's
    // preview in a box beside the options, its notes line under the box, and
    // "Chat about this" without a number. The box is not part of the labels,
    // and its rows below the options are not text under the menu.
    TEST(detect_claude_question_with_previews)
    {
        const std::string box = "\xE2\x94\x82"; // │
        auto pane = [&](const std::string &code)
        { return std::string(34, ' ') + box + " " + code + std::string(41 - code.size(), ' ') + box; };
        const std::vector<std::string> rows = {
            rep(kRule, 135),
            " \xE2\x98\x90 Style",
            "",
            "Test 3 (previews): Which function style do you prefer?",
            "",
            kSel + " 1. Early return                 \xE2\x94\x8C" + rep(kRule, 42) + "\xE2\x94\x90",
            "  2. Single exit                  " + box + " int f(int x) {" + std::string(27, ' ') + box,
            "  3. Ternary                      " + box + "     if (x < 0) return -1;" + std::string(16, ' ') + box,
            pane("    if (x == 0) return 0;"),
            pane("    return x * 2;"),
            pane("}"),
            std::string(34, ' ') + "\xE2\x94\x94" + rep(kRule, 42) + "\xE2\x94\x98",
            "",
            std::string(34, ' ') + "Notes: press n to add notes",
            "",
            rep(kRule, 135),
            "  Chat about this",
            "",
            "Enter to select \xC2\xB7 \xE2\x86\x91/\xE2\x86\x93 to navigate \xC2\xB7 n to add notes \xC2\xB7 Esc to cancel",
        };
        auto p = detect_bytes(crlf(rows), claude_rules(), 136, 24);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(!p->multi && p->question == "Test 3 (previews): Which function style do you prefer?");
        CHECK(p->labels == (std::vector<std::string>{"Early return", "Single exit", "Ternary"}));
        CHECK(p->cursor == 0 && p->panel);
        // The number moves the selection there; Enter picks it.
        CHECK(answer_keys(*p, 2, claude_rules(), false) == (std::vector<std::string>{"3", "\r"}));
        // Without the box a number picks at once: no Enter after it.
        auto plain = detect_bytes(crlf(claude_question(1)), claude_rules());
        CHECK(plain && !plain->panel && answer_keys(*plain, 1, claude_rules(), false) == std::vector<std::string>{"2"});
    }

    // A multi-select page of a question with several pages (a live test,
    // 2026-10-26): the row under its checkboxes reads "Next", not "Submit",
    // until the last page.
    std::vector<std::string> claude_checkbox_page(int selected)
    {
        auto opt = [&](int n, const std::string &label)
        { return (n == selected ? kSel + " " : std::string("  ")) + std::to_string(n) + ". " + label; };
        return {
            rep(kRule, 135),
            "\xE2\x86\x90  \xE2\x98\x92 Color  \xE2\x98\x90 Days  \xE2\x98\x90 Ship  \xE2\x9C\x94 Submit  \xE2\x86\x92",
            "",
            "Test 4b: Which days are you available?",
            "",
            opt(1, "[ ] Monday"),
            "         Start of week",
            opt(2, "[ ] Wednesday"),
            "         Midweek",
            opt(3, "[ ] Friday"),
            "         End of week",
            opt(4, "[ ] Type something"),
            (selected == 5 ? kSel + "    " : std::string("     ")) + "Next",
            rep(kRule, 135),
            "  5. Chat about this",
            "",
            "Enter to select \xC2\xB7 Tab/Arrow keys to navigate \xC2\xB7 Esc to cancel",
        };
    }

    TEST(detect_claude_multi_select_page_with_next)
    {
        auto p = detect_bytes(crlf(claude_checkbox_page(1)), claude_rules(), 136, 24);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->multi && p->question == "Test 4b: Which days are you available?");
        CHECK(p->labels == (std::vector<std::string>{"Monday", "Wednesday", "Friday"}));
        CHECK(p->descriptions == (std::vector<std::string>{"Start of week", "Midweek", "End of week"}));
        CHECK(p->cursor == 0 && p->text_option == 3 && p->submit == 4);
        const std::string down = "\x1b[B", enter = "\r";
        // Monday and Friday: Enter on each, then on Next.
        CHECK(answer_keys_multi(*p, {0, 2}, claude_rules()) ==
              (std::vector<std::string>{enter, down, down, enter, down, down, enter}));
    }

    TEST(profile_menu_checkbox_keys)
    {
        const AskRules claude = claude_rules();
        CHECK(claude.menu.checkbox_off == "[ ]" && claude.menu.checkbox_on == "[\xE2\x9C\x94]");
        CHECK(claude.menu.toggle == "\r" && claude.menu.submit == (std::vector<std::string>{"Submit", "Next"}));
        std::string err;
        for (const auto *menu : {R"({"checkbox":{"off":"[ ]","on":"[ ]","submit":"OK"}})",
                                 R"({"checkbox":{"off":"[ ]","on":"[x]"}})",
                                 R"({"checkbox":{"off":"[ ]","on":"[x]","submit":"OK","toggle":""}})",
                                 R"({"checkbox":{"off":"[ ]","on":"[x]","submit":"OK","tick":" "}})",
                                 R"({"unselected":["o"],"checkbox":{"off":"[ ]","on":"[x]","submit":"OK"}})",
                                 R"({"input_row":"("})", R"({"text_option":"["})"})
        {
            auto doc = json::Value::parse(
                std::string(R"({"schema":"y-run-profile/1","name":"t","version":"1","asks":{"menu":)") + menu + "}}");
            CHECK(doc.has_value());
            CHECK(!parse_profile(*doc, "test", &err));
            CHECK(err.find("asks.menu") != std::string::npos);
        }
    }

    TEST(detect_abstains)
    {
        const AskRules rules = claude_rules();
        // A numbered list in the conversation: no selected row.
        CHECK(!detect_bytes(crlf({"\xE2\x8F\xBA Steps:", "  1. Install", "  2. Test", "", "> "}), rules));
        // A menu, but nothing above it reads as a question.
        CHECK(!detect_bytes(crlf({" Select a model", " " + kSel + " 1. Opus", "   2. Sonnet"}), rules));
        // One option is not a menu.
        CHECK(!detect_bytes(crlf({" Continue?", " " + kSel + " 1. Yes"}), rules));
        // A dialog that has scrolled into history: output continues below.
        std::vector<std::string> old = {" Do you want to proceed?", " " + kSel + " 1. Yes", "   2. No"};
        for (int i = 0; i < 10; ++i)
            old.push_back("log line " + std::to_string(i));
        CHECK(!detect_bytes(crlf(old), rules));
        // Two selected rows: not a menu we understand.
        CHECK(!detect_bytes(crlf({" Pick?", " " + kSel + " 1. A", " " + kSel + " 2. B"}), rules));
        // Menus off in the profile: nothing.
        AskRules off;
        CHECK(!detect_bytes(claude2_permission(), off));
        // Claude Code's folder-trust dialog hides the numbers: no card (a notice).
        CHECK(!detect_bytes(crlf({" Quick safety check: is this a project you created or one you trust?",
                                  "", " " + kSel + " No, exit", "   Yes, I trust this folder", "",
                                  " Enter to confirm \xC2\xB7 Esc to cancel"}),
                            rules));
    }

    TEST(detect_ascii_pointer)
    {
        // Where Unicode is unavailable Claude Code draws the selection as ">".
        std::string bytes = claude2_permission();
        const std::string sel = kSel + " 1. Yes";
        bytes.replace(bytes.find(sel), sel.size(), "> 1. Yes");
        auto p = detect_bytes(bytes, claude_rules());
        CHECK(p && p->cursor == 0 && p->labels.size() == 3);
    }

    TEST(detect_yes_no_on_the_cursor_row_only)
    {
        std::string err;
        const AskRules rules = load_profile("generic", &err)->asks;
        auto p = detect_bytes("Copying...\r\ndone\r\nOverwrite config.json? [y/N] ", rules);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "yes_no");
        CHECK(p->question == "Overwrite config.json? [y/N]");
        CHECK(p->labels == (std::vector<std::string>{"Yes", "No"}));
        CHECK(p->detail == (std::vector<std::string>{"Copying...", "done"}));
        // Line input needs Enter; a program reading single keys gets the key.
        CHECK(answer_keys(*p, 0, rules, true) == std::vector<std::string>{"y\r"});
        CHECK(answer_keys(*p, 1, rules, false) == std::vector<std::string>{"n"});
        // Answered and moved on: history, not a prompt.
        CHECK(!detect_bytes("Overwrite config.json? [y/N] y\r\nDone.\r\n$ ", rules));
        // A question mark alone is not enough.
        CHECK(!detect_bytes("Is this a question? ", rules));
    }

    TEST(detect_arrow_answers)
    {
        AskRules rules = claude_rules();
        rules.menu.answer = "arrows";
        auto p = detect_bytes(claude2_permission(), rules);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(answer_keys(*p, 2, rules, false) == (std::vector<std::string>{"\x1b[B", "\x1b[B", "\r"}));
        CHECK(answer_keys(*p, 0, rules, false) == std::vector<std::string>{"\r"});
        // A profile's text option is picked with Enter too. Only a parser
        // whose program opens the field on the move leaves it out (copilot).
        rules.menu.text_option = "^Something else$";
        auto other = detect_bytes(crlf({" Which planet?", " " + kSel + " 1. Mars", "   2. Venus",
                                        "   3. Something else"}),
                                  rules);
        CHECK(other && other->text_option == 2 && !other->text_opens_on_move);
        if (other)
            CHECK(answer_keys(*other, 2, rules, false) == (std::vector<std::string>{"\x1b[B", "\x1b[B", "\r"}));
    }

    std::optional<DetectedPrompt> detect_with_bg(const std::string &bytes, const AskRules &rules,
                                                 int cols = 100, int rows = 30)
    {
        Screen sc(cols, rows);
        sc.feed(bytes);
        return detect_prompt(sc.text_rows(), sc.shown_cursor_row(), rules, sc.background_rows());
    }

    AskRules profile_rules(const char *name)
    {
        std::string err;
        return load_profile(name, &err)->asks;
    }

    // Codex CLI 0.178.0. The last row is replaced by the composer when
    // the dialog is gone. A digit acts immediately, including on page 1/2.
    TEST(codex_approval_target_and_keys)
    {
        const auto rules = profile_rules("codex");
        const std::string footer = "  Press enter to confirm or esc to cancel";
        const std::string command = "  Would you like to run the following command?";
        const std::string edits = "  Would you like to make the following edits?";
        const std::string permissions = "  Would you like to grant these permissions?";
        auto dialog = [&](const std::string &question, const std::string &target, bool moved = false)
        {
            return crlf({"  $ an old command", "", question, "", "  Environment: local", target, "",
                         moved ? "  1. Yes, proceed (y)" : "› 1. Yes, proceed (y)",
                         moved ? "› 2. No, and tell Codex what to do differently (esc)"
                               : "  2. No, and tell Codex what to do differently (esc)",
                         "", footer});
        };
        const auto bytes = dialog(command, "  $ sleep 1s");
        const auto p = detect_bytes(bytes, rules);
        CHECK(p && p->kind == "menu" && p->cursor == 0 && p->labels.size() == 2);
        if (!p)
            return;
        CHECK(p->detail == (std::vector<std::string>{"Environment: local", "$ sleep 1s"}));
        CHECK(answer_keys(*p, 0, rules, false) == std::vector<std::string>{"1"});
        CHECK(answer_keys(*p, 1, rules, true) == std::vector<std::string>{"2"});
        const auto moved = detect_bytes(dialog(command, "  $ sleep 1s", true), rules);
        CHECK(moved && moved->cursor == 1 && moved->signature == p->signature);
        const auto changed = detect_bytes(dialog(command, "  $ sleep 5s"), rules);
        CHECK(changed && changed->signature != p->signature);
        auto file = detect_bytes(dialog(edits, "  Destination: /tmp/hello.txt"), rules);
        CHECK(file && file->labels.size() == 2 && !file->detail.empty() && file->detail.back() == "Destination: /tmp/hello.txt");
        auto host = detect_bytes(dialog("  Do you want to approve network access to \"example.com\"?",
                                        "  Reason: network request blocked"),
                                 rules);
        CHECK(host && host->labels.size() == 2 && host->question.find("example.com") != std::string::npos);
        auto grant = detect_bytes(crlf({permissions, "", "  Permission rule: network", "",
                                        "› 1. Yes, grant these permissions for this turn (y)",
                                        "  2. Yes, grant for this turn with strict auto review (r)",
                                        "  3. Yes, grant these permissions for this session (a)",
                                        "  4. No, continue without permissions (d)", "", footer}),
                                  rules);
        CHECK(grant && grant->labels.size() == 4 &&
              answer_keys(*grant, 3, rules, false) == std::vector<std::string>{"4"});
        CHECK(!detect_bytes(bytes + "\r\n› Ask Codex to do anything", rules));
        CHECK(!detect_bytes(bytes.substr(0, bytes.size() - footer.size()), rules));

        // Do not accept an earlier command from scrollback, a clipped target,
        // a partial list of choices, or a hidden destination.
        for (const auto &unsafe : {dialog(command, "  Reason: missing command"),
                                   dialog(command, "  $ echo partial\r\n  [… 34 lines] ⌃a view all"),
                                   dialog(edits, "  Destination: unavailable"),
                                   crlf({"  Folder access", "  /tmp/project", "› 1. Open restricted",
                                         "  2. Back to Agent Command Center", "  enter continue · esc back · ⌃c quit"}),
                                   crlf({command, "  $ echo abc", "› 1. Yes, proceed (y)",
                                         "  2. Yes, and don't ask again for commands", footer}),
                                   crlf({"  [… 34 lines] ⌃g view all", "› 1. Yes, proceed (y)",
                                         "  2. No, and tell Codex what to do differently (esc)", footer})})
        {
            const auto review = detect_bytes(unsafe, rules);
            CHECK(review && review->kind == "menu" && review->labels.empty());
            CHECK(review && answer_keys(*review, 0, rules, false).empty());
        }
    }

    TEST(codex_numbered_questions_and_notes)
    {
        const auto rules = profile_rules("codex");
        const auto form = [](int page)
        {
            return crlf({"  Question " + std::to_string(page) + "/2 (1 unanswered)", "  Choose a color.", "",
                         "  › 1. Blue               Blue background",
                         "    2. Red                Red background",
                         "    3. None of the above  Optionally, add details in notes (tab)", ""});
        };
        const std::string footer = "  tab to add notes | enter to submit all | ←/→ to navigate questions | esc to interrupt";
        auto p = detect_bytes(form(1) + footer, rules);
        CHECK(p && p->question == "Choose a color." && p->cursor == 0);
        CHECK(p && p->labels == (std::vector<std::string>{"Blue", "Red", "None of the above"}));
        CHECK(p && p->descriptions.size() == 3 && p->descriptions[0] == "Blue background");
        CHECK(p && answer_keys(*p, 1, rules, false) == std::vector<std::string>{"2"});
        const auto next = detect_bytes(form(2) + footer, rules);
        CHECK(next && p && next->signature != p->signature);
        CHECK(!detect_bytes(form(1) + "  › Add notes\r\n  tab or esc to clear notes | enter to submit answer", rules));
        CHECK(!detect_bytes(form(1) + footer + "\r\n› quoted question", rules));
    }

    // "Blue  Keeps the contrast" — the descriptions are a column of their own
    // and wrap there. The footer wraps too.
    TEST(codex_wrapped_descriptions_stay_with_their_options)
    {
        const auto rules = profile_rules("codex");
        const auto p = detect_bytes(crlf({"  Question 1/2 (2 unanswered)", "  Which color should the header use?", "",
                                          "  › 1. Blue (Recommended)  Matches the rest of the site and keeps the",
                                          "                           contrast high.",
                                          "    2. Red                 Stands out more.",
                                          "    3. None of the above   Optionally, add details in notes (tab)", "",
                                          "  tab to add notes | enter to submit answer | ←/→ to navigate questions",
                                          "  esc to interrupt"}),
                                    rules);
        CHECK(p && p->labels == (std::vector<std::string>{"Blue (Recommended)", "Red", "None of the above"}));
        CHECK(p && p->descriptions.size() == 3 &&
              p->descriptions[0] == "Matches the rest of the site and keeps the contrast high." &&
              p->descriptions[1] == "Stands out more.");
    }

    TEST(codex_list_popups)
    {
        const auto rules = profile_rules("codex");
        const std::string footer = "  enter select · esc back";
        // Near a usage limit; the countdown is not part of the question.
        const auto limit = [&](const std::string &left, const std::string &hint)
        {
            return crlf({"• Done.", "", "  Approaching rate limits", "  Switch to gpt-6-luna for lower credit usage?", "",
                         "› 1. Switch to gpt-6-luna                  Uses fewer credits for upcoming turns",
                         "  2. Keep current model",
                         "  3. Keep current model (never show again)  Hide future rate limit reminders about",
                         "                                            switching models", "", left, hint});
        };
        const auto p = detect_bytes(limit("  Dismissing in 20 seconds", footer), rules);
        CHECK(p && p->question == "Switch to gpt-6-luna for lower credit usage?");
        if (!p)
            return;
        CHECK(p->detail == std::vector<std::string>{"Approaching rate limits"});
        CHECK(p->labels == (std::vector<std::string>{"Switch to gpt-6-luna", "Keep current model",
                                                     "Keep current model (never show again)"}));
        CHECK(p->descriptions[1].empty() &&
              p->descriptions[2] == "Hide future rate limit reminders about switching models");
        CHECK(answer_keys(*p, 1, rules, false) == std::vector<std::string>{"2"});
        const auto later = detect_bytes(limit("  Dismissing in 3 seconds", "  Press enter to confirm or esc to go back"), rules);
        CHECK(later && later->signature == p->signature);
        const auto under = detect_bytes(limit("", footer) + "\r\n  Dismissing in 9 seconds", rules);
        CHECK(under && under->signature == p->signature);

        const auto plan = detect_bytes(crlf({"  Implement this plan?", "", "",
                                             "› 1. Yes, implement this plan  Switch to Default and start coding",
                                             "  2. No, stay in Plan mode     Continue planning with the model", "",
                                             footer}),
                                       rules);
        CHECK(plan && plan->question == "Implement this plan?" && plan->labels.size() == 2);
        // What Codex may run is reviewed on the computer.
        const auto hooks = detect_bytes(crlf({"  Hooks need review", "  1 hook is new or changed.", "",
                                              "› 1. Review hooks", "  2. Trust all and continue",
                                              "  3. Continue without trusting (hooks won't run)", "",
                                              "  enter confirm · esc skip"}),
                                        rules);
        CHECK(hooks && hooks->kind == "menu" && hooks->labels.empty());
        // A picker with a search field takes text.
        CHECK(!detect_bytes(crlf({"  Resume a session", "", "  Search:", "› fix the tests", "  add a button", "", footer}), rules));
        // Not the last thing on the screen: a quote.
        CHECK(!detect_bytes(limit("", footer) + "\r\n› Ask Codex to do anything", rules));
    }

    // Questions printed in the transcript (request_user_input_async), as
    // Codex 0.178.0 draws them. The composer stays; a message answers them.
    TEST(codex_open_questions)
    {
        const auto rules = profile_rules("codex");
        using V = std::vector<std::string>;
        const std::string edge = "────────────────────────────────";
        const V composer = {edge, "› Ask Codex to do anything", edge, "  GPT-6.3-Astra default · /tmp"};
        auto screen = [&](V rows, const DetectedPrompt *open = nullptr)
        {
            rows.insert(rows.end(), composer.begin(), composer.end());
            Screen sc(100, 40);
            sc.feed(crlf(rows));
            return detect_prompt(sc.text_rows(), sc.shown_cursor_row(), rules, sc.background_rows(), open);
        };
        const V color = {"? Which color do you want?", "", "  • Red", "  • Green", ""};
        const V name = {"? What should the release be called? Give a short name that fits on one line", "  of the changelog.", "",
                        "  It will be public.", ""};
        auto join = [](std::initializer_list<V> parts)
        {
            V out;
            for (const auto &p : parts)
                out.insert(out.end(), p.begin(), p.end());
            return out;
        };
        const V ask = {"", "› Ask me two questions using the question tool, then", "  wait.", ""};
        const V waiting = {"• Working (2s • esc to interrupt)", "", "• Queued follow-up inputs", "  ? 2 questions",
                           "    ⇧← to answer", ""};

        const auto p = screen(join({ask, color, name, waiting}));
        CHECK(p && p->kind == "questions" && p->questions.size() == 2 && p->detail.empty());
        if (!p || p->questions.size() != 2)
            return;
        CHECK(p->questions[0].title == "Which color do you want?" && p->questions[0].options == (V{"Red", "Green"}));
        CHECK(p->questions[1].title == "What should the release be called? Give a short name that fits on one line "
                                       "of the changelog. It will be public." &&
              p->questions[1].options.empty());
        // The turn's end is not part of the last question.
        const auto ended = screen(join({ask, color, name, {"  Worked for <1s • 14:35", ""}}));
        CHECK(ended && ended->signature == p->signature);

        // Scrolled away under the pinned message (cut with "…"), they stay open...
        const V pinned = {"› Ask me two questions using the question…"};
        const V work = {"• line 1", "  line 2", ""};
        const auto half = screen(join({pinned, {"  • Green", ""}, name, work}), &*p);
        CHECK(half && half->signature == p->signature && half->questions.size() == 2);
        const auto gone = screen(join({pinned, work}), &*p);
        CHECK(gone && gone->signature == p->signature);
        CHECK(!screen(join({pinned, work})));
        // ...and a later one is added to them.
        const V size = {"? Which size?", "", "  • Small", "  • Large", ""};
        const auto more = screen(join({pinned, work, size}), &*p);
        CHECK(more && more->questions.size() == 3 && more->questions[2].title == "Which size?");
        // Scrolled back on the computer: nothing new is known.
        const V back = {"                    ↓ Back to bottom · esc"};
        CHECK(!screen(join({ask, color, back})));
        const auto kept = screen(join({ask, color, back}), &*p);
        CHECK(kept && kept->signature == p->signature);

        // The next message closes them, even when it reads the same.
        CHECK(!screen(join({ask, color, {"› Red", "", "• Thanks."}}), &*p));
        CHECK(!screen(join({ask, color, name, ask}), &*p));
        // Seen only in part from the start.
        const auto cut = screen(join({pinned, {"  • Green", ""}, size}));
        CHECK(cut && cut->questions.size() == 1 && cut->detail.size() == 1);
        const auto counted = screen(join({pinned, size, waiting}));
        CHECK(counted && counted->detail == V{"Earlier questions are above the top of the screen (1)."});
        // The model's own text is indented: it is not a question of Codex's.
        CHECK(!screen(join({ask, {"• Pick one:", "", "  ? Which color?", "  • Red", "  • Green", ""}})));
    }

    TEST(copilot_approvals_include_preview_and_guard_incomplete_menus)
    {
        const auto rules = profile_rules("copilot");
        const std::string footer = "│ ↑/↓ to navigate · enter to select · esc to cancel │";
        const std::string command = "│ Do you want to run this command? │";
        auto dialog = [&](const std::string &preview, const std::string &question, const std::string &hint)
        {
            return crlf({"╭──────────────╮", "│ Review this action │", "│ ────────── │", preview,
                         "│  │", question, "│  │", "│ ❯ 1. Yes │", "│   2. Yes, and don't ask again │",
                         "│   3. No, and tell Copilot what to do differently (Esc to stop) │",
                         "│  │", hint, "╰──────────────╯"});
        };
        auto box = [](const std::string &line)
        { return crlf({"│ ╭──────────╮ │", "│ │ " + line + " │ │", "│ ╰──────────╯ │"}); };
        const auto bytes = dialog(box("sleep 1s"), command, footer);
        const auto p = detect_bytes(bytes, rules);
        CHECK(p && p->kind == "menu" && p->labels.size() == 3 && p->cursor == 0);
        if (!p)
            return;
        CHECK(p->detail == (std::vector<std::string>{"Review this action", "sleep 1s"}));
        CHECK(answer_keys(*p, 0, rules, false) == std::vector<std::string>{"1"});
        CHECK(answer_keys(*p, 2, rules, false) == std::vector<std::string>{"\x1b"});
        const auto changed = detect_bytes(dialog(box("sleep 5s"), command, footer), rules);
        CHECK(changed && changed->signature != p->signature);
        const auto edit = detect_bytes(dialog("│ 1 + hello │", "│ Do you want to edit hello.txt? │", footer), rules);
        CHECK(edit && edit->labels.size() == 3 && edit->detail.back() == "1 + hello");
        CHECK(!detect_bytes(bytes + "\r\n❯ Ask anything", rules));
        for (const auto &unsafe : {dialog("│ hidden │", command, footer),
                                   dialog(box("partial"), command, "│ ↑/↓ to navigate · pgup/pgdn to scroll · enter to select · esc to cancel │"),
                                   dialog(box("echo …"), command, footer),
                                   dialog("│ /tmp │", "│ Do you trust the files in this folder? │", footer)})
        {
            const auto review = detect_bytes(unsafe, rules);
            CHECK(review && review->kind == "menu" && review->labels.empty());
        }
    }

    TEST(copilot_questions_move_before_enter_and_wait_for_other_text)
    {
        const auto rules = profile_rules("copilot");
        const std::string edge = "────────────────";
        // The form's gap leaves a blank row below the message.
        const std::string header = crlf({edge, " Copilot needs information.", " Pick a color.", "", ""});
        const std::string footer = " ↑/↓ select · enter accept · ctrl+d decline · esc cancel";
        auto p = detect_bytes(header + crlf({" Which color?:", " ❯ Blue", "   Red", "   Other (type your answer)",
                                             "", footer, edge}),
                              rules);
        CHECK(p && p->question == "Which color?" && p->cursor == 0 && p->text_option == 2 && p->text_opens_on_move);
        if (!p)
            return;
        CHECK(answer_keys(*p, 1, rules, false) == (std::vector<std::string>{"\x1b[B", "\r"}));
        CHECK(answer_keys(*p, 2, rules, false) == (std::vector<std::string>{"\x1b[B", "\x1b[B"}));
        const auto open = detect_bytes(header + crlf({" Which color?:", "   Blue", "   Red",
                                                      " ❯ Other (type your answer below)", "", footer,
                                                      edge, edge, "❯ Type your answer...", edge}),
                                       rules);
        CHECK(open && open->signature == p->signature && open->cursor == open->text_option);
        const auto text = detect_bytes(header + crlf({" Which color?", edge, " ❯", edge, "",
                                                      " enter accept · ctrl+d decline · esc cancel", edge}),
                                       rules);
        CHECK(text && text->kind == "text" && text->question == "Which color?");
        // Back on an answered question, its answer is marked in the cursor column.
        const auto back = detect_bytes(header + crlf({" Which color?:", " ❯ Blue", " ✓ Red",
                                                      "   Other (type your answer)", "", footer, edge}),
                                       rules);
        CHECK(back && back->signature == p->signature && back->cursor == 0);
    }

    TEST(copilot_multi_select_toggles_with_space_then_accepts)
    {
        const auto rules = profile_rules("copilot");
        const std::string edge = "────────────────";
        const std::string footer = " ↑/↓ select · space toggle · enter accept · tab next · shift+tab prev · "
                                   "ctrl+d decline · esc cancel";
        auto form = [&](const std::string &apple, const std::string &other, const std::vector<std::string> &below)
        {
            std::vector<std::string> rows = {edge, " Copilot needs information.", " Choose fruits and a size.", "",
                                             "  [Which fruits?]  Which size?", "", " Which fruits?:",
                                             " Select as many as you like.", apple, "   • Banana", "   • Cherry",
                                             other, "", footer, edge};
            rows.insert(rows.end(), below.begin(), below.end());
            return crlf(rows);
        };
        // The description is context, not the question.
        const auto p = detect_bytes(form(" ❯ ✓ Apple", "   • Other (type your answer)", {}), rules);
        CHECK(p && p->multi && p->question == "Which fruits?" && p->cursor == 0 && p->submit == 2);
        if (!p)
            return;
        CHECK(p->labels == (std::vector<std::string>{"Apple", "Banana", "Cherry"}));
        CHECK(p->checked == (std::vector<bool>{true, false, false}));
        CHECK(p->detail.back() == "Select as many as you like.");
        // Space toggles; Enter on any option accepts the checked ones.
        CHECK(answer_keys_multi(*p, {0, 2}, rules) == (std::vector<std::string>{"\x1b[B", "\x1b[B", " ", "\r"}));
        CHECK(answer_keys_multi(*p, {1}, rules) == (std::vector<std::string>{" ", "\x1b[B", " ", "\x1b[B", "\r"}));
        // Other opens its editor below the form; Up closes it.
        const auto open = detect_bytes(form("   ✓ Apple", " ❯ • Other (type your answer below)",
                                            {edge, "❯ Type your answer...", edge}),
                                       rules);
        CHECK(open && open->signature == p->signature && open->cursor == 3 && open->text_option == 3);
        CHECK(open && answer_keys_multi(*open, {0}, rules) == (std::vector<std::string>{"\x1b[A", "\r"}));
        // An empty answer closes it and leaves the cursor there.
        const auto left = detect_bytes(form("   ✓ Apple", " ❯ • Other (type your answer)", {}), rules);
        CHECK(left && left->labels.empty());
    }

    // Antigravity CLI 1.6.2, from recorded sessions.
    std::string agy_dialog(const std::string &title, const std::vector<std::string> &body, const std::string &hint)
    {
        std::vector<std::string> rows = {"● Ran (…) (ctrl+o to expand)", "", title, rep(kRule, 100), ""};
        rows.insert(rows.end(), body.begin(), body.end());
        rows.insert(rows.end(), {"", "  " + hint, "esc to cancel          Gemini Helium · high · ⚑ 1 needs you"});
        return crlf(rows);
    }

    TEST(agy_approvals_show_the_whole_action_or_ask_for_local_review)
    {
        const auto rules = profile_rules("agy");
        const std::string hint = "↑/↓ Navigate · tab Amend · ctrl+g edit/expand command";
        const std::vector<std::string> options = {"", "Run this command?", "> 1. Yes, run command",
                                                  "  2. Yes, and always allow for commands that",
                                                  "start with 'sleep'", "  3. No, cancel"};
        auto command = [&](std::vector<std::string> rows)
        {
            rows.insert(rows.begin(), "Requesting permission for:");
            rows.insert(rows.end(), options.begin(), options.end());
            return agy_dialog("Command", rows, hint);
        };
        const auto p = detect_bytes(command({"   sleep 1s"}), rules);
        CHECK(p && p->question == "Run this command?" && p->cursor == 0 && p->text_option == -1);
        if (!p)
            return;
        CHECK(p->labels == (std::vector<std::string>{"Yes, run command",
                                                     "Yes, and always allow for commands that start with 'sleep'",
                                                     "No, cancel"}));
        CHECK(p->detail == std::vector<std::string>{"   sleep 1s"});
        CHECK(answer_keys(*p, 2, rules, false) == std::vector<std::string>{"3"});
        const auto changed = detect_bytes(command({"   sleep 5s"}), rules);
        CHECK(changed && changed->signature != p->signature);

        auto file = [&](const std::string &title, const std::string &path, const std::string &last)
        {
            return agy_dialog(title, {path, "   1  -  a", last, "", "  shift+tab to auto-approve file edits", "Accept this file edit?", "> 1. Yes, accept this change", "  2. No, reject this change"},
                              "↑/↓ Navigate · f full diff · ctrl+r Review");
        };
        const auto edit = detect_bytes(file("Pending edit", "/tmp/a.py  +1 -1", "   1  +  b"), rules);
        CHECK(edit && edit->question == "Accept this file edit?" && edit->labels.size() == 2);
        CHECK(edit && edit->detail == (std::vector<std::string>{"/tmp/a.py  +1 -1", "   1  -  a", "   1  +  b"}));

        // A shortened file says so right below its path.
        const auto part = detect_bytes(file("Create file", "/tmp/a.py  +40", "  … 31 more lines (f for full diff)"), rules);
        CHECK(part && part->labels.size() == 2 &&
              part->detail == (std::vector<std::string>{
                                  "/tmp/a.py  +40", "(shortened: 31 more lines are on the computer)", "   1  -  a"}));

        // A shortened command, a path cut at the edge, or the title scrolled away.
        const auto whole = command({"   sleep 1s"});
        for (const auto &partial : {command({"   python3 <<'EOF'", "   ⋯ (44 lines hidden)"}),
                                    file("Create file", "/tmp/a.p", "   1  +  b"),
                                    whole.substr(whole.find("Requesting"))})
        {
            const auto review = detect_bytes(partial, rules);
            CHECK(review && review->kind == "menu" && review->labels.empty());
        }
        // Answered: the input box is back.
        CHECK(!detect_bytes(whole + crlf({"", rep(kRule, 100), ">", rep(kRule, 100), "? for shortcuts"}), rules));
        // Folder trust has no numbers and no such status row.
        CHECK(!detect_bytes(crlf({"Do you trust the contents of this project?", "", "> Yes, I trust this folder",
                                  "  No, exit", "", "  ↑/↓ Navigate · enter Confirm"}),
                            rules));
    }

    TEST(agy_questions_choices_and_write_in)
    {
        const auto rules = profile_rules("agy");
        const auto size = [&](const std::vector<std::string> &rows, const std::string &hint)
        {
            std::vector<std::string> body = {"Question 2/2: Which size?", ""};
            body.insert(body.end(), rows.begin(), rows.end());
            return detect_bytes(agy_dialog("Question", body, hint), rules);
        };
        const std::string pick = "↑/↓ Navigate · ← Back · enter Submit All · esc Skip";
        const auto p = size({"> 1. Small", "  2. Large", "  3. Write-in..."}, pick);
        CHECK(p && p->question == "Which size?" && p->text_option == 2 && p->active_tab == 1 && !p->form.empty());
        if (!p)
            return;
        CHECK(answer_keys(*p, 1, rules, false) == std::vector<std::string>{"2"});
        CHECK(answer_keys(*p, 2, rules, false) == std::vector<std::string>{"3"});
        // The open field takes a number as text: no option can be picked.
        const auto open = size({"  1. Small", "  2. Large", "> 3. Write-in...", "", "  Your answer:", "", ""},
                               "enter Submit All · esc Back");
        CHECK(open && open->signature == p->signature && open->cursor == open->text_option);
        CHECK(open && answer_keys(*open, 0, rules, false).empty());
        // On that row with the field closed, typed text would pick options.
        const auto closed = size({"  1. Small", "  2. Large", "> 3. Write-in..."}, pick);
        CHECK(closed && closed->labels.empty());

        const std::string toggle = "↑/↓ Navigate · space Toggle · enter Submit · esc Skip";
        const auto multi = size({"  1. [x] Cheese", "> 2. [ ] Ham", "  3. [ ] Olives", "  4. Write-in..."}, toggle);
        CHECK(multi && multi->multi && multi->checked == (std::vector<bool>{true, false, false}));
        CHECK(multi && multi->labels == (std::vector<std::string>{"Cheese", "Ham", "Olives"}));
        CHECK(multi && answer_keys_multi(*multi, {1, 2}, rules) == (std::vector<std::string>{"1", "2", "3", "\r"}));
        const auto typing = size({"  1. [x] Cheese", "  2. [ ] Ham", "> 3. Write-in...", "", "  Your answer:"},
                                 "enter Submit · esc Back");
        CHECK(typing && typing->multi && answer_keys_multi(*typing, {0}, rules).empty());
    }

    TEST(detect_letter_options)
    {
        const AskRules rules = profile_rules("aider");
        auto p = detect_bytes("calc.py\r\nAdd file to the chat? (Y)es/(N)o/(D)on't ask again [Yes]: ", rules);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "yes_no");
        CHECK(p->labels == (std::vector<std::string>{"Yes", "No", "Don't ask again"}));
        CHECK(p->detail == std::vector<std::string>{"calc.py"});
        // prompt_toolkit reads raw keys but wants Enter.
        CHECK(answer_keys(*p, 0, rules, false) == std::vector<std::string>{"y\r"});
        CHECK(answer_keys(*p, 2, rules, false) == std::vector<std::string>{"d\r"});
        CHECK(answer_keys(*p, 1, rules, true) == std::vector<std::string>{"n\r"}); // never Enter twice
        auto five = detect_bytes("Run shell commands? (Y)es/(N)o/(A)ll/(S)kip all/(D)on't ask again [Yes]: ", rules);
        CHECK(five && five->labels == (std::vector<std::string>{"Yes", "No", "All", "Skip all", "Don't ask again"}));
        CHECK(five && answer_keys(*five, 3, rules, false) == std::vector<std::string>{"s\r"});
        // Answered: history.
        CHECK(!detect_bytes("Add file to the chat? (Y)es/(N)o [Yes]: y\r\n> ", rules));
        // Without `letters` the same prompt is Yes / No.
        AskRules plain = rules;
        plain.yes_no.letters = false;
        auto two = detect_bytes("Add file to the chat? (Y)es/(N)o/(D)on't ask again [Yes]: ", plain);
        CHECK(two && two->labels == (std::vector<std::string>{"Yes", "No"}));
    }

    const std::string kDot = "\xE2\x97\x8F";    // ●
    const std::string kCircle = "\xE2\x97\x8B"; // ○

    std::string goose_menu(int selected)
    {
        std::vector<std::string> rows = {"  Tool approval request", "    {", "      \"tool_name\": \"shell\"", "    }", "",
                                         "\xE2\x97\x86  Goose would like to call the above tool, do you allow?"};
        const char *labels[] = {"Allow", "Always Allow", "Deny", "Cancel"};
        for (int i = 0; i < 4; ++i)
            rows.push_back(kSide + "  " + (i == selected ? kDot : kCircle) + " " + labels[i] +
                           (i == selected ? " (hint)" : ""));
        rows.push_back("\xE2\x94\x94");
        return crlf(rows);
    }

    TEST(detect_marked_menu)
    {
        const AskRules rules = profile_rules("goose");
        auto p = detect_bytes(goose_menu(0), rules);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "menu");
        CHECK(p->question == "\xE2\x97\x86  Goose would like to call the above tool, do you allow?");
        CHECK(p->labels == (std::vector<std::string>{"Allow (hint)", "Always Allow", "Deny", "Cancel"}));
        CHECK(p->cursor == 0);
        CHECK(std::find(p->detail.begin(), p->detail.end(), "\"tool_name\": \"shell\"") != p->detail.end());
        CHECK(answer_keys(*p, 3, rules, false) == (std::vector<std::string>{"\x1b[B", "\x1b[B", "\x1b[B", "\r"}));
        auto moved = detect_bytes(goose_menu(2), rules);
        CHECK(moved && moved->cursor == 2);
        CHECK(moved && answer_keys(*moved, 0, rules, false) == (std::vector<std::string>{"\x1b[A", "\x1b[A", "\r"}));
        // Answered (no marks left), or one mark only: not a menu.
        CHECK(!detect_bytes(crlf({"\xE2\x97\x87  Goose would like to call the above tool, do you allow?",
                                  kSide + "  Allow", kSide}),
                            rules));
        CHECK(!detect_bytes(crlf({"Pick one?", "  " + kDot + " Only"}), rules));
        // Numbered menus are not marked ones.
        CHECK(!detect_bytes(claude2_permission(), rules));
        // A menu quoted in a reply, goose's input row under it: the program
        // waits for a prompt, not an answer (input must not be blocked).
        for (const std::string input : {"> Enter to send", ">", "> next question"})
            CHECK(!detect_bytes(crlf({"Here is an example:", "Goose would like to call the above tool, do you allow?",
                                      kDot + " Allow", kCircle + " Deny", "", input}),
                                rules));
    }

    TEST(detect_qwen_menu)
    {
        const AskRules rules = profile_rules("qwen");
        auto p = detect_bytes(crlf({"   python3 -c \"print(6*7)\"", "", " Allow execution of: 'python3'?", "",
                                    " \xE2\x80\xBA 1. Yes, allow once",
                                    "   2. Always allow run 'python3 *' commands in this project",
                                    "   3. No, suggest changes (esc)", "", " \xE2\xA0\x8F Waiting for user confirmation..."}),
                              rules);
        CHECK(p && p->kind == "menu" && p->question == "Allow execution of: 'python3'?");
        CHECK(p && p->cursor == 0 && p->labels.size() == 3);
        CHECK(p && answer_keys(*p, 1, rules, false) == std::vector<std::string>{"2"});
        // A menu quoted in a reply, Qwen's input row under it (bare, or in
        // its box): the program waits for a prompt, not an answer.
        const std::string box = "\xE2\x94\x82"; // │
        for (const std::string input : {std::string("\xE2\x80\xBA "), std::string("> "),
                                        box + " >   Type your message or @path/to/file " + box})
            CHECK(!detect_bytes(crlf({"Here is an example:", "Allow execution of: 'python3'?",
                                      "\xE2\x80\xBA 1. Yes, allow once", "  2. No", "", input}),
                                rules));
    }

    // A dialog box drawn over the chat, as crush does (cols 18..69).
    std::string crush_row(const std::string &left, const std::string &inner, const std::string &edge = kSide)
    {
        auto width = [](const std::string &t)
        { return display_width(t); };
        std::string row = left + std::string(static_cast<std::size_t>(std::max(0, 18 - width(left))), ' ') + edge;
        row += inner + std::string(static_cast<std::size_t>(std::max(0, 50 - width(inner))), ' ') + edge;
        return row;
    }

    std::string crush_permission()
    {
        const std::string pink = "\x1b[48;2;255;96;255m", grey = "\x1b[48;2;58;57;67m", off = "\x1b[m";
        const std::string buttons = "      " + pink + "  Allow  " + off + "  " + grey + "  Allow for Session  " + off +
                                    "  " + grey + "  Deny  " + off;
        return crlf({
            "   5   def sub(a, " + std::string("\xE2\x95\xAD") + rep(kRule, 50) + "\xE2\x95\xAE",
            crush_row("   6       return", "  Permission Required \xE2\x95\xB1\xE2\x95\xB1\xE2\x95\xB1"),
            crush_row("   7", ""),
            crush_row("   8", " Tool bash"),
            crush_row("   9   def mul(a,", " Desc Run the tests"),
            crush_row("  10       return", ""),
            crush_row("", "   python3 -m pytest"),
            crush_row("", ""),
            crush_row("", buttons),
            crush_row("     Thought for", " \xE2\x86\x90/\xE2\x86\x92 choose \xE2\x80\xA2 enter confirm"),
            std::string(18, ' ') + "\xE2\x95\xB0" + rep(kRule, 50) + "\xE2\x95\xAF",
        });
    }

    TEST(detect_buttons_in_a_box_with_keys)
    {
        const AskRules rules = profile_rules("crush");
        auto p = detect_with_bg(crush_permission(), rules, 80, 20);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "buttons");
        CHECK(starts_with(p->question, "Permission Required"));
        // Only what is inside the box: not the chat it is drawn over.
        CHECK(p->detail == (std::vector<std::string>{"Tool bash", "Desc Run the tests", "python3 -m pytest"}));
        CHECK(p->labels == (std::vector<std::string>{"Allow", "Allow for Session", "Deny"}));
        CHECK(p->cursor == 0);
        CHECK(answer_keys(*p, 1, rules, false) == std::vector<std::string>{"s"});
        CHECK(answer_keys(*p, 2, rules, true) == std::vector<std::string>{"d"});
        // Without the screen's colours the selection is not told; the keys still answer.
        auto plain = detect_bytes(crush_permission(), rules, 80, 20);
        CHECK(plain && plain->cursor == -1 && answer_keys(*plain, 0, rules, false) == std::vector<std::string>{"a"});
    }

    std::string opencode_permission(int selected, bool reverse = false)
    {
        const std::string sel = reverse ? "\x1b[7m" : "\x1b[48;2;245;167;66m", grey = "\x1b[48;2;30;30;30m";
        const char *labels[] = {"Allow once", "Allow always", "Reject"};
        std::string row = "  \xE2\x94\x83  ";
        for (int i = 0; i < 3; ++i)
            row += std::string(i ? "   " : "") + (i == selected ? sel : grey) + labels[i] + "\x1b[0m" + grey;
        row += "        ctrl+f fullscreen  \xE2\x87\x86 select  enter confirm\x1b[0m";
        return crlf({"       \xE2\x96\xA3  Build \xC2\xB7 gpt-oss", "", "  \xE2\x94\x83  \xE2\x96\xB3 Permission required",
                     "  \xE2\x94\x83    # Shell command", "  \xE2\x94\x83", "  \xE2\x94\x83  $ python3 -c 'print(6*7)'",
                     "  \xE2\x94\x83", row});
    }

    TEST(detect_buttons_by_highlight)
    {
        const AskRules rules = profile_rules("opencode");
        auto p = detect_with_bg(opencode_permission(0), rules);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "buttons");
        CHECK(p->question == "\xE2\x96\xB3 Permission required");
        CHECK(p->detail == (std::vector<std::string>{"# Shell command", "$ python3 -c 'print(6*7)'"}));
        CHECK(p->cursor == 0);
        // No keys of their own: the arrows move the highlight (it wraps, so
        // never "far left first"), then Enter.
        CHECK(answer_keys(*p, 2, rules, false) == (std::vector<std::string>{"\x1b[C", "\x1b[C", "\r"}));
        auto moved = detect_with_bg(opencode_permission(1), rules);
        CHECK(moved && moved->cursor == 1 && moved->signature == p->signature);
        CHECK(moved && answer_keys(*moved, 0, rules, false) == (std::vector<std::string>{"\x1b[D", "\r"}));
        auto reversed = detect_with_bg(opencode_permission(2, true), rules);
        CHECK(reversed && reversed->cursor == 2);
        // Not told on the screen: no keys, so no answer is typed.
        auto blind = detect_bytes(opencode_permission(0), rules);
        CHECK(blind && blind->cursor == -1 && answer_keys(*blind, 0, rules, false).empty());
        // Two buttons: the one off the default background.
        AskRules two = rules;
        two.buttons.sets = {{"Yes", "No"}};
        two.buttons.question = "Sure\\?";
        auto yn = detect_with_bg(crlf({"Sure?", "  Yes   \x1b[44mNo\x1b[0m"}), two);
        CHECK(yn && yn->cursor == 1);
        auto both = detect_with_bg(crlf({"Sure?", "  \x1b[45mYes\x1b[0m   \x1b[44mNo\x1b[0m"}), two);
        CHECK(both && both->cursor == -1);
        // On a row the dialog paints (OpenCode's Always allow / Confirm,
        // Cancel): the one off the row's colour.
        const std::string panel = "\x1b[48;2;30;30;30m", orange = "\x1b[48;2;245;167;66m";
        auto confirm = [&](bool second)
        {
            return crlf({"  \xE2\x94\x83  \xE2\x96\xB3 Always allow", "  \xE2\x94\x83",
                         "  \xE2\x94\x83  This will allow edit until OpenCode is restarted.",
                         "  \xE2\x94\x83" + panel + "  " + (second ? panel : orange) + " Confirm " + panel + "  " +
                             (second ? orange : panel) + " Cancel " + panel +
                             "                    \xE2\x87\x86 select  enter confirm\x1b[0m"});
        };
        auto c0 = detect_with_bg(confirm(false), rules);
        CHECK(c0 && c0->question == "\xE2\x96\xB3 Always allow" && c0->cursor == 0 &&
              c0->labels == (std::vector<std::string>{"Confirm", "Cancel"}));
        CHECK(c0 && answer_keys(*c0, 1, rules, false) == (std::vector<std::string>{"\x1b[C", "\r"}));
        auto c1 = detect_with_bg(confirm(true), rules);
        CHECK(c1 && c1->cursor == 1 && c1->signature == c0->signature);
        // Labels must stand alone, with only spaces between them.
        CHECK(!detect_with_bg(crlf({"Sure?", "  Yes, and No"}), two));
        CHECK(!detect_with_bg(crlf({"Sure?", "  Yesterday   No"}), two));
        // No question row above: not a dialog.
        CHECK(!detect_with_bg(crlf({"Allow once   Allow always   Reject"}), rules));
    }

    TEST(detect_buttons_tall_box_beside_a_sidebar)
    {
        // OpenCode's edit permission in a wide terminal: a diff and the
        // sidebar's folder rows put the question further up its bar than
        // context_rows; the card shows the top of the dialog, sidebar left out.
        const AskRules rules = profile_rules("opencode");
        const std::string bar = "  \xE2\x94\x83";
        auto beside = [](std::string row, const std::string &side)
        {
            row += std::string(static_cast<std::size_t>(118 - display_width(row)), ' ');
            return row + side;
        };
        std::vector<std::string> rows{"     \xE2\x96\xA3  Build \xC2\xB7 gpt-oss", "", bar,
                                      bar + "  \xE2\x96\xB3 Permission required", bar + "    \xE2\x86\x92 Edit calc.py", bar};
        for (int i = 1; i <= 7; ++i)
            rows.push_back(bar + "  " + std::to_string(i) + " + line " + std::to_string(i));
        rows[rows.size() - 2] = beside(rows[rows.size() - 2], "/Users/someone/projects/");
        rows.back() = beside(rows.back(), "calc:main");
        rows.push_back(beside(bar, "LSP"));
        rows.push_back(beside(bar, "LSPs are disabled"));
        std::string buttons = bar + "   \x1b[48;2;245;167;66mAllow once\x1b[0m   \x1b[48;2;30;30;30mAllow always\x1b[0m"
                                    "   \x1b[48;2;30;30;30mReject\x1b[0m";
        rows.push_back(buttons + "          ctrl+f fullscreen  \xE2\x87\x86 select  enter confirm");
        rows.push_back(beside(bar, "\xE2\x80\xA2 OpenCode 1.19.3"));
        auto p = detect_with_bg(crlf(rows), rules, 160, 30);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->question == "\xE2\x96\xB3 Permission required");
        CHECK(p->detail == (std::vector<std::string>{"\xE2\x86\x92 Edit calc.py", "1 + line 1", "2 + line 2",
                                                     "3 + line 3", "4 + line 4", "5 + line 5", "6 + line 6",
                                                     "7 + line 7"}));
        CHECK(p->cursor == 0);
        // Without a box the question must stay within context_rows.
        std::vector<std::string> loose{"Permission required"};
        for (int i = 0; i < 9; ++i)
            loose.push_back("line " + std::to_string(i));
        loose.push_back("Allow once   Allow always   Reject");
        CHECK(!detect_with_bg(crlf(loose), rules));
    }

    TEST(detect_line_choices)
    {
        const AskRules rules = profile_rules("generic");
        CHECK(rules.parser_list && rules.parsers == std::vector<std::string>{"line"});
        // Inline, on the row the cursor waits on.
        auto inline_p = detect_bytes("Overwrite config.json? [1] yes [2] no [3] always: ", rules);
        CHECK(inline_p.has_value());
        if (inline_p)
        {
            CHECK(inline_p->kind == "line");
            CHECK(inline_p->question == "Overwrite config.json?");
            CHECK(inline_p->labels == (std::vector<std::string>{"yes", "no", "always"}));
            CHECK(answer_keys(*inline_p, 2, rules, true) == std::vector<std::string>{"3\r"});
            CHECK(answer_keys(*inline_p, 0, rules, false) == std::vector<std::string>{"1"});
        }
        auto selected = detect_bytes("Select [1] yes [2] no:", rules);
        CHECK(selected && selected->kind == "line" && selected->question == "Select");
        CHECK(selected && selected->labels == (std::vector<std::string>{"yes", "no"}));
        // A short list directly above a choice prompt.
        auto stacked = detect_bytes(crlf({"Which database?", "  1) PostgreSQL", "  2) SQLite", "Choice [1-2]:"}), rules);
        CHECK(stacked && stacked->kind == "line" && stacked->question == "Which database?");
        CHECK(stacked && stacked->labels == (std::vector<std::string>{"PostgreSQL", "SQLite"}));
        CHECK(stacked && answer_keys(*stacked, 1, rules, true) == std::vector<std::string>{"2\r"});
        // The shell's own prompt, a bare question, a sentence that mentions
        // numbers, and a list that has already scrolled away: not cards.
        CHECK(!detect_bytes(crlf({"1) PostgreSQL", "2) SQLite", "$ "}), rules));
        CHECK(!detect_bytes("Is this a question? ", rules));
        CHECK(!detect_bytes("see [1] and [2] in the log: ", rules));
        CHECK(!detect_bytes(crlf({"1. Install", "2. Test", "", "done."}), rules));
        // [y/N] still wins over the choice-list reader.
        auto yn = detect_bytes("Overwrite config.json? [y/N] ", rules);
        CHECK(yn && yn->kind == "yes_no");
    }

    // A shell's screen: what is typed after its prompt is a command, not a
    // question, and a list above "Choice [1-2]:" is asked by that row.
    TEST(detect_line_choices_on_a_shell_screen)
    {
        const AskRules rules = profile_rules("shell");
        // The ":" of user@host:path (or of a time) does not make a question,
        // nor does a choice word inside a quoted argument.
        CHECK(!detect_bytes("user@mac:~/src$ grep -n \"[1] fix [2] docs\" log", rules));
        CHECK(!detect_bytes("user@mac:~/src$ echo [1] fix [2] docs", rules));
        CHECK(!detect_bytes("user@mac:~/src$ git commit -m \"select [1] a [2] b\"", rules));
        CHECK(!detect_bytes("12:30 Downloading [1] base [2] extras", rules));
        // Still questions: a label ending in ":", a choice word the row's
        // "?" belongs to.
        auto mode = detect_bytes("Mode: [1] fast [2] safe ", rules);
        CHECK(mode && mode->question == "Mode:" && mode->labels == (std::vector<std::string>{"fast", "safe"}));
        auto which = detect_bytes("Which database [1] pg [2] sqlite? ", rules);
        CHECK(which && which->labels == (std::vector<std::string>{"pg", "sqlite"}));

        // No question above the list: the row waiting for the choice asks,
        // and the row above it (the command that asks) is its detail.
        auto stacked = detect_bytes(
            crlf({"user@mac:~/src$ ./setup.sh", "1) PostgreSQL", "2) SQLite", "Choice [1-2]: "}), rules);
        CHECK(stacked.has_value());
        if (stacked)
        {
            CHECK(stacked->question == "Choice [1-2]:");
            CHECK(stacked->detail == std::vector<std::string>{"user@mac:~/src$ ./setup.sh"});
            CHECK(stacked->labels == (std::vector<std::string>{"PostgreSQL", "SQLite"}));
        }
    }

    // The shell profiles' yes/no rows: with or without brackets and a "?",
    // in the forms the usual tools print.
    TEST(detect_yes_no_forms)
    {
        for (const char *name : {"shell", "generic", "cmd", "powershell"})
        {
            const AskRules rules = profile_rules(name);
            for (const char *row : {"Continue? [y/N] ", "Continue [Y/n]: ", "Proceed (Y/n)? ", "Continue y/n", "Retry? Y/N: ",
                                    "Proceed ([y]/n)? ", "Is this ok [y/d/N]: ", "overwrite b.txt? (y/n [n]) ",
                                    "Stage this hunk [y,n,q,a,d,e,?]? ", "Delete it [y|n] > ", "Ok to proceed? (y) "})
            {
                const auto p = detect_bytes(row, rules);
                CHECK(p && p->kind == "yes_no" && answer_keys(*p, 0, rules, true) == std::vector<std::string>{"y\r"});
                CHECK(p && answer_keys(*p, 1, rules, false) == std::vector<std::string>{"n"});
            }
            // Asked for the word, it gets the word: ssh refuses "y".
            for (const char *row : {"Are you sure you want to continue connecting (yes/no/[fingerprint])? ",
                                    "Really? yes/no: ", "Overwrite a.txt? (Yes/No/All): "})
            {
                const auto p = detect_bytes(row, rules);
                CHECK(p && p->kind == "yes_no" && answer_keys(*p, 0, rules, true) == std::vector<std::string>{"yes\r"});
                CHECK(p && answer_keys(*p, 1, rules, true) == std::vector<std::string>{"no\r"});
            }
            for (const char *row : {"Copying src/y/n", "Copying y/name", "Downloading... ", "Enter your name: ", "Done (3/5) ",
                                    "my/no"})
                CHECK(!detect_bytes(row, rules));
        }
        for (const char *row : {"rm: remove regular file 'a'? ", "remove a.txt? ", "cp: overwrite 'b'? "})
        {
            const auto p = detect_bytes(row, profile_rules("shell"));
            CHECK(p && p->kind == "yes_no");
        }
        CHECK(!detect_bytes("What should the new name be? ", profile_rules("shell")));
    }

    std::optional<DetectedPrompt> detect_hidden(const std::string &bytes, const AskRules &rules, HiddenInput hidden,
                                                int cols = 100)
    {
        Screen sc(cols, 30);
        sc.feed(bytes);
        return detect_prompt(sc.text_rows(), sc.shown_cursor_row(), rules, {}, nullptr, hidden, sc.wrapped_rows());
    }

    TEST(detect_hidden_input)
    {
        const AskRules rules = profile_rules("shell");
        auto question = [&](const std::string &bytes, HiddenInput hidden, int cols = 100)
        {
            const auto p = detect_hidden(bytes, rules, hidden, cols);
            return p && p->kind == "secret" ? p->question : std::string{};
        };
        // A line read with the echo off: whatever the row says.
        CHECK(question("Password:", HiddenInput::Line) == "Password:");
        CHECK(question("Mot de passe : ", HiddenInput::Line) == "Mot de passe :");
        CHECK(question("Say the word> ", HiddenInput::Line) == "Say the word>");
        CHECK(question("Please give your password:\r\n", HiddenInput::Line) == "Please give your password:");
        // Echo is off, and nothing asks: a program at work.
        CHECK(question("Building\r\n", HiddenInput::Line).empty());
        CHECK(question("", HiddenInput::Line).empty());
        // With the echo on, never.
        CHECK(!detect_hidden("Password: ", rules, HiddenInput::No));
        // Single keys without an echo: a shell's line editor, or a sudo that
        // shows a mark per key. Only a row that reads like one.
        CHECK(question("[sudo] password for stan: ***", HiddenInput::Keys) == "[sudo] password for stan:");
        CHECK(question("[sudo: authenticate] Mot de passe : ", HiddenInput::Keys) == "[sudo: authenticate] Mot de passe :");
        CHECK(question("stan@host's password: ", HiddenInput::Keys) == "stan@host's password:");
        CHECK(question("? Enter your password: [input is hidden]", HiddenInput::Keys) ==
              "? Enter your password: [input is hidden]");
        CHECK(question("user@host:~$ echo password:", HiddenInput::Keys).empty());
        CHECK(question("spinning: ", HiddenInput::Keys).empty());
        CHECK(question("Password:\r\n", HiddenInput::Keys).empty());

        // The command and the last refusal are its context; typing does not
        // make it another question.
        const auto again = detect_hidden("$ sudo true\r\nPassword:\r\nSorry, try again.\r\nPassword:", rules, HiddenInput::Line);
        CHECK(again && again->detail == (std::vector<std::string>{"$ sudo true", "Password:", "Sorry, try again."}));
        const auto typed = detect_hidden("[sudo] password for stan: ", rules, HiddenInput::Keys);
        const auto typing = detect_hidden("[sudo] password for stan: ****", rules, HiddenInput::Keys);
        CHECK(typed && typing && typed->signature == typing->signature);
        // Longer than the terminal is wide: the whole question.
        CHECK(question("Enter passphrase for key '/home/stan/.ssh/id_ed25519': ", HiddenInput::Line, 30) ==
              "Enter passphrase for key '/home/stan/.ssh/id_ed25519':");
        // A list above a password prompt is not its answers; a [y/N] read
        // with the echo off is still a yes or no.
        CHECK(question(crlf({"1) one", "2) two", "Enter password: "}), HiddenInput::Line) == "Enter password:");
        const auto yn = detect_hidden("Continue? [y/N] ", rules, HiddenInput::Line);
        CHECK(yn && yn->kind == "yes_no");
        // Off in the profile: nothing.
        AskRules off = rules;
        off.secret.enabled = false;
        CHECK(!detect_hidden("Password:", off, HiddenInput::Line));
        CHECK(unnamed_secret({"one", "two", ""}, 2).detail == (std::vector<std::string>{"one", "two"}));
    }

    TEST(detect_text_fields_from_a_profile)
    {
        std::string err;
        auto doc = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "asks":{"parsers":["line"],"text":{"patterns":["^(enter|type)\\b.*:$","\\[[^\\]]+\\]:$"]}}})");
        CHECK(doc.has_value());
        const auto profile = doc ? parse_profile(*doc, "test", &err) : std::nullopt;
        CHECK(profile.has_value());
        if (!profile)
            return;
        for (const char *row : {"Enter your name: ", "Region [us-east-1]: "})
        {
            const auto p = detect_bytes(row, profile->asks);
            CHECK(p && p->kind == "text" && p->question == trim(row) && p->labels.empty());
        }
        CHECK(!detect_bytes("Compiling: ", profile->asks));
        CHECK(!detect_bytes("Enter your name: ", profile_rules("shell"))); // only where a profile asks for it
        for (const char *bad : {R"({"text":{}})", R"({"text":{"patterns":["("]}})", R"({"secret":{"pattern":[]}})"})
        {
            auto d = json::Value::parse(std::string(R"({"schema":"y-run-profile/1","name":"x","version":"1","asks":)") + bad + "}");
            CHECK(d && !parse_profile(*d, "test", &err));
        }
    }

    TEST(secret_answers_preserve_spaces)
    {
        AskRegistry reg;
        Ask a;
        a.id = "yremote_PASS01";
        a.run = "r-TEST00";
        a.sessions = {"s1"};
        a.expires_mono = 60000;
        a.kind = "text";
        a.secret = true;
        reg.create(a);
        CHECK(!reg.claim(a.id, "s1", a.run, {}, "", 1).ok);
        const auto answer = reg.claim(a.id, "s1", a.run, {}, "   ", 1);
        CHECK(answer.ok && answer.ask->text == "   ");
    }

    TEST(secret_answers_are_never_shown)
    {
        Ask a;
        a.id = "yremote_ABCDEF";
        a.run = "r-TEST00";
        a.origin = "heuristic";
        a.kind = "text";
        a.secret = true;
        a.question = "Password:";
        CHECK(ask_card(a, "shell").get_bool("secret", false) && ask_card(a, "shell").get_string("kind") == "text");
        a.state = AskState::Applied;
        a.text = "hunter2";
        CHECK(render_ask_resolution(a, "shell").find("hunter2") == std::string::npos);
        CHECK(render_ask_resolution(a, "shell").find("Answered: \xE2\x80\xA2") != std::string::npos);
        CHECK(ask_card(a, "shell").dump().find("hunter2") == std::string::npos);
    }

    const std::string kBar = "  \xE2\x94\x83"; // ┃, as OpenCode draws a dialog

    std::string opencode_question(int cursor_on)
    {
        std::vector<std::string> rows = {
            "       \xE2\x96\xA3  Build \xC2\xB7 gpt-oss",
            "",
            kBar + "  Which database should we use?",
            kBar,
            kBar + "    1. PostgreSQL",
            kBar + "       Relational, server",
            kBar + "    2. SQLite",
            kBar + "       Embedded file",
            kBar + "    3. Type your own answer",
            kBar,
            kBar + "  \xE2\x87\x86 tab   \xE2\x86\x91\xE2\x86\x93 select   enter submit   esc dismiss",
        };
        // The cursor sits on the highlighted option. crlf leaves it on the
        // last row; move it when a caller names one (1-based, the option).
        std::string bytes = crlf(rows);
        if (cursor_on >= 1 && cursor_on <= 3)
        {
            const int row = cursor_on == 1 ? 4 : cursor_on == 2 ? 6
                                                                : 8;
            bytes += "\x1b[" + std::to_string(row + 1) + ";1H";
        }
        return bytes;
    }

    TEST(detect_opencode_question)
    {
        const AskRules rules = profile_rules("opencode");
        CHECK(rules.parsers == std::vector<std::string>{"opencode"});
        auto p = detect_bytes(opencode_question(1), rules, 100, 16);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "menu");
        CHECK(p->question == "Which database should we use?");
        CHECK(p->labels == (std::vector<std::string>{"PostgreSQL", "SQLite", "Type your own answer"}));
        CHECK(p->descriptions == (std::vector<std::string>{"Relational, server", "Embedded file", ""}));
        CHECK(p->text_option == 2);
        CHECK(!p->multi);
        CHECK(p->cursor == 0); // the terminal cursor is on the first option
        // A digit selects and submits. The text option is its number, then
        // the next message is typed into it.
        CHECK(answer_keys(*p, 0, rules, false) == std::vector<std::string>{"1"});
        CHECK(answer_keys(*p, 2, rules, false) == std::vector<std::string>{"3"});
        auto editing = detect_bytes(opencode_question(3), rules, 100, 16);
        CHECK(editing && editing->cursor == editing->text_option);
        // Switching tabs, OpenCode hides the cursor and leaves it where the
        // redraw stopped — often in the Type-your-own-answer rows. That is no
        // choice of the text option: the question still gets its card.
        for (const char *park : {"\x1b[9;1H", "\x1b[10;5H"})
        {
            auto hidden = detect_bytes(opencode_question(0) + "\x1b[?25l" + park, rules, 100, 16);
            CHECK(hidden && hidden->cursor == -1 && hidden->text_option == 2);
        }
        // A permission row is still the button card, not this dialog.
        auto perm = detect_with_bg(opencode_permission(0), rules);
        CHECK(perm && perm->kind == "buttons" && perm->labels.size() == 3);
        // No footer: a numbered list in the transcript is not a question.
        CHECK(!detect_bytes(crlf({"Which database should we use?", "  1. PostgreSQL", "  2. SQLite"}), rules));
    }

    TEST(detect_opencode_multi_select_and_review)
    {
        const AskRules rules = profile_rules("opencode");
        const std::string check = "[\xE2\x9C\x93] "; // ✓
        std::vector<std::string> rows = {
            kBar + "  Which checks should run? (select all that apply)",
            kBar,
            kBar + "    1. [ ] Lint",
            kBar + "    2. " + check + "Unit tests",
            kBar + "    3. [ ] Type your own answer",
            kBar,
            kBar + "  Checks    Confirm",
            kBar + "  enter toggle   esc dismiss",
        };
        auto p = detect_bytes(crlf(rows), rules, 80, 16);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->multi);
        CHECK(p->question == "Which checks should run? (select all that apply)");
        CHECK(p->labels == (std::vector<std::string>{"Lint", "Unit tests"}));
        CHECK(p->checked == (std::vector<bool>{false, true}));
        // Digits toggle whichever boxes differ, then Right and Enter confirm.
        CHECK(answer_keys_multi(*p, {0}, rules) == (std::vector<std::string>{"1", "2", "\x1b[C", "\r"}));
        CHECK(answer_keys_multi(*p, {1}, rules) == (std::vector<std::string>{"\x1b[C", "\r"}));
        // Two question tabs before Confirm: Right moves on to the next one,
        // which gets its own card. The tab labels name the form.
        rows[6] = kBar + "  Checks    Style    Confirm";
        auto two = detect_bytes(crlf(rows), rules, 80, 16);
        CHECK(two && two->multi && two->form == "Checks\x1e"
                                                "Style\x1e"
                                                "Confirm");
        CHECK(two && answer_keys_multi(*two, {0}, rules) == (std::vector<std::string>{"1", "2", "\x1b[C"}));

        // A live screen (OpenCode 1.19.3, 2026-10-28): four tabs above the
        // question, a description under each option.
        std::vector<std::string> fruits = {
            kBar + "  Permission Required    Select a Color    Choose Fruits    Confirm",
            kBar,
            kBar + "  Select the fruits you like (multiple allowed): (select all that apply)",
            kBar,
        };
        int n = 1;
        for (const char *fruit : {"Apple", "Banana", "Cherry", "Date"})
        {
            fruits.push_back(kBar + "  " + std::to_string(n++) + ". [ ] " + fruit);
            fruits.push_back(kBar + "     " + fruit + " fruit");
        }
        fruits.push_back(kBar + "  5. [ ] Type your own answer");
        fruits.push_back(kBar);
        fruits.push_back(kBar + "  \xE2\x87\x86 tab   \xE2\x86\x91\xE2\x86\x93 select   enter toggle   esc dismiss");
        auto many = detect_bytes(crlf(fruits), rules, 100, 24);
        CHECK(many.has_value());
        if (many)
        {
            CHECK(many->multi && many->question == "Select the fruits you like (multiple allowed): (select all that apply)");
            CHECK(many->labels == (std::vector<std::string>{"Apple", "Banana", "Cherry", "Date"}));
            CHECK(many->descriptions ==
                  (std::vector<std::string>{"Apple fruit", "Banana fruit", "Cherry fruit", "Date fruit"}));
            CHECK(answer_keys_multi(*many, {0, 2}, rules) == (std::vector<std::string>{"1", "3", "\x1b[C"}));
            CHECK(many->form == "Permission Required\x1e"
                                "Select a Color\x1e"
                                "Choose Fruits\x1e"
                                "Confirm");
        }

        auto review = detect_bytes(crlf({kBar + "  Review", kBar + "  Database: PostgreSQL", kBar + "  Style: (not answered)",
                                         kBar, kBar + "  enter submit   esc dismiss"}),
                                   rules, 80, 12);
        CHECK(review && review->kind == "buttons" && review->question == "Submit these answers?");
        CHECK(review && review->labels == (std::vector<std::string>{"Submit", "Dismiss"}));
        CHECK(review && review->detail == (std::vector<std::string>{"Database: PostgreSQL", "Style: (not answered)"}));
        CHECK(review && answer_keys(*review, 0, rules, false) == std::vector<std::string>{"\r"});
        CHECK(review && answer_keys(*review, 1, rules, false) == std::vector<std::string>{"\x1b"});
    }

    // Crush 0.98.1's question form in a 140x40 terminal, rows as recorded
    // from a live session: the sidebar from column 109 on wide screens, the
    // tab row (the active tab's bottom edge open), the " ? " badge in the
    // accent colour, the tab's body, and the help row. `sidebar` puts text
    // there on the given rows (counted from the first row of `form`).
    const std::string kCrushBadge = "\x1b[48;2;107;80;255m ? \x1b[0m";

    std::string crush_screen(const std::vector<std::string> &form, int cursor_row = -1, int cursor_col = 1)
    {
        std::string out;
        const int top = 40 - static_cast<int>(form.size());
        for (int r = 0; r < top; ++r)
            out += (r == 2 ? "  Thought for 18s" : "") + std::string("\x1b[109G") +
                   (r == 1 ? "Untitled Session" : r == 3 ? "Modified Files"
                                                         : "") +
                   "\r\n";
        for (std::size_t i = 0; i < form.size(); ++i)
        {
            out += form[i];
            if (i % 2 == 1 && i + 1 < form.size())
                out += "\x1b[109G\xE2\x97\x8F skill-" + std::to_string(i); // ● skill-N
            if (i + 1 < form.size())
                out += "\r\n";
        }
        if (cursor_row >= 0)
            out += "\x1b[" + std::to_string(top + cursor_row + 1) + ";" + std::to_string(cursor_col + 1) + "H";
        return out;
    }

    // Tab 0..4 active of Fruit / Colors / Confirm / Comments / Confirm.
    std::vector<std::string> crush_tabs(int active)
    {
        const std::vector<std::string> labels = {"Fruit", "Colors", "Confirm", "Comments", "Confirm"};
        std::string top = " ", mid = " ", bottom = " ";
        for (std::size_t i = 0; i < labels.size(); ++i)
        {
            const int w = static_cast<int>(labels[i].size()) + 2;
            top += "\xE2\x95\xAD" + rep(kRule, w) + "\xE2\x95\xAE";
            mid += "\xE2\x94\x82 " + labels[i] + " \xE2\x94\x82";
            const bool on = static_cast<int>(i) == active;
            bottom += (on ? (i == 0 ? "\xE2\x94\x98" : "\xE2\x94\x98") : "\xE2\x94\xB4") +
                      (on ? std::string(static_cast<std::size_t>(w), ' ') : rep(kRule, w)) +
                      (on ? "\xE2\x94\x94" : "\xE2\x94\xB4");
        }
        bottom += rep(kRule, 50);
        return {top, mid, bottom, ""};
    }

    std::vector<std::string> crush_single(int highlighted)
    {
        auto bar = [&](int i)
        { return std::string(i == highlighted ? " \xE2\x94\x83 " : "   "); };
        auto rows = crush_tabs(0);
        for (const std::string &r : {" " + kCrushBadge + " Select your favorite fruit:", std::string(),
                                     std::string(" Choose one fruit."), std::string(), bar(0) + "Apple", std::string(),
                                     bar(1) + "Banana", std::string(), bar(2) + "Cherry", bar(2) + "Red and small",
                                     std::string(), bar(3) + "> Something else?", std::string(), std::string(),
                                     std::string(" [ prev tab \xE2\x80\xA2 ] next tab \xE2\x80\xA2 enter select \xE2\x80\xA2 "
                                                 "1-3 quick select \xE2\x80\xA2 esc exit")})
            rows.push_back(r);
        return rows;
    }

    // Qwen Code 0.26.4's AskUserQuestion form, rows as recorded (140x40,
    // 2026-10-29): tabs, the question, options with a description under each,
    // Type something..., the footer; a spinner below.
    std::vector<std::string> qwen_form(const std::string &tabs, const std::string &question,
                                       const std::vector<std::string> &options, int desc_indent,
                                       const std::string &footer)
    {
        std::vector<std::string> rows = {"  \xE2\x88\xB4 Thought for 16s (click or ctrl+o to expand)",
                                         "  ? AskUserQuestion Ask user 3 questions \xE2\x86\x90", "",
                                         "   " + tabs, "", "   " + question, ""};
        for (const auto &o : options)
        {
            rows.push_back("   " + o);
            if (desc_indent > 0 && o.find("Type something") == std::string::npos)
                rows.push_back(std::string(static_cast<std::size_t>(desc_indent), ' ') + o.substr(o.find(". ") + 2));
        }
        rows.insert(rows.end(), {"", "", "   " + footer, "", "", "  \xE2\xA0\x8F Waiting for user confirmation..."});
        return rows;
    }

    TEST(detect_qwen_question_form)
    {
        const AskRules rules = profile_rules("qwen");
        CHECK(rules.parsers == (std::vector<std::string>{"qwen", "menu"}));
        const std::string sel = "\xE2\x9D\xAF ";                                   // ❯
        const std::string tab = "\xE2\x96\xB8 ";                                   // ▸
        const std::string done = " \xE2\x9C\x93";                                  // ✓
        const std::string nav = "\xE2\x86\x91/\xE2\x86\x93: Navigate | ";          // ↑/↓: Navigate |
        const std::string tabs_hint = "\xE2\x86\x90/\xE2\x86\x92: Switch tabs | "; // ←/→: Switch tabs |
        const std::string form = "Color\x1eSize\x1ePet\x1eSubmit";

        // A single choice: its number answers it (and moves to the next tab).
        // The question "Color" has no "?": the menu reader alone saw nothing.
        auto color = detect_bytes(crlf(qwen_form(tab + "Color   Size   Pet  Submit", "Color",
                                                 {sel + "1. Red", "  2. Green", "  3. Blue", "  4. Type something..."},
                                                 8, nav + tabs_hint + "Enter: Select | Esc: Cancel")),
                                  rules, 140, 40);
        CHECK(color.has_value());
        if (color)
        {
            CHECK(color->kind == "menu" && !color->multi && color->question == "Color");
            CHECK(color->labels == (std::vector<std::string>{"Red", "Green", "Blue", "Type something..."}));
            CHECK(color->cursor == 0 && color->text_option == 3);
            CHECK(color->form == form && color->active_tab == 0);
            CHECK(answer_keys(*color, 1, rules, false) == std::vector<std::string>{"2"});
            CHECK(answer_keys(*color, 3, rules, false) == std::vector<std::string>{"4"});
        }
        CHECK(!parse_menu(ScreenScan{qwen_form(tab + "Color   Size   Pet  Submit", "Color", {sel + "1. Red", "  2. Green"},
                                               0, nav + "Enter: Select | Esc: Cancel"),
                                     -1,
                                     {}},
                          rules));

        // A multi-select: the number moves there, Space toggles, Enter confirms.
        // The description under "❯ [✓] 3. Large" starts left of that row's
        // byte offset: indents are columns.
        const std::string off = "[ ] ", on = "[\xE2\x9C\x93] ";
        auto size = detect_bytes(crlf(qwen_form("  Color" + done + " " + tab + "Size" + done + "   Pet  Submit", "Size",
                                                {"  " + on + "1. Small", "  " + off + "2. Medium", sel + on + "3. Large",
                                                 "  " + off + "4. Type something..."},
                                                11, nav + tabs_hint + "Space: Toggle | Enter: Confirm | Esc: Cancel")),
                                 rules, 140, 40);
        CHECK(size.has_value());
        if (size)
        {
            CHECK(size->multi && size->question == "Size" && size->form == form && size->active_tab == 1);
            CHECK(size->labels == (std::vector<std::string>{"Small", "Medium", "Large"}));
            CHECK(size->checked == (std::vector<bool>{true, false, true}));
            CHECK(size->cursor == 2 && size->text_option == 3);
            CHECK(answer_keys_multi(*size, {1}, rules) ==
                  (std::vector<std::string>{"1", " ", "2", " ", "3", " ", "\r"}));
            CHECK(answer_keys_multi(*size, {0, 2}, rules) == std::vector<std::string>{"\r"});
        }

        // Type something, selected: its field ("> " prompt) takes the
        // phone's next message — no card for it.
        const std::string pet_tabs = "  Color" + done + "   Size" + done + " " + tab + "Pet  Submit";
        for (const std::string field : {"> Type something...", "> Parrot"})
        {
            auto pet = detect_bytes(crlf(qwen_form(pet_tabs, "Pet", {"  1. Cat", "  2. Dog", sel + "3. " + field}, 0,
                                                   nav + tabs_hint + "Enter: Select | Esc: Cancel")),
                                    rules, 140, 40);
            CHECK(pet && pet->cursor == 2 && pet->text_option == 2 && pet->form == form && pet->active_tab == 2);
            CHECK(pet && pet->labels.back() == field.substr(2));
        }

        // The Submit tab: the answers, then Submit / Cancel, where the number
        // only moves the selection and Enter picks.
        std::vector<std::string> submit = {"  ? AskUserQuestion Ask user 3 questions \xE2\x86\x90", "",
                                           "     Color" + done + "   Size" + done + "   Pet" + done + " " + tab + "Submit", "",
                                           "   Your answers:", "     Color: Green", "     Size: Small, Large",
                                           "     Pet: Parrot", "", "", "   Ready to submit your answers?", "",
                                           "   " + sel + "1. Submit answers", "     2. Cancel", "",
                                           "   " + nav + tabs_hint + "Enter: Select"};
        auto ready = detect_bytes(crlf(submit), rules, 140, 40);
        CHECK(ready.has_value());
        if (ready)
        {
            CHECK(ready->question == "Ready to submit your answers?" && ready->form == form);
            CHECK(ready->detail == (std::vector<std::string>{"Color: Green", "Size: Small, Large", "Pet: Parrot"}));
            CHECK(ready->labels == (std::vector<std::string>{"Submit answers", "Cancel"}));
            CHECK(answer_keys(*ready, 0, rules, false) == (std::vector<std::string>{"1", "\r"}));
            CHECK(answer_keys(*ready, 1, rules, false) == (std::vector<std::string>{"2", "\r"}));
        }

        // A lone question: its header above it, no tabs, no Submit tab.
        std::vector<std::string> lone = {"  ? AskUserQuestion Ask user 1 question \xE2\x86\x90", "", "   Database", "",
                                         "   Which database should we use?", "", "   " + sel + "1. PostgreSQL",
                                         "        Relational, server", "     2. SQLite", "        Embedded file",
                                         "     3. Type something...", "", "", "   " + nav + "Enter: Select | Esc: Cancel"};
        auto one = detect_bytes(crlf(lone), rules, 100, 30);
        CHECK(one.has_value());
        if (one)
        {
            CHECK(one->question == "Which database should we use?" && one->form.empty() && one->active_tab == -1);
            CHECK(one->detail == std::vector<std::string>{"Database"});
            CHECK(one->labels == (std::vector<std::string>{"PostgreSQL", "SQLite", "Type something..."}));
            CHECK(one->descriptions == (std::vector<std::string>{"Relational, server", "Embedded file", ""}));
        }
        // A description of three rows: still the same question (two rows was
        // the most before; a third lost the card).
        auto longer = lone;
        longer[7] = "        Relational, server, the one";
        longer.insert(longer.begin() + 8, {"        production runs, with", "        replicas."});
        auto three = detect_bytes(crlf(longer), rules, 100, 30);
        CHECK(three && three->labels == (std::vector<std::string>{"PostgreSQL", "SQLite", "Type something..."}));
        CHECK(three && three->descriptions.size() == 3 &&
              three->descriptions[0] == "Relational, server, the one production runs, with replicas.");

        // Its permission menu is still the menu reader's.
        auto perm = detect_bytes(crlf({"Allow execution of: 'ls'?", "", "\xE2\x80\xBA 1. Yes, allow once",
                                       "  2. Yes, allow always", "  3. No"}),
                                 rules, 80, 12);
        CHECK(perm && perm->question == "Allow execution of: 'ls'?" && perm->labels.size() == 3 && perm->form.empty());
    }

    // A transcript taller than the window: Qwen Code 0.25.2 at 120x24
    // (recorded 2026-12-17) draws a scrollbar down the last column, thumb "█"
    // on the track "│", and hides it 1.5 s later. The same prompt, with it and
    // without: one card.
    TEST(qwen_scrollbar_is_not_part_of_the_prompt)
    {
        const AskRules rules = profile_rules("qwen");
        const std::string sel = "\xE2\x9D\xAF ", mark = "\xE2\x96\xB8 ", done = " \xE2\x9C\x93";
        const std::string nav = "   \xE2\x86\x91/\xE2\x86\x93: Navigate | \xE2\x86\x90/\xE2\x86\x92: Switch tabs | Enter: Select";
        const std::vector<std::string> above = {"  Tips: You can resume a previous conversation.", "", "  > ask me",
                                                "  ? AskUserQuestion Ask user 2 questions \xE2\x86\x90", ""};
        // The footer below the transcript has no scrollbar beside it.
        const std::vector<std::string> below = {"", "  \xE2\xA0\x8F Waiting for user confirmation..."};
        const std::vector<std::vector<std::string>> prompts = {
            {"   " + mark + "Color   Size  Submit", "", "   Which color?", "", "   " + sel + "1. Red", "        Red one",
             "     2. Green", "        Green one", "     3. Type something...", "", "", nav + " | Esc: Cancel", ""},
            {"     Color" + done + "   Size" + done + " " + mark + "Submit", "", "   Your answers:", "     Color: Green",
             "     Size: Small", "", "", "   Ready to submit your answers?", "", "   " + sel + "1. Submit answers",
             "     2. Cancel", "", nav, ""},
            {"  Allow execution of: 'cp'?", "", "  \xE2\x80\xBA 1. Yes, allow once", "    2. Always allow",
             "    3. No, suggest changes (esc)", ""}};
        for (const auto &prompt : prompts)
        {
            auto screen = [&](std::size_t thumb, bool bar)
            {
                std::vector<std::string> rows = above;
                rows.insert(rows.end(), prompt.begin(), prompt.end());
                for (std::size_t r = 0; bar && r < rows.size(); ++r)
                {
                    rows[r].append(static_cast<std::size_t>(119 - display_width(rows[r])), ' ');
                    rows[r] += r < thumb ? "\xE2\x94\x82" : "\xE2\x96\x88";
                }
                rows.insert(rows.end(), below.begin(), below.end());
                return detect_with_bg(crlf(rows), rules, 120, 24);
            };
            const auto plain = screen(0, false);
            CHECK(plain.has_value());
            // The thumb beside every row, or the track beside the rows above
            // the prompt, or beside its first rows too.
            for (const std::size_t thumb : {0, 5, 9})
            {
                const auto barred = screen(thumb, true);
                CHECK(barred && plain && barred->signature == plain->signature && barred->labels == plain->labels &&
                      barred->text_option == plain->text_option && barred->cursor == plain->cursor);
                for (std::size_t i = 0; barred && plain && i < plain->labels.size(); ++i)
                    CHECK(answer_keys(*barred, i, rules, false) == answer_keys(*plain, i, rules, false));
            }
        }
        // Blocks in the text itself stay: not a run down the last column.
        auto art = detect_with_bg(crlf({"  Allow execution of: 'echo \xE2\x96\x88'?", "", "  \xE2\x80\xBA 1. Yes \xE2\x96\x88",
                                        "    2. No \xE2\x96\x88"}),
                                  rules, 120, 24);
        CHECK(art && art->question == "Allow execution of: 'echo \xE2\x96\x88'?" &&
              art->labels == (std::vector<std::string>{"Yes \xE2\x96\x88", "No \xE2\x96\x88"}));
    }

    // Qwen Code 0.30.5 at 120x40 (recorded 2026-12-17): the status stays on the
    // window's last row, so a short transcript leaves blank rows above it.
    TEST(qwen_permission_far_above_the_status_row)
    {
        const AskRules rules = profile_rules("qwen");
        auto screen = [&](const std::string &last)
        {
            std::vector<std::string> rows = {"  > go", "  ? Shell cp a b \xE2\x86\x90", "", "     cp a b", "",
                                             "   Allow execution of: 'cp'?", "", "   \xE2\x80\xBA 1. Yes, allow once",
                                             "     2. Always allow", "     3. No, suggest changes (esc)"};
            rows.resize(39);
            rows.push_back(last);
            return detect_with_bg(crlf(rows), rules, 120, 40);
        };
        auto p = screen("  \xE2\xA0\x8F Waiting for user confirmation...");
        CHECK(p && p->question == "Allow execution of: 'cp'?" && p->labels.size() == 3 && p->cursor == 0);
        // Anything else down there: the menu is history.
        CHECK(!screen("  Done."));
        CHECK(!screen("> "));
    }

    TEST(qwen_text_field_belongs_to_its_tab_even_with_repeated_headers)
    {
        const AskRules rules = profile_rules("qwen");
        auto field = [&](const std::string &tabs)
        {
            return detect_bytes(crlf(qwen_form(tabs, "Which address?",
                                               {"  1. Home", "  2. Office", "\xE2\x9D\xAF 3. > Type something..."}, 0,
                                               "\xE2\x86\x91/\xE2\x86\x93: Navigate | Enter: Select | Esc: Cancel")),
                                rules, 140, 40);
        };
        const std::string tab = "\xE2\x96\xB8 ";
        auto first = field(tab + "Address   Address  Submit");
        auto second = field("  Address  " + tab + "Address  Submit");
        CHECK(first && second);
        if (!first || !second)
            return;
        CHECK(first->form == second->form && first->detail == second->detail);
        CHECK(first->active_tab == 0 && second->active_tab == 1);
        CHECK(first->signature != second->signature);
        // A typed label may inherit the field from a previous frame of
        // this tab, never from a different tab of the same form.
        second->text_option = -1;
        second->labels.back() = "typed";
        keep_text_option(*second, first);
        CHECK(second->text_option == -1);
    }

    TEST(detect_crush_single_choice)
    {
        const AskRules rules = profile_rules("crush");
        CHECK(rules.parsers == std::vector<std::string>{"crush"});
        auto p = detect_with_bg(crush_screen(crush_single(0)), rules, 140, 40);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "menu" && !p->multi);
        CHECK(p->question == "Select your favorite fruit:");
        CHECK(p->active_tab == 0);
        CHECK(p->detail == (std::vector<std::string>{"Question 1 of 4", "Choose one fruit."}));
        CHECK(p->descriptions == (std::vector<std::string>{"", "", "Red and small", ""}));
        CHECK(p->labels == (std::vector<std::string>{"Apple", "Banana", "Cherry",
                                                     "Something else?"}));
        CHECK(p->cursor == 0 && p->text_option == 3);
        // A digit only moves the highlight; Enter answers.
        CHECK(answer_keys(*p, 1, rules, false) == std::vector<std::string>{"2\r"});
        // Up from the first option wraps to the field, which takes the next message.
        CHECK(answer_keys(*p, 3, rules, false) == std::vector<std::string>{"1\x1b[A"});

        // The highlight on another option: same prompt.
        auto moved = detect_with_bg(crush_screen(crush_single(2)), rules, 140, 40);
        CHECK(moved && moved->cursor == 2 && moved->signature == p->signature);

        // The field focused (the terminal cursor in it): the text option is
        // selected, and an option's digit first leaves the field (Down).
        auto typing = detect_with_bg(crush_screen(crush_single(3), 15, 5), rules, 140, 40);
        CHECK(typing && typing->cursor == 3 && typing->text_option == 3);
        CHECK(typing && answer_keys(*typing, 1, rules, false) == std::vector<std::string>{"\x1b[B"
                                                                                          "2\r"});

        // One question: no tabs (and no Confirm tab), the same card.
        auto lone = crush_single(0);
        lone.erase(lone.begin(), lone.begin() + 4);
        auto single = detect_with_bg(crush_screen(lone), rules, 140, 40);
        CHECK(single && single->active_tab == -1 && single->detail == std::vector<std::string>{"Choose one fruit."});
        CHECK(single && single->labels.size() == 4 && answer_keys(*single, 0, rules, false) == std::vector<std::string>{"1\r"});

        // Its badge greyed out: the form is not focused, keys would go to the chat.
        auto rows = crush_single(0);
        rows[4] = " \x1b[48;2;96;95;107m ? \x1b[0m Select your favorite fruit:";
        CHECK(!detect_with_bg(crush_screen(rows), rules, 140, 40));
    }

    TEST(detect_crush_multi_choice)
    {
        const AskRules rules = profile_rules("crush");
        auto rows = crush_tabs(1);
        for (const std::string &r :
             {" " + kCrushBadge + " Select applicable colors:", std::string(), std::string(" Pick any."), std::string(),
              std::string("   \xE2\x97\x89 Red"), std::string(), std::string("   \xE2\x97\x8B Green"), std::string(),
              std::string(" \xE2\x94\x83 \xE2\x97\x89 Blue"), std::string(), std::string("   > Something else?"),
              std::string(), std::string(" [ prev tab \xE2\x80\xA2 ] next tab \xE2\x80\xA2 space toggle \xE2\x80\xA2 enter done")})
            rows.push_back(r);
        auto p = detect_with_bg(crush_screen(rows), rules, 140, 40);
        CHECK(p.has_value());
        if (!p)
            return;
        CHECK(p->kind == "menu" && p->multi && p->digit_toggle);
        CHECK(p->question == "Select applicable colors:");
        CHECK(p->active_tab == 1);
        CHECK(p->detail.front() == "Question 2 of 4");
        CHECK(p->labels == (std::vector<std::string>{"Red", "Green", "Blue"}));
        CHECK(p->checked == (std::vector<bool>{true, false, true}));
        CHECK(p->cursor == 2);
        // Each digit toggles its option, then Enter.
        CHECK(answer_keys_multi(*p, {1}, rules) == (std::vector<std::string>{"1", "2", "3", "\r"}));
        CHECK(answer_keys_multi(*p, {0, 2}, rules) == std::vector<std::string>{"\r"});
    }

    TEST(detect_crush_yes_no_confirm_and_free_text)
    {
        const AskRules rules = profile_rules("crush");
        const std::string grey = "\x1b[48;2;58;57;67m", pink = "\x1b[48;2;255;96;255m", off = "\x1b[0m";
        auto yes_no = [&](bool no_highlighted)
        {
            auto rows = crush_tabs(2);
            for (const std::string &r :
                 {" " + kCrushBadge + " Confirm operation?", std::string(), std::string(" Proceed?"), std::string(),
                  " " + (no_highlighted ? grey : pink) + "   Yes   " + off + " " + (no_highlighted ? pink : grey) +
                      "   No   " + off,
                  std::string(), std::string(" [ prev tab \xE2\x80\xA2 ] next tab \xE2\x80\xA2 enter confirm")})
                rows.push_back(r);
            return crush_screen(rows);
        };
        auto p = detect_with_bg(yes_no(true), rules, 140, 40);
        CHECK(p.has_value());
        if (p)
        {
            CHECK(p->kind == "buttons" && p->question == "Confirm operation?");
            CHECK(p->detail == (std::vector<std::string>{"Question 3 of 4", "Proceed?"}));
            CHECK(p->labels == (std::vector<std::string>{"Yes", "No"}));
            // The form keeps the highlighted button (not y / n): Right moves it.
            CHECK(p->cursor == 1);
            CHECK(answer_keys(*p, 0, rules, false) == std::vector<std::string>{"\x1b[C\r"});
            CHECK(answer_keys(*p, 1, rules, false) == std::vector<std::string>{"\r"});
        }
        auto yes = detect_with_bg(yes_no(false), rules, 140, 40);
        CHECK(yes && yes->cursor == 0 && answer_keys(*yes, 0, rules, false) == std::vector<std::string>{"\r"});
        // Without the colours, which button Enter takes is unknown: no card.
        CHECK(!detect_bytes(yes_no(true), rules, 140, 40));

        // The Confirm tab: the summary on the card, y / n then Enter.
        auto rows = crush_tabs(4);
        for (const std::string &r :
             {" " + kCrushBadge + " Ready to submit?", std::string(), std::string(" Review your answers above and confirm."),
              std::string(), std::string(" \xE2\x80\xA2 Fruit: Banana"), std::string(" \xE2\x80\xA2 Colors: Red, Blue"),
              std::string(), " " + pink + "   Yup!   " + off + " " + grey + "   Not yet   " + off, std::string(),
              std::string(" \xE2\x86\x91 scroll \xE2\x80\xA2 y yes \xE2\x80\xA2 n no \xE2\x80\xA2 enter confirm")})
            rows.push_back(r);
        auto confirm = detect_with_bg(crush_screen(rows), rules, 140, 40);
        CHECK(confirm.has_value());
        if (confirm)
        {
            CHECK(confirm->kind == "buttons" && confirm->question == "Ready to submit?");
            CHECK(confirm->detail == (std::vector<std::string>{"Review your answers above and confirm.",
                                                               "\xE2\x80\xA2 Fruit: Banana",
                                                               "\xE2\x80\xA2 Colors: Red, Blue"}));
            CHECK(confirm->labels == (std::vector<std::string>{"Yup!", "Not yet"}));
            CHECK(answer_keys(*confirm, 0, rules, false) == std::vector<std::string>{"y\r"});
            CHECK(answer_keys(*confirm, 1, rules, false) == std::vector<std::string>{"n\r"});
        }

        // Free text: a text card; the answer is typed into the field.
        rows = crush_tabs(3);
        for (const std::string &r :
             {" " + kCrushBadge + " Any additional comments?", std::string(), std::string(" Free text."), std::string(),
              std::string(" \xE2\x94\x83 Type your answer..."), std::string(" \xE2\x94\x83"), std::string(" \xE2\x94\x83"),
              std::string(), std::string(" [ prev tab \xE2\x80\xA2 ] next tab \xE2\x80\xA2 enter submit")})
            rows.push_back(r);
        auto text = detect_with_bg(crush_screen(rows, 8, 3), rules, 140, 40);
        CHECK(text.has_value());
        if (text)
        {
            CHECK(text->kind == "text" && text->labels.empty());
            CHECK(text->question == "Any additional comments?");
            CHECK(text->detail == (std::vector<std::string>{"Question 4 of 4", "Free text."}));
        }
        // What is typed there does not change the prompt.
        rows[8] = " \xE2\x94\x83 fine by me";
        auto typed = detect_with_bg(crush_screen(rows, 8, 14), rules, 140, 40);
        CHECK(typed && text && typed->signature == text->signature);

        // The permission dialog is still the buttons reader.
        auto perm = detect_with_bg(crush_permission(), rules, 80, 20);
        CHECK(perm && perm->kind == "buttons" && perm->labels.size() == 3);
    }

    TEST(parsers_are_named_and_unknown_names_fail)
    {
        const auto names = prompt_parser_names();
        for (const char *need : {"line", "yes_no", "menu", "claude", "codex", "copilot", "agy", "buttons", "opencode", "crush"})
            CHECK(std::find(names.begin(), names.end(), need) != names.end());
        // A profile that does not name parsers still uses menu, then buttons,
        // then yes/no. Claude's permission dialog is that menu.
        AskRules legacy = claude_rules();
        legacy.parser_list = false;
        legacy.parsers.clear();
        auto old = detect_bytes(claude2_permission(), legacy);
        CHECK(old && old->kind == "menu" && old->labels.size() == 3);
        std::string err;
        auto bad = json::Value::parse(R"({"schema":"y-run-profile/1","name":"t","version":"1","asks":{"parsers":["no-such"]}})");
        CHECK(bad && !parse_profile(*bad, "test", &err));
        CHECK(err.find("unknown parser") != std::string::npos);
        CHECK(load_profile("claude", &err)->asks.parsers == std::vector<std::string>{"claude"});
        CHECK(load_profile("crush", &err)->asks.parsers == std::vector<std::string>{"crush"});
    }

    // ------------------------------------------------------------ typed fields

    TEST(fields_specs)
    {
        std::string err;
        auto v = field_from_spec("replicas:integer=3", &err);
        CHECK(v && v->get_string("type") == "integer" && !v->get_bool("required", true));
        auto f = parse_field(*v, &err);
        CHECK(f && f->default_value && f->default_value->as_int() == 3);
        auto e = field_from_spec("env:staging|prod", &err);
        CHECK(e && e->get_string("type") == "enum");
        CHECK(!field_from_spec("env:sometimes", &err)); // unknown type
        CHECK(!field_from_spec("bad key", &err));       // key characters
        CHECK(!field_from_spec("n:integer=abc", &err)); // the default must fit
        CHECK(!field_from_spec("one:a|", &err));        // an enum needs two choices
        CHECK(!field_from_spec("notes?", &err)->get_bool("required", true));
        CHECK(field_from_spec("version", &err)->get_bool("required", false));
        auto ranged = json::Value::parse(R"({"key":"n","type":"int","min":1,"max":10,"default":3})");
        CHECK(describe_field(*parse_field(*ranged, &err)) == "a whole number 1\xE2\x80\x93"
                                                             "10, default 3");
        auto inverted = json::Value::parse(R"({"key":"n","type":"number","min":5,"max":1})");
        CHECK(!parse_field(*inverted, &err));
    }

    Ask field_ask(AskRegistry &reg, const std::string &kind)
    {
        Ask a;
        a.id = "yremote_FIELD1";
        a.run = "r-RUN001";
        a.kind = kind;
        a.question = "Release?";
        if (kind == "approval")
            a.options = {{"approve", "Approve"}, {"deny", "Deny"}};
        std::string err;
        for (const char *spec : {"version", "replicas:integer=3", "env:staging|prod", "dry:boolean=no", "notes?"})
            a.fields.push_back(*parse_field(*field_from_spec(spec, &err), &err));
        a.fields[0].pattern = "[0-9]+\\.[0-9]+\\.[0-9]+";
        a.fields[1].min = 1;
        a.fields[1].max = 10;
        a.sessions = {"s1"};
        a.expires_mono = 60000;
        reg.create(a);
        return a;
    }

    TEST(fields_claim)
    {
        using F = std::vector<std::pair<std::string, std::string>>;
        AskRegistry reg;
        field_ask(reg, "approval");
        auto claim = [&](std::vector<std::string> sel, F f)
        { return reg.claim("yremote_FIELD1", "s1", "r-RUN001", sel, "", 1, f); };
        CHECK(claim({"1"}, {}).detail.find("'version' is required") != std::string::npos);
        CHECK(claim({"1"}, {{"version", "  "}}).detail.find("'version' is required") != std::string::npos);
        CHECK(claim({"1"}, {{"version", "1.2"}}).detail.find("expected format") != std::string::npos);
        CHECK(claim({"1"}, {{"version", "1.2.3"}, {"replicas", "11"}}).detail.find("1\xE2\x80\x93"
                                                                                   "10") !=
              std::string::npos);
        CHECK(claim({"1"}, {{"version", "1.2.3"}, {"replicas", "two"}}).error == "invalid_selection");
        CHECK(claim({"1"}, {{"version", "1.2.3"}, {"colour", "x"}}).detail.find("not a field") != std::string::npos);
        CHECK(claim({"1"}, {{"version", "1.2.3"}, {"env", "qa"}}).error == "invalid_selection");
        // Valid: keys match any case, an enum by number, booleans as words.
        auto r = claim({"1"}, {{"version", "1.2.3"}, {"Env", "2"}, {"dry", "yes"}});
        CHECK(r.ok);
        CHECK(r.ask->field_values.dump() == R"({"version":"1.2.3","replicas":3,"env":"prod","dry":true})");
        auto result = ask_result(*r.ask);
        CHECK(result.find("fields") && result.find("fields")->get_int("replicas") == 3);
        CHECK(render_ask_resolution(*r.ask, "ops").find("Approve \xC2\xB7 version=1.2.3, replicas=3") !=
              std::string::npos);
        // Deny needs no fields.
        AskRegistry reg2;
        field_ask(reg2, "approval");
        auto d = reg2.claim("yremote_FIELD1", "s1", "r-RUN001", {"2"}, "", 1, {});
        CHECK(d.ok && d.ask->selected == std::vector<std::string>{"deny"});
        // A form is fields only.
        AskRegistry reg3;
        Ask form = field_ask(reg3, "form");
        CHECK(reg3.claim("yremote_FIELD1", "s1", "r-RUN001", {"1"}, "", 1, {{"version", "1.0.0"}}).error ==
              "invalid_selection");
        CHECK(reg3.claim("yremote_FIELD1", "s1", "r-RUN001", {}, "", 1, {{"version", "1.0.0"}}).detail ==
              "'env' is required: --field env=...");
        CHECK(reg3.claim("yremote_FIELD1", "s1", "r-RUN001", {}, "", 1,
                         {{"version", "1.0.0"}, {"env", "staging"}})
                  .ok);
        const std::string text = render_ask_text(form, "ops", 0);
        CHECK(text.find("Fields:\n  version \xE2\x80\x94 text, required") != std::string::npos);
        CHECK(text.find("replicas \xE2\x80\x94 a whole number 1\xE2\x80\x93"
                        "10, default 3") != std::string::npos);
        CHECK(text.find("env \xE2\x80\x94 one of staging, prod") != std::string::npos);
        CHECK(text.find("Reply: /ops /answer yremote_FIELD1 --field version=\xE2\x80\xA6 --field env=\xE2\x80\xA6\n") !=
              std::string::npos);
        auto card = ask_card(form, "ops");
        CHECK(card.find("fields") && card.find("fields")->items().size() == 5);
        CHECK(card.find("reply")->get_string("field") == "--field {key}={value}");
    }

    TEST(control_fields_and_multi_select)
    {
        auto c = parse_command("/answer yremote_X --select 1,3 \xE2\x80\x94"
                               "field version=1.2.3 --field 'notes=two words'");
        CHECK(c.kind == CommandKind::Answer);
        CHECK(c.selects == std::vector<std::string>{"1,3"});
        CHECK(c.fields.size() == 2);
        CHECK(c.fields[0] == (std::pair<std::string, std::string>{"version", "1.2.3"}));
        CHECK(c.fields[1] == (std::pair<std::string, std::string>{"notes", "two words"}));
        CHECK(parse_command("/answer yremote_X --field novalue").kind == CommandKind::Invalid);
        AskRegistry reg;
        Ask a = make_ask(reg, 0);
        reg.erase(a.id);
        a.multi = true;
        reg.create(a);
        auto r = reg.claim("yremote_TEST01", "s1", "r-RUN001", {"1,2"}, "", 1);
        CHECK(r.ok && r.ask->selected == (std::vector<std::string>{"pg", "sqlite"}));
    }

    TEST(heuristic_cards)
    {
        Ask a;
        a.id = "yremote_GUESS1";
        a.origin = "heuristic";
        a.kind = "choice";
        a.question = "Do you want to proceed?";
        a.detail = "Bash command\ntouch hello.txt";
        a.options = {{"1", "Yes"}, {"2", "Yes, and don't ask again"}, {"3", "No, and tell Claude what to do differently (esc)"}};
        CHECK(a.deny_key() == "3");
        const std::string text = render_ask_text(a, "claude", 0);
        CHECK(text.rfind("Request yremote_GUESS1 \xC2\xB7 claude (guessed from the screen): Do you want to proceed?\n"
                         "  Bash command\n  touch hello.txt\n1) Yes",
                         0) == 0);
        auto card = ask_card(a, "claude");
        CHECK(card.get_string("origin") == "heuristic");
        CHECK(card.get_string("detail") == "Bash command\ntouch hello.txt");
        CHECK(card.get_string("deny") == "3");
        // An option's description: its own card key and a line of its own
        // in the text, never part of the label.
        CHECK(card.find("options")->items()[0].find("description") == nullptr);
        a.options[0].description = "Run it once.";
        const auto described = ask_card(a, "claude");
        CHECK(described.find("options")->items()[0].get_string("label") == "Yes");
        CHECK(described.find("options")->items()[0].get_string("description") == "Run it once.");
        CHECK(render_ask_text(a, "claude", 0).find("1) Yes\n   Run it once.\n2) Yes, and") != std::string::npos);
        a.state = AskState::Rejected;
        a.outcome_note = "the prompt changed on the computer; nothing was typed";
        CHECK(render_ask_resolution(a, "claude").find("Not typed: the prompt changed") != std::string::npos);
        // An exact ask's "No" label is not a deny action unless its key says so.
        Ask exact;
        exact.options = {{"y", "Yes"}, {"n", "No"}};
        CHECK(exact.deny_key().empty());
    }

    TEST(local_terminal_reports_are_not_typing)
    {
        CHECK(is_terminal_report("\x1b[I"));                           // focus in
        CHECK(is_terminal_report("\x1b[O\x1b[I"));                     // out, in
        CHECK(is_terminal_report("\x1b[12;40R"));                      // cursor position
        CHECK(is_terminal_report("\x1b[?1;2c"));                       // device attributes
        CHECK(is_terminal_report("\x1b]11;rgb:0000/0000/0000\x1b\\")); // colour, ST
        CHECK(is_terminal_report("\x1b]10;rgb:ffff/ffff/ffff\x07"));   // colour, BEL
        CHECK(is_terminal_report("\x1b[?2026;2$y"));                   // mode report
        CHECK(is_terminal_report("\x1b[<35;12;5M"));                   // mouse move (SGR)
        CHECK(is_terminal_report("\x1b[<64;12;5M\x1b[<64;12;5M"));     // wheel up, twice
        CHECK(is_terminal_report("\x1b[<0;3;4m"));                     // button release
        CHECK(is_terminal_report("\x1b[M`!!"));                        // wheel (X10)
        CHECK(!is_terminal_report("\x1b[<64;12;5Mq"));                 // a wheel turn and a keystroke
        CHECK(!is_terminal_report("y"));
        CHECK(!is_terminal_report("\r"));
        CHECK(!is_terminal_report("\x1b[A"));  // an arrow key is someone typing
        CHECK(!is_terminal_report("\x1b"));    // Esc
        CHECK(!is_terminal_report("\x1b[I1")); // a report and a keystroke
        CHECK(!is_terminal_report(""));
    }

    TEST(pipeline_holds_local_echo)
    {
        OutputPipeline p(test_profile(), "box");
        p.on_bytes("$ yagent ask \"Deploy?\" --age", 0); // someone typing, paused mid-word
        CHECK(p.poll(5000, false, /*hold_partial*/ true).empty());
        p.on_bytes("nt ops\r\n", 5100);
        auto msgs = p.poll(8100, false, true);
        CHECK(msgs.size() == 1);
        CHECK(msgs[0].find("--agent ops") != std::string::npos); // one whole line, no fragment
    }

    TEST(input_modes_and_prompt_framing)
    {
        std::string err;
        CHECK(load_profile("shell", &err)->input_mode == "line");
        CHECK(load_profile("generic", &err)->input_mode == "line");
        CHECK(load_profile("claude", &err)->input_mode == "prompt");
        // "multiline": true is the legacy spelling of "mode": "prompt".
        auto legacy = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "input":{"multiline":true}})");
        CHECK(parse_profile(*legacy, "test", &err)->input_mode == "prompt");
        auto bad = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "input":{"mode":"paragraph"}})");
        CHECK(!parse_profile(*bad, "test", &err));

        // The program turns bracketed paste on and off; the screen model knows.
        Screen sc(40, 5);
        CHECK(!sc.bracketed_paste());
        sc.feed("\x1b[?2004h");
        CHECK(sc.bracketed_paste());
        sc.feed("\x1b[?2004l");
        CHECK(!sc.bracketed_paste());
        // Application cursor keys (less, htop): arrows go as ESC O A.
        CHECK(!sc.app_cursor_keys());
        sc.feed("\x1b[?1h\x1b=");
        CHECK(sc.app_cursor_keys());
        sc.feed("\x1b[?1;2004l");
        CHECK(!sc.app_cursor_keys());

        // A multi-line prompt is ONE paste, then the submit key on its own.
        auto w = frame_prompt("fix the parser\nthen run the tests", "\r", true);
        CHECK(w.text == "\x1b[200~fix the parser\nthen run the tests\x1b[201~");
        CHECK(w.submit == "\r");
        CHECK(frame_prompt("one line", "\r", true).text == "one line"); // nothing to frame
        // Codex: one line is pasted too, so its Enter is not taken for a line break.
        CHECK(frame_prompt("one line", "\r", true, true).text == "\x1b[200~one line\x1b[201~");
        CHECK(frame_prompt("one line", "\r", false, true).text == "one line");
        CHECK(frame_prompt("a\nb", "\r", false).text == "a\nb"); // the program did not ask
    }

    // --------------------------------------------------------------- profiles

    TEST(profiles_builtin_and_keys)
    {
        for (const auto &name : builtin_profile_names())
        {
            std::string err;
            auto p = load_profile(name, &err);
            CHECK(p.has_value());
            // The full-screen agents interrupt on Esc (crush and opencode on a
            // second one); Ctrl-C there would start to quit.
            const bool twice = name == "crush" || name == "opencode";
            const bool esc = twice || name == "claude" || name == "codex" || name == "agy" ||
                             name == "qwen" || name == "pi";
            CHECK(p->interrupt == (twice ? std::vector<std::string>{"\x1b", "\x1b"}
                                         : std::vector<std::string>{esc ? "\x1b" : "\x03"}));
            CHECK(p->submit == "\r");
        }
        std::string perr;
        auto claude = load_profile("claude", &perr);
        CHECK(claude && claude->render == "screen" && claude->asks.menu.enabled &&
              !claude->asks.yes_no.enabled && claude->submit_delay_ms > 0);
        CHECK(claude && !claude->live_screen); // its cards and notices say enough
        auto generic = load_profile("generic", &perr);
        CHECK(generic && generic->render == "auto" && generic->asks.yes_no.enabled && !generic->asks.menu.enabled);
        CHECK(generic && generic->live_screen);
        auto shell = load_profile("shell", &perr);
        CHECK(shell && shell->render == "line" && shell->asks.yes_no.enabled && !shell->prompt_notice);
        CHECK(shell && shell->live_screen);
        CHECK(shell && shell->line_output.strip_input_echo && !shell->line_output.prompt_patterns.empty());
        CHECK(shell && shell->os == std::vector<std::string>({"macos", "linux"}));
        CHECK(shell && !std::regex_match("Choice >", std::regex(shell->line_output.prompt_patterns[0])));
        CHECK(shell && std::regex_match("user$ ", std::regex(shell->line_output.prompt_patterns[0])));
        CHECK(generic && generic->line_output.strip_input_echo && generic->line_output.prompt_patterns.empty());
        for (const auto *rule : {R"("invalid")", R"({"strip_input_echo":"yes"})", R"({"show_prompt_if_empty":"yes"})",
                                 R"({"prompt_patterns":".*"})", R"({"prompt_patterns":[1]})",
                                 R"({"prompt_patterns":["("]})"})
        {
            auto doc = json::Value::parse(std::string(R"({"schema":"y-run-profile/1","name":"test","version":"1","line_output":)") + rule + "}");
            CHECK(doc.has_value());
            CHECK(!parse_profile(*doc, "test", &perr));
            CHECK(perr.find("line_output") != std::string::npos);
        }
        // Limits: 64 KB messages of at most 500 lines, a 3 s quiet gap, 5 s
        // at most per message and a 512 KB budget per prompt by default;
        // "run_budget_bytes" is the old name of the budget, and
        // "batch_bytes" is accepted and no longer used.
        CHECK(generic && generic->limits.message_bytes == 65536 && generic->limits.prompt_budget_bytes == 524288);
        CHECK(generic && generic->limits.idle_flush_ms == 3000 && generic->limits.batch_max_ms == 5000 &&
              generic->limits.message_lines == 500);
        auto legacy = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "limits":{"run_budget_bytes":70000,"batch_bytes":10240,"message_lines":1}})");
        const auto old_name = parse_profile(*legacy, "test", &perr);
        CHECK(old_name && old_name->limits.prompt_budget_bytes == 70000 && old_name->limits.message_bytes == 65536);
        CHECK(old_name && old_name->limits.message_lines == 2);
        auto bad_live = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "live_screen":"no"})");
        CHECK(!parse_profile(*bad_live, "test", &perr));
        auto bad_answer = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "asks":{"menu":{"answer":"\\r"}}})");
        CHECK(!parse_profile(*bad_answer, "test", &perr)); // must contain {n} (or be "arrows")
        std::string err;
        CHECK(!load_profile("no-such-profile", &err));
        CHECK(err.find("Built-in profiles:") != std::string::npos);
        CHECK(*decode_keys("^C") == "\x03");
        CHECK(*decode_keys("<up><enter>") == "\x1b[A\r");
        CHECK(*decode_keys("\\u001b[B") == "\x1b[B");
        CHECK(!decode_keys("\\q"));
        auto bad = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "prompt_notice":{"enabled":true,"patterns":["(unclosed"]}})");
        CHECK(!parse_profile(*bad, "test", &err));
        auto clamped_notice = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "prompt_notice":{"idle_ms":-1}})");
        CHECK(parse_profile(*clamped_notice, "test", &err)->prompt_idle_ms == 200);
        auto invalid_notice = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "prompt_notice":{"idle_ms":"soon"}})");
        CHECK(!parse_profile(*invalid_notice, "test", &err));
        auto unknown_key = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "multimedia":{"raed":true}})");
        CHECK(!parse_profile(*unknown_key, "test", &err));
        CHECK(err.find("unknown key") != std::string::npos);
        auto unknown_os = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "os":["freebsd"]})");
        CHECK(!parse_profile(*unknown_os, "test", &err));
        auto windows_os = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "os":["macos","linux","windows"]})");
        CHECK(parse_profile(*windows_os, "test", &err));
        auto bad_button_key = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "asks":{"buttons":{"sets":[["Allow","Deny"]],"keys":{"Alow":"a"}}}})");
        CHECK(!parse_profile(*bad_button_key, "test", &err));
        auto duplicate_launch_files = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "launch":{"program":"x","files":{"a":{"name":"settings.json","text":"a"},
            "b":{"name":"settings.json","text":"b"}}}})");
        CHECK(!parse_profile(*duplicate_launch_files, "test", &err));
        auto wrong = json::Value::parse(R"({"schema":"other","name":"x","version":"1"})");
        CHECK(!parse_profile(*wrong, "test", &err));
    }

    TEST(profile_raw_console_programs)
    {
        std::string err;
        auto ok = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "input":{"raw_console_programs":["goose","aider.exe"]}})");
        auto p = parse_profile(*ok, "test", &err);
        CHECK(p && p->raw_console_programs == std::vector<std::string>({"goose", "aider.exe"}));
        auto none = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1"})");
        auto q = parse_profile(*none, "test", &err);
        CHECK(q && q->raw_console_programs.empty());
        for (const char *bad : {R"("goose")", R"(["C:\\bin\\goose.exe"])", R"(["/usr/bin/goose"])", R"([""])",
                                R"([1])"})
        {
            auto doc = json::Value::parse(std::string(R"({"schema":"y-run-profile/1","name":"x","version":"1",
                "input":{"raw_console_programs":)") +
                                          bad + "}}");
            CHECK(doc && !parse_profile(*doc, "test", &err));
        }
    }

    TEST(profile_string_lists_are_refused_whole)
    {
        // A list read in part would drop what it asks for: a redact pattern
        // given as a string, or a pattern that is not one, is an error that
        // names the field and the entry, never a profile that redacts nothing.
        auto parse = [](const std::string &field, std::string *err) -> std::optional<Profile>
        {
            auto doc = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",)" + field + "}");
            if (!doc)
                return std::nullopt;
            return parse_profile(*doc, "test", err);
        };
        std::string err;
        CHECK(!parse(R"("redact":"TEST[0-9]{12}")", &err));
        CHECK(err == "test: redact must be an array of strings");
        CHECK(!parse(R"("redact":["TEST[0-9]{12}",7])", &err));
        CHECK(err == "test: redact[1] must be a string");
        const auto ok = parse(R"("redact":["TEST[0-9]{12}"])", &err);
        CHECK(ok && ok->redact == std::vector<std::string>{"TEST[0-9]{12}"});
        CHECK(!parse(R"("prompt_notice":{"enabled":true,"patterns":["ok",null]})", &err));
        CHECK(err == "test: prompt_notice.patterns[1] must be a string");
        CHECK(!parse(R"("asks":{"yes_no":{"patterns":[true]}})", &err));
        CHECK(err == "test: asks.yes_no.patterns[0] must be a string");
        CHECK(!parse(R"("asks":{"menu":{"cursor":">"}})", &err));
        CHECK(err == "test: asks.menu.cursor must be an array of strings");
        CHECK(!parse(R"("asks":{"menu":{"cursor":["*"],"unselected":["-",{}]}})", &err));
        CHECK(!parse(R"("launch":{"program":"x","files":{"f":{"name":"f.js","lines":["a",2]}}})", &err));
        CHECK(err == "test: launch.files.f.lines[1] must be a string");
        CHECK(!parse(R"("multimedia":{"prompt":"{files}","quote":"single"})", &err));
    }

    TEST(profile_launch_program_wrappers)
    {
        LaunchRule rule;
        rule.program = "claude";
        CHECK(launch_program_index(rule, {"/usr/local/bin/claude", "--version"}) == 0);
        CHECK(launch_program_index(rule, {"env", "X=1", "claude"}) == 2);
        CHECK(launch_program_index(rule, {"npx", "--yes", "claude"}) == 2);
        CHECK(launch_program_index(rule, {"python3", "-m", "claude"}) == 2);
        CHECK(!launch_program_index(rule, {"bash", "-c", "claude"}));
        CHECK(launch_program_index(rule, {"python3", "-X", "dev", "-m", "claude"}) == 4);
        CHECK(!launch_program_index(rule, {"python3", "script.py", "-m", "claude"}));
        // env that clears or overrides what the hooks need: not instrumented.
        CHECK(!launch_program_index(rule, {"env", "-i", "claude"}));
        CHECK(!launch_program_index(rule, {"env", "YRUN_BIN=/x", "claude"}));
        CHECK(launch_program_index(rule, {"env", "-u", "HOME", "claude"}) == 3);
#ifdef _WIN32
        // Windows names a program with its extension, any case, any separator.
        CHECK(launch_program_index(rule, {"C:\\Users\\me\\.local\\bin\\Claude.EXE"}) == 0);
        CHECK(launch_program_index(rule, {"claude.cmd", "--version"}) == 0);
        CHECK(launch_program_index(rule, {"npx.cmd", "--yes", "claude"}) == 2);
        CHECK(launch_program_index(rule, {"C:/Python313/python.exe", "-m", "claude"}) == 2);
        CHECK(!launch_program_index(rule, {"claude.ps1"}));
        CHECK(os::base_name("C:\\w\\report(1).pdf") == "report(1).pdf");
        CHECK(os::base_name("C:/w/a.txt") == "a.txt");
        CHECK(os::base_name("D:a.txt") == "a.txt");
#else
        // POSIX names are exact: no extension stripping, '\' is a name character.
        CHECK(!launch_program_index(rule, {"/opt/claude.exe"}));
        CHECK(!launch_program_index(rule, {"Claude"}));
        CHECK(os::base_name("/tmp/a\\b.txt") == "a\\b.txt");
#endif
        LaunchRule qwen;
        qwen.program = "qwen";
        qwen.env.emplace_back("QWEN_CODE_SYSTEM_DEFAULTS_PATH", LaunchArg{"{file:settings}", false});
        CHECK(!launch_program_index(qwen, {"env", "QWEN_CODE_SYSTEM_DEFAULTS_PATH=/x", "qwen"}));
        CHECK(!launch_program_index(qwen, {"env", "-u", "QWEN_CODE_SYSTEM_DEFAULTS_PATH", "qwen"}));
        // npx matches the command, not the package name.
        CHECK(!launch_program_index(qwen, {"npx", "@qwen-code/qwen-code"}));
        CHECK(launch_program_index(qwen, {"npx", "-p", "@qwen-code/qwen-code", "qwen"}) == 3);
    }

    // ------------------------------------------------- hidden live screen

    // Prose as a TUI lays it out: greedy wrap at `width` columns, the first
    // row behind `lead`, the rest at the hanging indent.
    std::vector<std::string> tui_wrap(const std::string &text, const std::string &lead, int width)
    {
        std::vector<std::string> rows;
        std::string row = lead;
        bool has_word = false;
        std::size_t at = 0;
        while (at < text.size())
        {
            std::size_t end = text.find(' ', at);
            if (end == std::string::npos)
                end = text.size();
            const std::string word = text.substr(at, end - at);
            at = end + 1;
            const std::string next = row + (row.empty() || row.back() == ' ' ? "" : " ") + word;
            if (has_word && display_width(next) > width)
            {
                rows.push_back(row);
                row = "  " + word;
            }
            else
                row = next;
            has_word = true;
        }
        rows.push_back(row);
        return rows;
    }

    // Claude Code 2.x after a turn: earlier turns, the prompt, the answer,
    // then the input box between rules and the footer.
    std::vector<std::string> claude_turn_rows(const std::string &prose)
    {
        std::vector<std::string> rows = {
            "Claude Code v2.1.300",
            "",
            "> first question",
            "",
            "\xE2\x8F\xBA First answer.",
            "",
            "> explain the parser please",
            "",
        };
        for (const auto &r : tui_wrap(prose, "\xE2\x8F\xBA ", 76))
            rows.push_back(r);
        for (const char *r : {"", "  - tokens: words, numbers, brackets",
                              "  - errors: the column and what was expected", "",
                              "      x = parse(tokens)", "      # the stack is empty here", ""})
            rows.push_back(r);
        rows.push_back(rep(kRule, 80));
        rows.push_back("> ");
        rows.push_back(rep(kRule, 80));
        rows.push_back("  ? for shortcuts");
        return rows;
    }

    TEST(result_is_the_answer_to_the_last_prompt)
    {
        const std::string prose =
            "The parser reads the input one token at a time and keeps a small stack of open brackets, "
            "so a mismatch is reported at the exact column where it happens and the message names what "
            "was expected there instead.";
        Screen sc(80, 30);
        sc.feed(crlf(claude_turn_rows(prose)));
        std::string err;
        const auto claude = load_profile("claude", &err);
        CHECK(claude && !claude->result.input_row.empty());
        const std::regex input(claude->result.input_row);

        bool cut = true;
        const auto rows = result_rows(sc.text_rows(), &input, &cut);
        CHECK(!cut);
        CHECK(!rows.empty() && starts_with(rows.front(), "\xE2\x8F\xBA The parser"));
        CHECK(!rows.empty() && rows.back() == "      # the stack is empty here");

        const std::string answer = format_result(rows, cut, 4000, 80);
        // One paragraph again; the list and the code keep their lines.
        CHECK(answer.rfind("\xE2\x8F\xBA " + prose + "\n\n  - tokens: words, numbers, brackets\n"
                                                     "  - errors: the column and what was expected\n\n      x = parse(tokens)\n",
                           0) == 0);
        // A "#" line would be a markdown heading in the apps.
        CHECK(answer.find("\n      \xE2\x80\x8B# the stack") != std::string::npos);
        // Neither the earlier turn, the prompt nor the input box.
        CHECK(answer.find("First answer") == std::string::npos);
        CHECK(answer.find("explain the parser") == std::string::npos);
        CHECK(answer.find("for shortcuts") == std::string::npos);

        // The ❯ prompt mark matches as a whole (std::regex works on bytes).
        CHECK(std::regex_search(std::string("\xE2\x9D\xAF fix it"), input));
        CHECK(!std::regex_search(std::string("\xE2\x9D\xAE nope"), input));

        // The prompt scrolled away: the visible tail, marked as cut.
        auto all = claude_turn_rows(prose);
        Screen tail(80, 30);
        tail.feed(crlf(std::vector<std::string>(all.begin() + 9, all.end())));
        const auto part = result_rows(tail.text_rows(), &input, &cut);
        CHECK(cut);
        CHECK(format_result(part, cut, 4000, 80).rfind("\xE2\x80\xA6\n", 0) == 0);

        // No input_row in the profile: the whole screen.
        const auto whole = result_rows(sc.text_rows(), nullptr, &cut);
        CHECK(!cut && !whole.empty() && whole.front() == "Claude Code v2.1.300");
        CHECK(!whole.empty() && whole.back() == "  ? for shortcuts");
    }

    TEST(result_starts_after_the_echoed_prompt)
    {
        std::string err;
        const auto crush = load_profile("crush", &err);
        CHECK(crush && !crush->result.echo_row.empty());
        if (!crush)
            return;
        Screen sc(80, 16);
        sc.feed(crlf({"     \xE2\x97\x87 gpt-oss via llama.cpp in 58s " + rep(kRule, 10), "",
                      "  " + kSide + " What does calc.py do?", "", "     Thought for 1s", "",
                      "     calc.py defines add and sub.", "",
                      "     \xE2\x97\x87 gpt-oss via llama.cpp in 4s " + rep(kRule, 10), "",
                      "     > Ready for instructions", "   :::", "   :::"}));
        const std::regex input(crush->result.input_row), echo(crush->result.echo_row);
        bool cut = true;
        const auto rows = result_rows(sc.text_rows(), &input, &cut, &echo);
        CHECK(!cut);
        const std::string text = join(rows);
        CHECK(text.find("calc.py defines add and sub.") != std::string::npos);
        CHECK(text.find("What does") == std::string::npos);
        CHECK(text.find("Ready") == std::string::npos);
        CHECK(text.find("in 4s") == std::string::npos);
        // A wide terminal: crush's sidebar beside the conversation is left out.
        auto beside = [](const std::string &left, const std::string &panel)
        { return left + std::string(90 - left.size(), ' ') + panel; };
        Screen wide(120, 16);
        wide.feed(crlf({beside("     \xE2\x97\x87 gpt-oss via llama.cpp in 58s", "Charm v0.98.1"), "",
                        beside("  " + kSide + " What does calc.py do?", "Untitled Session"), "",
                        beside("     It defines add and sub, and a mul that multiplies two numbers.", "~/proj"),
                        beside("", "gpt-oss 120B"), beside("     That is all.", "Modified Files"), "",
                        beside("     \xE2\x97\x87 gpt-oss via llama.cpp in 4s", "LSPs"), "",
                        "     > Ready for instructions" + std::string(70, ' ') + "tab focus chat"}));
        const std::string side = join(result_rows(wide.text_rows(), &input, &cut, &echo, true));
        CHECK(side == "     It defines add and sub, and a mul that multiplies two numbers.\n\n     That is all.\n");
        const std::string with = join(result_rows(wide.text_rows(), &input, &cut, &echo, false));
        CHECK(with.find("Modified Files") != std::string::npos);
        auto bad = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "result":{"echo_row":"^x"}})");
        CHECK(!parse_profile(*bad, "test", &err)); // needs input_row
    }

    TEST(result_waits_for_the_latest_prompt_to_finish)
    {
        std::string err;
        const auto crush = load_profile("crush", &err);
        CHECK(crush.has_value());
        if (!crush)
            return;
        const std::regex input(crush->result.input_row), echo(crush->result.echo_row);
        const std::string closing = "     \xE2\x97\x87 model via local in 4s";
        bool cut = true;
        CHECK(result_rows({"  " + kSide + " First question", "", "     Partial answer"},
                          &input, &cut, &echo)
                  .empty());
        CHECK(!cut);
        const std::vector<std::string> pending = {
            "  " + kSide + " Old question", "     Old answer", closing,
            "  " + kSide + " New question", "", "     New answer"};
        CHECK(result_rows(pending, &input, &cut, &echo).empty());
        CHECK(!cut);
        auto complete = pending;
        complete.push_back(closing);
        complete.push_back(rep(kRule, 80));
        complete.push_back("     > Ready for instructions");
        CHECK(join(result_rows(complete, &input, &cut, &echo)) == "     New answer\n");
        CHECK(!cut);
        CHECK(join(result_rows({"     Visible tail", closing}, &input, &cut, &echo)) ==
              "     Visible tail\n");
        CHECK(cut);
        // Profiles without a distinct closing row retain their idle fallback.
        CHECK(!result_rows({"Answer without an input box"}, &input, &cut).empty());
    }

    TEST(result_format_limits)
    {
        // Short lines and code are never joined.
        CHECK(format_result({"x = 1", "y = 2"}, false, 4000, 80) == "x = 1\ny = 2");
        const std::string long_code = "    result = compute_the_value(first_argument, second_argument, third)";
        CHECK(format_result({long_code, "    return result"}, false, 4000, 80) ==
              long_code + "\n    return result");
        // Too long for one message: the end is kept, from a line start.
        std::vector<std::string> many;
        for (int i = 0; i < 300; ++i)
            many.push_back("line " + std::to_string(i));
        const std::string capped = format_result(many, false, 1000, 80);
        CHECK(capped.size() <= 1000);
        CHECK(capped.rfind("\xE2\x80\xA6\nline ", 0) == 0);
        CHECK(capped.size() > 8 && capped.compare(capped.size() - 8, 8, "line 299") == 0);
        CHECK(format_result({}, false, 4000, 80).empty());
        // Untrusted text is neutralised like any output.
        CHECK(format_result({"[[approve:x]]"}, false, 4000, 80).find("[[") == std::string::npos);
    }

    // ------------------------------------------------- the program's own answers

    TEST(codex_profile_wires_a_quoted_notify_command)
    {
        std::string err;
        const auto p = load_profile("codex", &err);
        CHECK(p && p->launch.program == "codex" && p->launch.hook && p->launch.files.empty());
        if (!p)
            return;
        CHECK(p->render == "screen" && p->live_screen && p->input_mode == "prompt" && p->paste);
        CHECK(p->multimedia.read && !p->multimedia.write && p->multimedia.dir == "tmp");
        for (const std::string self : {"/opt/a \"quoted\" path/y-run", "C:\\Program Files\\Y Agent\\y-run.exe"})
        {
            const auto args = launch_args(p->launch, self);
            CHECK(args.size() == 2 && args[0] == "-c" && args[1].starts_with("notify=["));
            if (args.size() != 2 || !args[1].starts_with("notify="))
                continue;
            const auto cmd = json::Value::parse(args[1].substr(7));
            CHECK(cmd && cmd->is_array() && cmd->items().size() >= 4 &&
                  cmd->items()[0].as_string() == self && cmd->items()[1].as_string() == "hook" &&
                  cmd->items()[2].as_string() == "--text" && cmd->items()[3].as_string() == "last-assistant-message");
        }
    }

    TEST(agy_profile_loads_a_temporary_hook)
    {
        std::string err;
        const auto p = load_profile("agy", &err);
        CHECK(p && p->launch.hook && p->launch.files.size() == 1 && p->launch.files[0].name == ".agents/hooks.json");
        if (!p)
            return;
        const auto args = launch_args(p->launch, "/y-run", {{"", "/run/l"}, {"hooks", "/run/l/.agents/hooks.json"}});
        CHECK(args.size() == 3 && args[1] == "--add-dir" && args[2] == "/run/l");
    }

    TEST(copilot_profile_loads_a_temporary_plugin)
    {
        std::string err;
        const auto p = load_profile("copilot", &err);
        CHECK(p && p->launch.program == "copilot" && p->launch.hook && p->launch.files.size() == 2);
        if (!p)
            return;
        CHECK(p->live_screen && p->input_mode == "prompt" && p->render == "screen");
        CHECK(p->multimedia.read && !p->multimedia.write && p->multimedia.dir == "tmp");
        for (const std::string dir : {"/tmp/a b", "C:\\a b"})
        {
            const auto path = dir + (dir.front() == '/' ? "/" : "\\") + "plugin.json";
            const auto args = launch_args(p->launch, "y-run", {{"manifest", path}});
            CHECK(args == (std::vector<std::string>{"--plugin-dir", dir}));
        }
    }

    TEST(claude_profile_wires_its_stop_hook)
    {
        std::string err;
        const auto claude = load_profile("claude", &err);
        CHECK(claude && claude->launch.program == "claude");
        CHECK(claude && claude->launch.args.size() == 2 && claude->launch.args[0].text == "--settings");
        if (claude && claude->launch.args.size() == 2)
        {
            // The --settings value is the JSON object, as one argument.
            const auto args = launch_args(claude->launch, "/opt/y run/y-run");
            const auto settings = json::Value::parse(args[1]);
            CHECK(settings && settings->is_object());
            const auto *hooks = settings ? settings->find("hooks") : nullptr;
            CHECK(hooks && hooks->find("Stop") && hooks->find("StopFailure"));
            CHECK(args[1].find("\\\"${YRUN_BIN:-y-run}\\\" hook --text last_assistant_message") !=
                  std::string::npos);
        }
        // "{y-run}" becomes this y-run's path — JSON-escaped inside an object
        // argument, as it is in a plain one.
        auto exec_style = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "launch":{"program":"agent","args":["-c","notify=[\"{y-run}\",\"hook\"]",
                                                {"cmd":["{y-run}","hook","--text","msg"]}]}})");
        const auto rule = parse_profile(*exec_style, "test", &err);
        CHECK(rule.has_value());
        if (rule)
        {
            const auto args = launch_args(rule->launch, "/opt/y \"q\"/y-run");
            CHECK(args.size() == 3);
            CHECK(args.size() == 3 && args[1] == "notify=[\"/opt/y \"q\"/y-run\",\"hook\"]");
            const auto obj = args.size() == 3 ? json::Value::parse(args[2]) : std::nullopt;
            CHECK(obj && obj->find("cmd") && obj->find("cmd")->items()[0].as_string() == "/opt/y \"q\"/y-run");
        }
        // Other profiles add nothing.
        CHECK(load_profile("shell", &err)->launch.program.empty());
        auto half = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "launch":{"program":"claude"}})");
        CHECK(!parse_profile(*half, "test", &err));
    }

    TEST(launch_files_and_variables)
    {
        std::string err;
        const std::vector<std::pair<std::string, std::string>> at = {
            {"settings", "/run/y \"q\"/system-defaults.json"},
            {"plugin", "/run/y \"q\"/y-run-answers.js"},
            {"extension", "/run/y \"q\"/y-run-answers.js"}};
        // Qwen Code: a settings file named by a variable, with Stop hooks.
        const auto qwen = load_profile("qwen", &err);
        CHECK(qwen && qwen->launch.program == "qwen" && qwen->launch.hook && qwen->launch.args.empty());
        CHECK(qwen && qwen->launch.env.size() == 1 && qwen->launch.files.size() == 1);
        if (qwen && qwen->launch.env.size() == 1 && qwen->launch.files.size() == 1)
        {
            CHECK(qwen->launch.env[0].first == "QWEN_CODE_SYSTEM_DEFAULTS_PATH");
            CHECK(launch_text(qwen->launch.env[0].second, "/y-run", at) == "/run/y \"q\"/system-defaults.json");
            const auto doc = json::Value::parse(launch_text(qwen->launch.files[0].content, "/y-run", at));
            const auto *hooks = doc ? doc->find("hooks") : nullptr;
            CHECK(hooks && hooks->find("Stop") && hooks->find("StopFailure"));
            CHECK(qwen->launch.files[0].name == "system-defaults.json");
            // The hook runs y-run by its quoted absolute path: no shell
            // variables, so sh, Git Bash and cmd (Qwen Code's hook shell on
            // Windows) all read it. A Windows path survives the JSON escaping.
            const std::string win_self = "C:\\Program Files\\Y-agent\\bin\\y-run.exe";
            const auto win = json::Value::parse(launch_text(qwen->launch.files[0].content, win_self, at));
            for (const char *event : {"Stop", "StopFailure"})
            {
                const auto *list = win ? win->find("hooks") : nullptr;
                list = list ? list->find(event) : nullptr;
                const auto *inner = list && list->is_array() && !list->items().empty()
                                        ? list->items()[0].find("hooks")
                                        : nullptr;
                const auto *cmd = inner && inner->is_array() && !inner->items().empty()
                                      ? inner->items()[0].find("command")
                                      : nullptr;
                CHECK(cmd && cmd->as_string() == "\"" + win_self +
                                                     "\" hook --text last_assistant_message --error error "
                                                     "--error error_details");
            }
        }
        // OpenCode: inline config naming the plugin file, JSON-escaped.
        const auto oc = load_profile("opencode", &err);
        CHECK(oc && oc->launch.env.size() == 1 && oc->launch.files.size() == 1);
        if (oc && oc->launch.env.size() == 1 && oc->launch.files.size() == 1)
        {
            const auto cfg = json::Value::parse(launch_text(oc->launch.env[0].second, "/y-run", at));
            const auto *plugins = cfg ? cfg->find("plugin") : nullptr;
            CHECK(plugins && plugins->items().size() == 1 &&
                  plugins->items()[0].as_string() == "file:///run/y \"q\"/y-run-answers.js");
            const std::string js = launch_text(oc->launch.files[0].content, "/y-run", at);
            CHECK(js.find("session.idle") != std::string::npos && js.find("YRUN_BIN") != std::string::npos);
        }
        // Pi: an extension given by path.
        const auto pi = load_profile("pi", &err);
        CHECK(pi && launch_args(pi->launch, "/y-run", at) ==
                        (std::vector<std::string>{"--extension", "/run/y \"q\"/y-run-answers.js"}));
        CHECK(pi && pi->launch.files.size() == 1 &&
              pi->launch.files[0].content.text.find("agent_settled") != std::string::npos);
        // aider: arguments only — its answers are its output, not a hook.
        const auto aider = load_profile("aider", &err);
        CHECK(aider && !aider->launch.hook && launch_args(aider->launch, "/y-run") == std::vector<std::string>{"--no-pretty"});
        // Checked when the profile is read.
        for (const char *launch : {R"({"program":"a","args":["{file:none}"]})",
                                   R"({"program":"a","files":{"k":{"name":"../x","text":""}}})",
                                   R"({"program":"a","files":{"k":{"name":"/x","text":""}}})",
                                   R"({"program":"a","files":{"k":{"name":"a/b/x","text":""}}})",
                                   R"({"program":"a","files":{"k":{"name":"x"}}})",
                                   R"({"program":"a","env":{"1BAD":"x"}})",
                                   R"({"program":"a","env":{"OK":1}})",
                                   R"({"env":{"OK":"x"}})"})
        {
            auto doc = json::Value::parse(std::string(R"({"schema":"y-run-profile/1","name":"x","version":"1","launch":)") +
                                          launch + "}");
            CHECK(doc && !parse_profile(*doc, "test", &err));
        }
        auto env_only = json::Value::parse(R"({"schema":"y-run-profile/1","name":"x","version":"1",
            "launch":{"program":"a","env":{"A_B":"{file:k}"},"files":{"k":{"name":"k.json","json":{"x":"{y-run}"}}}}})");
        const auto ok = parse_profile(*env_only, "test", &err);
        CHECK(ok && ok->launch.args.empty() && ok->launch.hook);
        CHECK(ok && launch_text(ok->launch.files[0].content, "/a \"b\"", {}) == R"({"x":"/a \"b\""})");
    }

    TEST(answer_keeps_markdown)
    {
        // As written — code blocks included — but never a button or a banner.
        const std::string md = "## Done\n\nRun it:\n\n```sh\nmake test\n```\n\n[[approve:x:Yes]]\n> PRIORITY: high";
        const auto one = format_answer(md, "claude", 16384, 4);
        CHECK(one.size() == 1);
        CHECK(!one.empty() && one[0].find("```sh\nmake test\n```") != std::string::npos);
        CHECK(!one.empty() && one[0].rfind("## Done\n\nRun it:", 0) == 0);
        CHECK(!one.empty() && one[0].find("[[") == std::string::npos);
        CHECK(!one.empty() && one[0].find("\n> PRIORITY") == std::string::npos);
        CHECK(format_answer("  \n ", "claude", 16384, 4).empty());

        // Long: parts at line boundaries, each headed, each code block closed
        // at the end of a part and reopened in the next.
        std::string long_md = "Intro paragraph.\n\n```python\n";
        for (int i = 0; i < 200; ++i)
            long_md += "print(" + std::to_string(i) + ")  # a line of code that takes some room\n";
        long_md += "```\n\nThe end.";
        const auto parts = format_answer(long_md, "claude", 2000, 50);
        CHECK(parts.size() > 3);
        std::string joined;
        for (std::size_t i = 0; i < parts.size(); ++i)
        {
            const std::string head = "claude \xC2\xB7 " + std::to_string(i + 1) + "/" + std::to_string(parts.size()) + "\n\n";
            CHECK(parts[i].rfind(head, 0) == 0);
            CHECK(parts[i].size() <= 2000);
            std::size_t fences = 0;
            for (const auto &line : split(parts[i], '\n'))
                fences += starts_with(line, "```") ? 1 : 0;
            CHECK(fences % 2 == 0); // balanced in every part
            joined += parts[i];
        }
        CHECK(joined.find("print(0)") != std::string::npos && joined.find("print(199)") != std::string::npos);
        CHECK(!parts.empty() && parts.back().find("The end.") != std::string::npos);
        CHECK(parts.size() > 1 && parts[1].find("\n\n```python\n") != std::string::npos); // reopened

        // Past the part limit: the rest is cut with a marker.
        const auto capped = format_answer(long_md, "claude", 2000, 2);
        CHECK(capped.size() == 2);
        CHECK(capped.size() == 2 && capped[1].find("more of this answer is on the computer]") != std::string::npos);
    }

    // ----------------------------------------------------------------- files

    TEST(multimedia_profiles)
    {
        std::string err;
        const auto shell = load_profile("shell", &err);
        CHECK(shell && shell->multimedia.read && shell->multimedia.write && shell->multimedia.dir == "cwd" &&
              shell->multimedia.prompt.empty());
        const auto claude = load_profile("claude", &err);
        CHECK(claude && claude->multimedia.read && !claude->multimedia.write && claude->multimedia.dir == "tmp" &&
              claude->multimedia.prompt.find("{files}") != std::string::npos);
        const auto generic = load_profile("generic", &err);
        CHECK(generic && !generic->multimedia.read && !generic->multimedia.write);

        auto parse = [&](const char *mm, const char *mode = "line")
        {
            const std::string text = std::string(R"({"schema":"y-run-profile/1","name":"x","version":"1",)") +
                                     R"("input":{"mode":")" + mode + R"("},"multimedia":)" + mm + "}";
            auto doc = json::Value::parse(text);
            CHECK(doc.has_value());
            return parse_profile(*doc, "test", &err);
        };
        CHECK(parse(R"({"read":true,"dir":"~/inbox"})"));
        CHECK(parse(R"({"write":true,"dir":"/var/tmp"})"));
        CHECK(!parse(R"({"read":"yes"})"));
        CHECK(!parse(R"({"read":true,"dir":"downloads"})"));                   // relative: ambiguous
        CHECK(!parse(R"({"read":true,"prompt":"look at this"})"));             // no {files}
        CHECK(!parse(R"({"read":true,"prompt":"{text}\n{files}"})"));          // line mode
        CHECK(parse(R"({"read":true,"prompt":"{text}\n{files}"})", "prompt")); // prompt mode
        CHECK(!parse(R"(true)"));
    }

    TEST(control_get_and_put)
    {
        auto g = parse_command("/get README.md");
        CHECK(g.kind == CommandKind::Get && g.text == "README.md");
        g = parse_command("/GET \"My Notes.txt\"");
        CHECK(g.kind == CommandKind::Get && g.text == "My Notes.txt");
        CHECK(parse_command("/get").kind == CommandKind::Invalid);
        auto p = parse_command("/put report.pdf");
        CHECK(p.kind == CommandKind::Put && p.text == "report.pdf");
        p = parse_command("/put");
        CHECK(p.kind == CommandKind::Put && p.text.empty());
        // The program's own /get stays reachable.
        auto own = parse_command("//get x");
        CHECK(own.kind == CommandKind::ChildCommand && own.text == "/get x");
    }

    TEST(files_names_and_types)
    {
        CHECK(safe_file_name("report.pdf", "application/pdf", 0) == "report.pdf");
        CHECK(safe_file_name("../../etc/passwd", "text/plain", 0) == "passwd");
        CHECK(safe_file_name("C:\\Users\\me\\a.txt", "text/plain", 0) == "a.txt");
        CHECK(safe_file_name("bad\x01name\x7f.txt", "text/plain", 0) == "badname.txt");
        CHECK(starts_with(safe_file_name("", "image/jpeg", 0), "image-"));
        CHECK(safe_file_name("", "image/jpeg", 0).size() > 10 &&
              safe_file_name("", "image/jpeg", 0).substr(safe_file_name("", "image/jpeg", 0).size() - 4) == ".jpg");
        CHECK(starts_with(safe_file_name("..", "application/zip", 0), "file-"));
        const std::string long_name = std::string(300, 'a') + ".txt";
        const std::string cut = safe_file_name(long_name, "text/plain", 0);
        CHECK(cut.size() <= 200 && cut.substr(cut.size() - 4) == ".txt");

        CHECK(mime_for_name("photo.JPG") == "image/jpeg");
        CHECK(mime_for_name("README.md") == "text/markdown");
        CHECK(mime_for_name("archive.tar.gz") == "application/gzip");
        CHECK(mime_for_name("noext") == "application/octet-stream");
        CHECK(mime_for_name("logo.svg") == "application/octet-stream"); // not shown inline

        CHECK(expand_put_prompt("{text} {files}", "what is this?", {"/tmp/a.png"}) == "what is this? /tmp/a.png");
        CHECK(expand_put_prompt("{text} {files}", "", {"/tmp/a.png", "/tmp/b c.png"}) ==
              "/tmp/a.png '/tmp/b c.png'");
        CHECK(expand_put_prompt("{text} {files}", "", {"/tmp/x\"y"}) == "'/tmp/x\"y'");

#ifdef _WIN32
        const char *home = std::getenv("USERPROFILE");
        CHECK(resolve_path("~/x", "C:\\w") == std::string(home ? home : "") + "/x");
        CHECK(resolve_path("~\\x", "C:\\w") == std::string(home ? home : "") + "\\x");
        CHECK(resolve_path("C:\\abs", "C:\\w") == "C:\\abs");
        CHECK(resolve_path("C:/abs", "C:\\w") == "C:/abs");
        CHECK(resolve_path("\\\\server\\share\\f", "C:\\w") == "\\\\server\\share\\f");
        CHECK(resolve_path("rel\\f", "C:\\w") == "C:\\w\\rel\\f");
        CHECK(resolve_path("f", "C:\\") == "C:\\f");
#else
        const char *home = std::getenv("HOME");
        CHECK(resolve_path("~/x", "/w") == std::string(home ? home : "") + "/x");
        CHECK(resolve_path("/abs", "/w") == "/abs");
        CHECK(resolve_path("rel/f", "/w") == "/w/rel/f");
        CHECK(resolve_path("f", "/") == "/f");
#endif
    }

    TEST(files_prompt_paths_for_aider)
    {
        // How aider splits /read-only's arguments (commands.py,
        // parse_quoted_filenames): "a b" is one, so is any run of non-blanks,
        // single quotes and backslashes included.
        auto aider_args = [](const std::string &args)
        {
            static const std::regex re("\"(.+?)\"|(\\S+)");
            std::vector<std::string> out;
            for (auto m = std::sregex_iterator(args.begin(), args.end(), re); m != std::sregex_iterator(); ++m)
                out.push_back((*m)[1].matched ? (*m)[1].str() : (*m)[2].str());
            return out;
        };
        const std::vector<std::string> paths = {"/tmp/plain.txt",
                                                "/tmp/meeting notes.txt",
                                                "/tmp/notes (2).txt",
                                                "/tmp/a\"b.txt",
                                                "/tmp/caf\xC3\xA9.md",
                                                "C:\\Temp\\notes.txt",
                                                "/tmp/it's.txt",
                                                "C:\\Users\\Ann Lee\\AppData\\Local\\Temp\\a b.png"};
        const auto line = expand_put_prompt("/read-only {files}", "", paths, "double");
        CHECK(line && starts_with(*line, "/read-only "));
        CHECK(line && aider_args(line->substr(11)) == paths);
        CHECK(expand_put_prompt("/read-only {files}", "", {"/tmp/meeting notes.txt"}, "double") ==
              "/read-only \"/tmp/meeting notes.txt\"");
        // No escape for a double quote inside double quotes.
        CHECK(!expand_put_prompt("/read-only {files}", "", {"/tmp/a \"b\".txt"}, "double"));
        std::string err;
        const auto aider = load_profile("aider", &err);
        CHECK(aider && aider->multimedia.quote == "double");
        const auto claude = load_profile("claude", &err);
        CHECK(claude && claude->multimedia.quote == "shell");
    }

#ifndef _WIN32

    TEST(files_prompt_paths_are_literal_shell_arguments)
    {
        const std::vector<std::string> paths = {
            "/tmp/report(1).txt",
            "/tmp/plain.txt",
            "/tmp/space name.txt",
            "/tmp/single'quote.txt",
            "/tmp/double\"quote.txt",
            "/tmp/back\\slash.txt",
            "/tmp/price$?.txt",
            "/tmp/space $?.txt",
            "/tmp/$(printf substituted).txt",
            "/tmp/`printf substituted`.txt",
            "/tmp/a;#comment.txt",
            "/tmp/a&b|c<>d.txt",
            "/tmp/[ab]*?.txt",
            "/tmp/{a,b}.txt",
            "/tmp/file!history.txt",
            "/tmp/caf\xC3\xA9.txt",
            "",
        };
        // Ask a real shell to return each argument, including its boundary.
        // Expansions or syntax characters in a path must stay literal.
        const std::string command = expand_put_prompt(R"(printf '%s\000' {files})", "", paths).value_or("");
        FILE *pipe = ::popen(command.c_str(), "r");
        CHECK(pipe != nullptr);
        if (!pipe)
            return;
        std::string actual;
        char buffer[256];
        while (const std::size_t n = ::fread(buffer, 1, sizeof(buffer), pipe))
            actual.append(buffer, n);
        CHECK(::ferror(pipe) == 0);
        CHECK(::pclose(pipe) == 0);
        std::string expected;
        for (const auto &path : paths)
        {
            expected += path;
            expected.push_back('\0');
        }
        CHECK(actual == expected);
    }

#endif // the shell-quoting test needs a POSIX shell

    // ------------------------------------------------------------- test aids

    namespace fs = std::filesystem;

    // A new, empty directory for one test (removed by the test).
    std::string scratch_dir(const char *prefix)
    {
        const std::string dir = os::make_temp_dir(fs::temp_directory_path().string(), prefix);
        CHECK(!dir.empty());
        return dir;
    }

    void sleep_ms(int ms)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    }

    // A program that reads nothing for about five seconds, and one that
    // prints something and exits with `code`.
    std::vector<std::string> idle_program()
    {
#ifdef _WIN32
        return {"cmd.exe", "/d", "/c", "ping -n 6 127.0.0.1 >nul"};
#else
        return {"/bin/sh", "-c", "stty raw -echo; sleep 5"};
#endif
    }

    // Serve the master until the child exits (or `ms` pass), the way the
    // wrapper's loop does; returns what it printed.
    std::string drain_until_exit(PtyChild &child, int ms)
    {
        std::string out;
        const auto deadline = mono_ms() + static_cast<std::uint64_t>(ms);
        while (mono_ms() < deadline)
        {
            agent::plugin::ipc::PollFd pfd{child.master_fd(), agent::plugin::ipc::kPollIn, 0};
            agent::plugin::ipc::poll_sockets(&pfd, 1, 50);
            char buf[4096];
            std::ptrdiff_t n;
            while ((n = agent::plugin::ipc::read_some(child.master_fd(), buf, sizeof(buf))) > 0)
                out.append(buf, static_cast<std::size_t>(n));
            if (child.poll_exit() && n <= 0)
                break;
        }
        return out;
    }

    TEST(files_save_and_read)
    {
        const std::string dir_name = scratch_dir("y-run-test-");
        const char *dir = dir_name.c_str();
        if (dir_name.empty())
            return;
        std::string err;
        auto first = save_new_file(dir, "a.txt", "one", false, &err);
        auto second = save_new_file(dir, "a.txt", "two", false, &err);
        auto third = save_new_file(dir, "a.txt", "three", true, &err);
        CHECK(first && first->name == "a.txt" && first->bytes == 3);
        CHECK(second && second->name == "a (2).txt"); // never over an existing file
        CHECK(third && third->name == "a (3).txt");
#ifndef _WIN32
        struct stat st{};
        CHECK(third && ::stat(third->path.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif

        auto got = read_file_for_phone(first->path, "a.txt", 100, &err);
        CHECK(got && *got == "one");
        CHECK(!read_file_for_phone(first->path, "a.txt", 2, &err) && err.find("can be sent") != std::string::npos);
        CHECK(!read_file_for_phone(dir, "dir", 100, &err) && err.find("directory") != std::string::npos);
        CHECK(!read_file_for_phone(std::string(dir) + "/missing", "missing", 100, &err) &&
              err == "no such file: missing");
        auto empty = save_new_file(dir, "empty", "", false, &err);
        CHECK(empty && !read_file_for_phone(empty->path, "empty", 100, &err) && err == "empty is empty.");

        const std::string cwd = fs::current_path().string();
        CHECK(put_directory("cwd", cwd, &err) == cwd);
        CHECK(put_directory(dir, cwd, &err) == dir);
        CHECK(put_directory("/no/such/dir", cwd, &err).empty() && err.find("does not exist") != std::string::npos);
        const std::string tmp = put_directory("tmp", cwd, &err);
#ifdef _WIN32
        CHECK(tmp.size() > 12 && tmp.substr(tmp.size() - 12) == "\\y-run-files" && os::is_dir(tmp));
#else
        CHECK(starts_with(tmp, "/tmp/y-run-files-") && ::lstat(tmp.c_str(), &st) == 0 &&
              S_ISDIR(st.st_mode) && (st.st_mode & 077) == 0);
#endif

        for (const auto *f : {&first, &second, &third, &empty})
        {
            if (*f)
                os::remove_file((*f)->path);
        }
        os::remove_dir(dir);
    }

    TEST(child_program_cwd)
    {
        // The program's current directory: the child's, which is ours here.
        PtyChild child;
        std::string err;
        CHECK(child.spawn(idle_program(), {80, 24}, {}, &err));
        std::string seen;
        for (int i = 0; i < 40 && seen.empty(); ++i)
        {
            sleep_ms(50);
            seen = child.program_cwd();
        }
        CHECK(!seen.empty() && fs::equivalent(seen, fs::current_path()));
        child.terminate(500);
    }

#ifndef _WIN32

    TEST(private_dir_rejects_symlinks)
    {
        char tmpl[] = "/tmp/y-run-private-XXXXXX";
        const char *parent = ::mkdtemp(tmpl);
        CHECK(parent != nullptr);
        if (!parent)
            return;
        const std::string target = std::string(parent) + "/target";
        const std::string link = std::string(parent) + "/link";
        const std::string safe = std::string(parent) + "/safe";
        CHECK(::mkdir(target.c_str(), 0755) == 0);
        CHECK(::symlink(target.c_str(), link.c_str()) == 0);
        CHECK(!ensure_private_dir(link));
        struct stat st{};
        CHECK(::stat(target.c_str(), &st) == 0 && (st.st_mode & 0777) == 0755);
        CHECK(ensure_private_dir(safe));
        CHECK(::stat(safe.c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
        ::rmdir(safe.c_str());
        ::unlink(link.c_str());
        ::rmdir(target.c_str());
        ::rmdir(parent);
    }

#endif // POSIX directories

    TEST(util_helpers)
    {
        CHECK(random_code(6).size() == 6);
        CHECK(random_code(6) != random_code(6));
        CHECK(tokenize("a \"b c\" 'd e' f\\ g") == (std::vector<std::string>{"a", "b c", "d e", "f\\", "g"}));
        CHECK(utf8_safe_cut("\xE2\x82\xAC\xE2\x82\xAC", 4) == 3);
        CHECK(utf8_invalid_bytes("ok\xFF") == 1);
        CHECK(group_thousands(18412) == "18 412");
        CHECK(human_bytes(2411724) == "2.3 MB");
    }

#ifndef _WIN32
    TEST(child_startup_recovers_a_deleted_working_directory)
    {
        const int original = ::open(".", O_RDONLY | O_CLOEXEC);
        CHECK(original >= 0);
        if (original < 0)
            return;
        char tmpl[] = "/tmp/y-run-cwd-XXXXXX";
        const char *root = ::mkdtemp(tmpl);
        CHECK(root != nullptr);
        if (!root)
        {
            ::close(original);
            return;
        }
        char *resolved = ::realpath(root, nullptr);
        CHECK(resolved != nullptr);
        if (!resolved)
        {
            ::rmdir(root);
            ::close(original);
            return;
        }
        const std::string home = resolved;
        std::free(resolved);
        const std::string work = home + "/work";
        for (const auto *shell : {"/bin/sh", "/bin/bash"})
        {
            if (::access(shell, X_OK) != 0)
                continue;
            for (int scenario = 0; scenario < 4; ++scenario)
            {
                CHECK(::mkdir(work.c_str(), 0700) == 0);
                CHECK(::chdir(work.c_str()) == 0);
                const bool deleted = scenario != 0;
                if (deleted)
                    CHECK(::rmdir(work.c_str()) == 0);
                const std::string child_home = scenario == 2   ? home + "/missing"
                                               : scenario == 3 ? ""
                                                               : home;
                PtyChild child;
                std::string err;
                const bool spawned = child.spawn(
                    {shell, "-c", "printf 'PWD=%s\\n' \"$PWD\"; /bin/pwd; /bin/sh -c /bin/pwd"},
                    {80, 24}, {{"HOME", child_home}, {"PWD", work}}, &err);
                CHECK(::fchdir(original) == 0);
                CHECK(spawned);
                if (spawned)
                {
                    std::string out;
                    const auto deadline = mono_ms() + 5000;
                    while (mono_ms() < deadline)
                    {
                        pollfd pfd{child.master_fd(), POLLIN, 0};
                        ::poll(&pfd, 1, 50);
                        char buf[4096];
                        ssize_t n;
                        while ((n = ::read(child.master_fd(), buf, sizeof(buf))) > 0)
                            out.append(buf, static_cast<std::size_t>(n));
                        if (child.poll_exit() && n <= 0)
                            break;
                    }
                    CHECK(child.poll_exit() == (scenario < 2 ? 0 : 126));
                    if (scenario < 2)
                    {
                        const std::string expected = deleted ? home : work;
                        CHECK(out.find("PWD=" + expected + "\r\n" + expected + "\r\n" + expected + "\r\n") != std::string::npos);
                        CHECK(out.find("getcwd") == std::string::npos);
                        CHECK((out.find("starting in HOME") != std::string::npos) == deleted);
                    }
                    else
                    {
                        CHECK(out.find("working directory no longer exists") != std::string::npos);
                        CHECK(out.find("PWD=") == std::string::npos);
                    }
                    child.terminate(100);
                }
                if (!deleted)
                    CHECK(::rmdir(work.c_str()) == 0);
            }
        }
        ::close(original);
        CHECK(::rmdir(home.c_str()) == 0);
    }

    // ------------------------------------------------------------ child input

    // Run `script` on a PTY and, once it prints "ready", queue `chunks`
    // (gap_ms apart), serving the master the way the wrapper's loop does —
    // read output, write input on POLLOUT and when its timer is due — until
    // the program exits. Returns what it printed.
    std::string run_with_input(const std::string &script, std::vector<std::string> chunks, int gap_ms)
    {
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"/bin/sh", "-c", script}, {80, 24}, {}, &err));
        std::string out;
        const std::uint64_t give_up = mono_ms() + 20000;
        bool queued = false;
        while (mono_ms() < give_up)
        {
            const std::uint64_t now = mono_ms();
            pollfd pfd{child.master_fd(), static_cast<short>(POLLIN | (child.wants_write(now) ? POLLOUT : 0)), 0};
            const std::uint64_t wait = child.input_wait_until(now);
            ::poll(&pfd, 1, wait ? static_cast<int>(wait - now) : 50);
            char buf[4096];
            ssize_t n;
            while ((n = ::read(child.master_fd(), buf, sizeof(buf))) > 0)
                out.append(buf, static_cast<std::size_t>(n));
            if (pfd.revents & POLLOUT)
                child.flush_input(mono_ms(), /*writable*/ true);
            if (!queued && out.find("ready") != std::string::npos)
            {
                // Its terminal mode is set: what it reads from here is all input.
                CHECK(child.queue_input(std::move(chunks), gap_ms));
                queued = true;
            }
            child.flush_input(mono_ms());
            if (child.poll_exit() && n <= 0)
                break;
        }
        return out;
    }

    TEST(child_input_waits_for_a_busy_program)
    {
        // The terminal holds about 1 KB. A program that reads nothing for a
        // second, then everything, still gets the whole 6000 bytes.
        const std::string script =
            "stty raw -echo min 0 time 10; echo ready; sleep 1; n=$(cat | wc -c); printf 'got %d\\n' $((n))";
        CHECK(run_with_input(script, {std::string(6000, 'x')}, 0).find("got 6000") != std::string::npos);
    }

    TEST(child_input_reaches_a_program_that_echoes)
    {
        // A program that redraws what it reads blocks on its output until the
        // output is read: the input must not stall meanwhile (a deadlock that
        // cut long prompts short).
        const std::string script =
            "stty raw -echo min 0 time 10; echo ready; n=$(tee /dev/tty | wc -c); printf 'got %d\\n' $((n))";
        CHECK(run_with_input(script, {std::string(20000, 'y')}, 0).find("got 20000") != std::string::npos);
    }

#endif // POSIX terminals

    TEST(child_input_gaps_and_limit)
    {
        PtyChild child;
        std::string err;
        CHECK(child.spawn(idle_program(), {80, 24}, {}, &err));
        sleep_ms(300); // its terminal mode is set
        const std::uint64_t before = mono_ms();
        CHECK(child.queue_input({"text", "\r"}, 200)); // the submit key on its own read
        CHECK(child.queued_input() == 1);              // "text" went at once; "\r" waits
        CHECK(child.input_wait_until(mono_ms()) >= before + 200);
        CHECK(!child.wants_write(mono_ms()));
        // All or nothing past the limit.
        CHECK(!child.queue_input({std::string(PtyChild::kMaxQueuedInput, 'z')}));
        CHECK(child.queued_input() == 1);
        CHECK(child.clear_input() == 1);
        CHECK(child.input_wait_until(mono_ms()) == 0);
        child.terminate(500);
    }

#ifndef _WIN32
    // A full terminal is a POSIX notion: a pseudo console reads its input
    // into the console's own buffer whether the program reads it or not.
    TEST(child_input_full_terminal)
    {
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"/bin/sh", "-c", "stty raw -echo; sleep 5"}, {80, 24}, {}, &err));
        sleep_ms(300); // its terminal mode is set; it reads nothing
        const std::string paste = "\x1b[200~" + std::string(200000, 'p') + "\x1b[201~";
        CHECK(child.queue_input({paste, "\r"}));
        CHECK(child.queued_input() > 1); // the terminal took part of the paste, then was full

        // The rest goes on POLLOUT, not on a timer that keeps retrying (the
        // loop would wake every few milliseconds while the program reads
        // nothing): no time to wake at, and a flush without POLLOUT is no try.
        std::uint64_t now = mono_ms();
        CHECK(child.wants_write(now));
        CHECK(child.input_wait_until(now) == 0);
        std::size_t waiting = child.queued_input();
        child.flush_input(now);
        CHECK(child.queued_input() == waiting);

        // POLLOUT reported, yet nothing taken (a platform may say so): a
        // pause before it is polled again, or that would be a busy loop.
        for (int i = 0; i < 50; ++i)
        {
            waiting = child.queued_input();
            now = mono_ms();
            child.flush_input(now, /*writable*/ true);
            if (child.queued_input() == waiting)
                break;
            sleep_ms(20);
        }
        CHECK(child.queued_input() == waiting);
        CHECK(!child.wants_write(now));
        CHECK(child.input_wait_until(now) > now);

        // /stop's clear: the paste the program has begun is finished — cut
        // short, it would never end and swallow the interrupt — and only the
        // submit key, not begun, goes.
        CHECK(child.clear_input() == 1);
        CHECK(child.queued_input() == waiting - 1);
        child.terminate(500);
    }
#endif // POSIX terminals

#ifdef _WIN32
    // ------------------------------------------------- Windows: pseudo console

    // Wait until `child` printed `text` (serving its master meanwhile).
    bool wait_for_output(PtyChild &child, std::string &out, const std::string &text, int ms)
    {
        const auto deadline = mono_ms() + static_cast<std::uint64_t>(ms);
        while (out.find(text) == std::string::npos && mono_ms() < deadline)
        {
            agent::plugin::ipc::PollFd pfd{child.master_fd(), agent::plugin::ipc::kPollIn, 0};
            agent::plugin::ipc::poll_sockets(&pfd, 1, 50);
            char buf[4096];
            std::ptrdiff_t n;
            while ((n = agent::plugin::ipc::read_some(child.master_fd(), buf, sizeof(buf))) > 0)
                out.append(buf, static_cast<std::size_t>(n));
            child.flush_input(mono_ms(), true);
        }
        return out.find(text) != std::string::npos;
    }

    TEST(conpty_output_and_exit_code)
    {
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"cmd.exe", "/d", "/c", "echo hello from cmd& exit 3"}, {80, 24}, {}, &err));
        const std::string out = drain_until_exit(child, 10000);
        CHECK(out.find("hello from cmd") != std::string::npos);
        CHECK(child.exit_code() == 3);
    }

    TEST(conpty_environment_and_program_lookup)
    {
        // "cmd" without .exe is found on PATH; the extra variable reaches it
        // and only it.
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"cmd", "/d", "/c", "echo [%YRUN_TEST_VAR%]"}, {80, 24}, {{"YRUN_TEST_VAR", "caf\xC3\xA9 42"}}, &err));
        const std::string out = drain_until_exit(child, 10000);
        CHECK(out.find("[caf\xC3\xA9 42]") != std::string::npos);
        CHECK(std::getenv("YRUN_TEST_VAR") == nullptr);
        PtyChild missing;
        CHECK(!missing.spawn({"y-run-no-such-program-xyz"}, {80, 24}, {}, &err));
        CHECK(err.find("y-run-no-such-program-xyz") != std::string::npos);
    }

    TEST(conpty_line_input_and_typing)
    {
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"cmd.exe", "/d", "/q", "/k", "prompt READY$G"}, {80, 24}, {}, &err));
        std::string out;
        CHECK(wait_for_output(child, out, "READY>", 10000));
        CHECK(child.line_input());
        CHECK(!child.echo_off());
        CHECK(child.queue_input({"echo typed-", "text\r"}, 100));
        CHECK(wait_for_output(child, out, "typed-text\r\n", 10000));
        CHECK(child.queue_input({"exit 7\r"}));
        out += drain_until_exit(child, 10000);
        CHECK(child.exit_code() == 7);
    }

    TEST(conpty_hidden_input_is_reported)
    {
        // A password prompt: PowerShell's Read-Host -AsSecureString turns
        // echo and line input off.
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"powershell.exe", "-NoLogo", "-NoProfile", "-Command",
                           "$null = Read-Host -AsSecureString 'Secret'; 'done'; exit 0"},
                          {80, 24}, {}, &err));
        std::string out;
        CHECK(wait_for_output(child, out, "Secret", 20000));
        sleep_ms(300);
        CHECK(child.echo_off());
        CHECK(child.queue_input({"x\r"}));
        CHECK(wait_for_output(child, out, "done", 10000));
        out += drain_until_exit(child, 10000);
        CHECK(child.exit_code() == 0);
    }

    TEST(conpty_raw_console_programs_opt_out)
    {
        // The same raw, unechoed read, by a program the profile trusts with
        // raw console input (input.raw_console_programs): not hidden input.
        {
            PtyChild child;
            child.trust_raw_console({"powershell"});
            std::string err;
            CHECK(child.spawn({"powershell.exe", "-NoLogo", "-NoProfile", "-Command",
                               "$null = Read-Host -AsSecureString 'Secret'; 'done'; exit 0"},
                              {80, 24}, {}, &err));
            std::string out;
            CHECK(wait_for_output(child, out, "Secret", 20000));
            sleep_ms(300);
            CHECK(!child.echo_off());
            CHECK(child.queue_input({"x\r"}));
            CHECK(wait_for_output(child, out, "done", 10000));
            out += drain_until_exit(child, 10000);
            CHECK(child.exit_code() == 0);
        }
        // A trusted program that starts a password prompt: the prompt's
        // process is in front of it, so the input is hidden again.
        {
            PtyChild child;
            child.trust_raw_console({"cmd"});
            std::string err;
            CHECK(child.spawn({"cmd.exe", "/d", "/c",
                               "powershell.exe -NoLogo -NoProfile -Command "
                               "\"$null = Read-Host -AsSecureString 'Secret'; 'done'\""},
                              {80, 24}, {}, &err));
            std::string out;
            CHECK(wait_for_output(child, out, "Secret", 20000));
            sleep_ms(300);
            CHECK(child.echo_off());
            CHECK(child.queue_input({"x\r"}));
            CHECK(wait_for_output(child, out, "done", 10000));
            out += drain_until_exit(child, 10000);
            CHECK(child.exit_code() == 0);
        }
    }


    TEST(conpty_resize_reaches_the_program)
    {
        PtyChild child;
        std::string err;
        CHECK(child.spawn({"cmd.exe", "/d", "/q", "/k", "prompt READY$G"}, {80, 24}, {}, &err));
        std::string out;
        CHECK(wait_for_output(child, out, "READY>", 10000));
        child.resize({100, 30});
        sleep_ms(200);
        CHECK(child.queue_input({"mode con\r"}));
        CHECK(wait_for_output(child, out, "100", 10000));
        CHECK(child.queue_input({"exit\r"}));
        drain_until_exit(child, 10000);
    }
#endif

} // namespace

namespace
{
    std::atomic<bool> g_sink_stdin_closed{false};

    // `test_y_run --ask-sink SOCKET`: y-run's own ask/1 server for
    // test_profile_hooks.cjs, which cannot listen itself (Node.js has no Unix
    // sockets on Windows: it takes the path for a named pipe). Prints "ready"
    // once listening, then each request as one JSON line, and answers every
    // request "accepted"; exits when its standard input closes.
    int ask_sink(const std::string &path)
    {
        namespace ipc = agent::plugin::ipc;
        yrun::AskServer server;
        std::string err;
        if (!server.listen(path, &err))
        {
            std::fprintf(stderr, "ask-sink: %s\n", err.c_str());
            return 1;
        }
        std::thread([]
                    {
            char buf[256];
            while (yrun::os::read_stdin(buf, sizeof(buf)) > 0)
            {
            }
            g_sink_stdin_closed = true; })
            .detach();
        std::fputs("ready\n", stdout);
        std::fflush(stdout);
        auto accepted = yrun::json::Value::object();
        accepted.set("status", "accepted");
        yrun::AskSteps steps;
        while (!g_sink_stdin_closed)
        {
            std::vector<ipc::PollFd> fds{{server.listen_fd(), ipc::kPollIn, 0}};
            const auto clients = server.clients();
            for (const auto &[fd, _] : clients)
                fds.push_back({fd, ipc::kPollIn, 0});
            const int pr = ipc::poll_sockets(fds.data(), fds.size(), 100);
            if (pr < 0 && errno != EINTR)
            {
                std::fprintf(stderr, "ask-sink: poll: %s\n", std::strerror(errno));
                return 1;
            }
            if (pr <= 0)
                continue;
            if (fds[0].revents & ipc::kPollIn)
                server.accept_ready();
            for (std::size_t i = 0; i < clients.size(); ++i)
            {
                if (!(fds[i + 1].revents & (ipc::kPollIn | ipc::kPollHup | ipc::kPollErr)))
                    continue;
                const int client = clients[i].second;
                bool gone = false;
                for (const auto &req : server.read_client(client, &gone))
                {
                    if (req.body.get_string("op") == "step") // kept, as by a wrapper; not an answer
                    {
                        server.reply(client, steps.handle(req.body));
                        continue;
                    }
                    const std::string line = req.body.dump() + "\n";
                    std::fwrite(line.data(), 1, line.size(), stdout);
                    std::fflush(stdout);
                    server.reply(client, accepted);
                }
                if (gone)
                    server.drop(client);
            }
        }
        return 0;
    }

    // ---------------------------------------------------------------------
    // mcp
    // ---------------------------------------------------------------------

    // An McpServer whose phone is `answer`; collects what it writes.
    struct McpRig
    {
        std::mutex mu;
        std::vector<yrun::json::Value> out;
        yrun::json::Value request;
        std::atomic<int> asked{0};
        yrun::McpServer server;

        explicit McpRig(yrun::McpCall answer, int wait_seconds = 5)
            : server([this, answer](const yrun::json::Value &r, yrun::CancelToken &c)
                     {
                         {
                             std::lock_guard<std::mutex> lk(mu);
                             request = r;
                         }
                         ++asked;
                         return answer(r, c); },
                     [this](const std::string &line)
                     {
                         std::lock_guard<std::mutex> lk(mu);
                         out.push_back(yrun::json::Value::parse(line).value_or(yrun::json::Value()));
                     },
                     wait_seconds)
        {
        }

        std::optional<yrun::json::Value> response(int id, int ms = 10000)
        {
            const auto until = yrun::mono_ms() + static_cast<std::uint64_t>(ms);
            do
            {
                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (const auto &v : out)
                        if (v.get_int("id", -1) == id)
                            return v;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            } while (yrun::mono_ms() < until);
            return std::nullopt;
        }

        // Call a tool; its JSON result, with "_isError" added.
        yrun::json::Value tool(int id, const std::string &name, const std::string &args)
        {
            server.handle_line("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                               ",\"method\":\"tools/call\",\"params\":{\"name\":\"" + name + "\",\"arguments\":" + args + "}}");
            const auto r = response(id);
            const auto *res = r ? r->find("result") : nullptr;
            const auto *content = res ? res->find("content") : nullptr;
            if (!content || content->items().empty())
                return yrun::json::Value::object();
            auto v = yrun::json::Value::parse(content->items()[0].get_string("text")).value_or(yrun::json::Value::object());
            v.set("_isError", res->get_bool("isError"));
            return v;
        }
    };

    yrun::McpCall mcp_says(const std::string &json)
    {
        return [json](const yrun::json::Value &, yrun::CancelToken &)
        { return *yrun::json::Value::parse(json); };
    }

    TEST(mcp_handshakes_of_both_generations)
    {
        McpRig rig(mcp_says("{}"));
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-06-18","capabilities":{}}})");
        rig.server.handle_line(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{"protocolVersion":"1999-01-01"}})");
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})");
        CHECK(rig.response(1)->find("result")->get_string("protocolVersion") == "2025-06-18");
        CHECK(rig.response(2)->find("result")->get_string("protocolVersion") == "2025-11-25");
        const auto list = rig.response(3);
        CHECK(list->find("result")->find("tools")->items().size() == 2);
        for (const auto &t : list->find("result")->find("tools")->items())
        {
            CHECK(!t.find("annotations")->get_bool("readOnlyHint", true)); // both message the phone
            CHECK(!t.find("annotations")->get_bool("destructiveHint", true));
        }
        CHECK(!list->find("result")->contains("resultType"));

        const std::string meta = R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}})";
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":4,"method":"server/discover","params":{)" + meta + "}}");
        const auto disc = rig.response(4);
        CHECK(disc->find("result")->find("supportedVersions")->items()[0].as_string() == "2026-07-28");
        CHECK(disc->find("result")->get_string("resultType") == "complete");
        CHECK(disc->find("result")->find("_meta")->contains("io.modelcontextprotocol/serverInfo"));
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":5,"method":"tools/list","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2099-01-01","io.modelcontextprotocol/clientCapabilities":{}}}})");
        CHECK(rig.response(5)->find("error")->get_int("code") == -32022);
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":6,"method":"server/discover"})");
        CHECK(rig.response(6)->find("error")->get_int("code") == -32602);
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":7,"method":"resources/list"})");
        CHECK(rig.response(7)->find("error")->get_int("code") == -32601);
        rig.server.handle_line("not json");
        std::lock_guard<std::mutex> lk(rig.mu);
        CHECK(rig.out.back().find("error")->get_int("code") == -32700);
    }

    TEST(mcp_only_an_explicit_approve_is_approved)
    {
        const std::pair<const char *, bool> cases[] = {
            {R"({"status":"answered","selected":["approve"]})", true},
            {R"({"status":"answered","selected":["deny"]})", false},
            {R"({"status":"answered","selected":[]})", false},
            {R"({"status":"timeout","selected":["approve"]})", false},
            {R"({"status":"cancelled","selected":[]})", false},
            {R"({"status":"unavailable","error":"no daemon"})", false},
            {R"({})", false},
        };
        for (const auto &[json, approved] : cases)
        {
            McpRig rig(mcp_says(json));
            const auto r = rig.tool(1, "ask_human", R"({"question":"Deploy?"})");
            CHECK(r.contains("approved"));
            CHECK(r.get_bool("approved") == approved);
            CHECK(rig.request.get_string("kind") == "approval");
        }
        McpRig down(mcp_says(R"({"status":"unavailable","error":"no daemon"})"));
        CHECK(down.tool(1, "ask_human", R"({"question":"Deploy?"})").get_bool("_isError"));
    }

    TEST(mcp_builds_the_request_and_refuses_bad_arguments)
    {
        McpRig rig(mcp_says(R"({"status":"answered","selected":["pg"],"fields":{"n":3}})"));
        const auto r = rig.tool(1, "ask_human", R"({"question":"Database?","options":[{"key":"pg","label":"Postgres"}],"allow_other":true,"fields":[{"key":"n","type":"integer"}],"timeout_seconds":60})");
        CHECK(r.get_string("status") == "answered");
        CHECK(!r.contains("approved"));
        CHECK(r.find("fields")->get_int("n") == 3);
        CHECK(rig.request.get_string("kind") == "choice");
        CHECK(rig.request.get_bool("other"));
        CHECK(rig.request.get_int("timeout") == 60);
        const char *bad[] = {
            R"({})",
            R"({"question":5})",
            R"({"question":"?","kind":"choice"})",
            R"({"question":"?","kind":"form"})",
            R"({"question":"?","kind":"approval","options":[{"key":"approve","label":"No"}]})",
            R"({"question":"?","options":["a","b"]})",
            R"({"question":"?","options":[{"key":"a","label":"A"},{"key":"a","label":"B"}]})",
            R"({"question":"?","options":[{"key":"other","label":"Something else"}]})",
            R"({"question":"?","allow_other":true,"options":[{"key":"Other","label":"Something else"}]})",
            R"({"question":"?","timeout_seconds":1})",
            R"({"question":"?","timeout":60})",
            R"({"question":"?","request_id":"X"})",
            R"({"request_id":"NOSUCH"})",
        };
        int id = 10;
        for (const char *args : bad)
            CHECK(rig.tool(id++, "ask_human", args).get_bool("_isError"));
        CHECK(rig.asked == 1);
        McpRig note(mcp_says(R"({"status":"delivered"})"));
        CHECK(!note.tool(1, "notify_human", R"({"text":"Done"})").get_bool("_isError"));
        CHECK(note.request.get_string("op") == "notify");
        CHECK(note.tool(2, "notify_human", R"({"text":" "})").get_bool("_isError"));
    }

    TEST(mcp_a_long_question_is_pending_then_answered)
    {
        std::atomic<bool> go{false};
        McpRig rig([&](const yrun::json::Value &, yrun::CancelToken &)
                   {
                       while (!go)
                           std::this_thread::sleep_for(std::chrono::milliseconds(5));
                       return *yrun::json::Value::parse(R"({"status":"answered","selected":["approve"]})"); },
                   1);
        const auto first = rig.tool(1, "ask_human", R"({"question":"Deploy?"})");
        CHECK(first.get_string("status") == "pending");
        CHECK(!first.get_bool("approved", true));
        CHECK(!first.get_bool("_isError"));
        go = true;
        const auto second = rig.tool(2, "ask_human", "{\"request_id\":\"" + first.get_string("request_id") + "\"}");
        CHECK(second.get_bool("approved"));
        CHECK(rig.asked == 1); // the question went out once
        // Its approval is not an answer to anything else asked with its id.
        int id = 3;
        for (const char *extra : {R"("kind":"approval")", R"("options":[{"key":"a","label":"A"}])",
                                  R"("fields":[{"key":"n"}])", R"("question":"Delete?")", R"("priority":"low")"})
        {
            const auto r = rig.tool(id++, "ask_human",
                                    "{\"request_id\":\"" + first.get_string("request_id") + "\"," + extra + "}");
            CHECK(r.get_bool("_isError"));
            CHECK(!r.get_bool("approved"));
        }
    }

    TEST(mcp_a_resumed_call_cancelled_at_once_withdraws_its_question)
    {
        // The cancellation often comes before the call's thread has found the
        // question; every one must be withdrawn all the same.
        constexpr int kQuestions = static_cast<int>(yrun::McpServer::kMaxOpen);
        std::atomic<int> withdrawn{0};
        McpRig rig([&](const yrun::json::Value &, yrun::CancelToken &c)
                   {
                       while (!c.cancelled())
                           std::this_thread::sleep_for(std::chrono::milliseconds(5));
                       ++withdrawn;
                       return *yrun::json::Value::parse(R"({"status":"cancelled"})"); },
                   1);
        const auto call = [](int id, const std::string &args)
        { return "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(id) +
                 ",\"method\":\"tools/call\",\"params\":{\"name\":\"ask_human\",\"arguments\":" + args + "}}"; };
        for (int i = 1; i <= kQuestions; ++i)
            rig.server.handle_line(call(i, R"({"question":"?"})"));
        for (int i = 1; i <= kQuestions; ++i)
        {
            const auto r = rig.response(i);
            const auto pending = yrun::json::Value::parse(
                r->find("result")->find("content")->items()[0].get_string("text"));
            rig.server.handle_line(call(100 + i, "{\"request_id\":\"" + pending->get_string("request_id") + "\"}"));
            rig.server.handle_line("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":" +
                                   std::to_string(100 + i) + "}}");
        }
        for (int i = 0; i < 400 && withdrawn < kQuestions; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK(withdrawn == kQuestions);
    }

    TEST(mcp_a_cancelled_call_withdraws_the_question_silently)
    {
        std::atomic<bool> withdrawn{false};
        McpRig rig([&](const yrun::json::Value &, yrun::CancelToken &c)
                   {
                       while (!c.cancelled())
                           std::this_thread::sleep_for(std::chrono::milliseconds(5));
                       withdrawn = true;
                       return *yrun::json::Value::parse(R"({"status":"cancelled"})"); },
                   30);
        rig.server.handle_line(R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"ask_human","arguments":{"question":"?"}}})");
        while (rig.asked == 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        rig.server.handle_line(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":1}})");
        CHECK(rig.server.shutdown(5000));
        CHECK(withdrawn);
        CHECK(rig.out.empty());
    }

    TEST(piped_child_sees_the_end_of_its_input)
    {
#ifndef _WIN32
        // Two at once: neither holds the other's input open.
        yrun::os::PipedChild a, b;
        CHECK(a.start({"cat"}));
        CHECK(b.start({"/bin/cat"}));
        CHECK(a.write("one\n"));
        a.close_input();
        CHECK(a.read_all(1000) == "one\n");
        CHECK(!a.write("more"));
        b.close_input();
        CHECK(b.read_all(1000).empty());
#endif
    }
} // namespace

int main(int argc, char **argv)
{
    // PtyChild starts its helper (Windows: the console-mode probe) as this
    // executable — here the test binary — so it must answer like y-run.
    if (int rc = 0; yrun::os::run_internal_command(argc, argv, rc))
        return rc;
    if (argc == 3 && std::string(argv[1]) == "--ask-sink")
        return ask_sink(argv[2]);
    for (const auto &c : cases())
    {
        g_case = c.name;
        c.fn();
    }
    std::printf("y-run tests: %d checks, %d failure(s), %zu cases\n", g_checks, g_failures,
                cases().size());
    return g_failures == 0 ? 0 : 1;
}
