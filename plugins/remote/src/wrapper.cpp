// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// The y-run wrapper loop — see wrapper.h.
#include "wrapper.h"

#include "agent/plugin_ipc.h"
#include "agent/plugin_util.h" // base64
#include "ask_socket.h"
#include "asks.h"
#include "control.h"
#include "detect.h"
#include "files.h"
#include "json.h"
#include "output.h"
#include "profile.h"
#include "pty_child.h"
#include "screen.h"
#include "stream_client.h"
#include "common.h"
#include "platform/platform.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <regex>
#include <set>
#include <thread>

namespace yrun
{
    namespace plugin = agent::plugin;
    namespace ipc = agent::plugin::ipc;

    bool parse_mode(const std::string &s, Mode &out)
    {
        if (s == "mirror")
            out = Mode::Mirror;
        else if (s == "approve")
            out = Mode::Approve;
        else if (s == "prompt")
            out = Mode::Prompt;
        else if (s == "keys")
            out = Mode::Keys;
        else
            return false;
        return true;
    }

    const char *mode_name(Mode m)
    {
        switch (m)
        {
        case Mode::Mirror:
            return "mirror";
        case Mode::Approve:
            return "approve";
        case Mode::Prompt:
            return "prompt";
        case Mode::Keys:
            return "keys";
        }
        return "?";
    }

    namespace
    {
        // ---------------------------------------------------------------------
        // Signals (Windows: console events) → the event pipe, os::kEvent*
        // ---------------------------------------------------------------------
        int g_signal_pipe[2] = {-1, -1};

        std::string short_id(const std::string &session)
        {
            return session.substr(0, 8);
        }

        std::string join_command(const std::vector<std::string> &argv)
        {
            std::string out;
            for (const auto &a : argv)
            {
                if (!out.empty())
                    out.push_back(' ');
                const bool plain = !a.empty() &&
                                   a.find_first_of(" \t\"'\\$`") == std::string::npos;
                out += plain ? a : json::quote(a);
            }
            return out;
        }

        std::string duration_text(std::uint64_t ms)
        {
            const std::uint64_t s = ms / 1000;
            if (s < 60)
                return std::to_string(s) + "s";
            if (s < 3600)
                return std::to_string(s / 60) + "m " + std::to_string(s % 60) + "s";
            return std::to_string(s / 3600) + "h " + std::to_string((s % 3600) / 60) + "m";
        }

        std::string b64(const std::string &s)
        {
            return plugin::util::base64_encode(reinterpret_cast<const std::uint8_t *>(s.data()),
                                               s.size());
        }

        // One read of the local terminal. Stdin is polled only while this
        // much fits the program's input queue: someone pasting into a program
        // that does not read waits in their terminal, nothing is dropped.
        constexpr std::size_t kStdinChunk = 4096;

        // Why remote text was not typed when the program's input queue is
        // full (PtyChild::kMaxQueuedInput): it has not read what came before.
        constexpr const char *kInputBacklog =
            "the program has not read the input sent before (it may be busy), so nothing was typed. "
            "Try again once it responds.";

        // Between the presses of a key message ("\esc :q! \return"), at
        // least: each is its own read, so Esc then ":" is not Alt+:, and a
        // TUI does not take text plus Return as one paste.
        constexpr int kKeyGapMs = 100;
        constexpr int kRawSubmitGapMs = 150;

        // Output messages kept for the reconnect while the daemon is away:
        // the newest ones, so memory stays bounded during a long outage.
        constexpr std::size_t kMaxOfflineOutput = 256;

        // The mobile ids of this run's messages a phone's reply may name
        // (run context): the newest this many.
        constexpr std::size_t kMaxRunWires = 4096;

        // Output messages go out at least this long apart, so output keeps
        // collecting into few messages (OutputPipeline bounds each), and at
        // most kMaxOutputInFlight not yet acknowledged. The daemon stamps
        // each as it takes it, in order, a second apart at least, and the
        // phones order by that stamp: one whose upload lands on a slow node
        // holds up neither the next nor its place in the chat.
        constexpr std::uint64_t kOutputSpacingMs = 1000;
        constexpr std::size_t kMaxOutputInFlight = 4;

        // ---------------------------------------------------------------------
        // The wrapper
        // ---------------------------------------------------------------------

        enum class SendPurpose
        {
            Output,
            Snapshot,
            Status,
            StatusUpdate, // the start message re-sent in place (replace)
            Reply,
            Card,
            CardResend, // a card the phone did not confirm, uploaded again unchanged
            CardUpdate,
            Resend, // a card update or an answer the phone did not confirm, uploaded again unchanged
            Notify,
            Notice,
            Answer, // the program's own final answer (its hook), to every phone
            Result, // the screen fallback: a turn's answer, for a phone with the live screen hidden
            File,   // a file for the phone (/get); a failed send is reported back
        };

        struct PendingSend
        {
            plugin::SendTextRequest req;
            SendPurpose purpose = SendPurpose::Output;
            std::string ask_id;
            int notify_group = 0;
            int attempts = 0;
            std::uint64_t retry_at = 0; // 0 = in flight
        };

        // A message a phone must not miss, sent to a phone that has not
        // confirmed it yet (delivery/1): a card, the update that closes one,
        // or the program's final answer. Without them the phone keeps an
        // answered card open, or never shows the answer. If the phone still
        // has not confirmed it when `resend_at` comes, it goes once more: the
        // very message, by the daemon (`resend`), so a phone that has it
        // after all drops the copy. A card only while its question is still
        // open (not answered, cancelled or gone from the screen): after that
        // its update is what counts.
        struct DeliveryWatch
        {
            plugin::SendTextRequest req;
            SendPurpose purpose = SendPurpose::Card; // Card, CardUpdate, Answer or Result
            std::string ask_id;                      // a card's
            std::uint64_t resend_at = 0;
        };
        constexpr std::uint64_t kCardResendMs = 30000;

        // kCardResendMs, or YRUN_CARD_RESEND_MS (tests only: they cannot wait
        // half a minute).
        std::uint64_t card_resend_ms()
        {
            static const std::uint64_t ms = []
            {
                const char *v = std::getenv("YRUN_CARD_RESEND_MS");
                const long long n = v ? std::atoll(v) : 0;
                return n > 0 ? static_cast<std::uint64_t>(n) : kCardResendMs;
            }();
            return ms;
        }

        struct NotifyGroup
        {
            int client = -1;
            std::size_t outstanding = 0;
            std::size_t delivered = 0;
            std::uint64_t deadline = 0;
        };

        // The phone message a screen snapshot keeps up to date (`replace`),
        // per session. It is closed — the next snapshot starts a new message
        // at the bottom of the chat — as soon as anything else is sent to or
        // received from that session.
        struct LiveSnapshot
        {
            bool open = false;
            std::string op;           // message_id of the first send (the replace target)
            std::string text;         // what it shows now
            bool tagged_live = false; // its screen tag still says live
        };

        // What a phone with the live screen hidden was last sent as the answer
        // to a turn (the screen fallback). Sent once, never updated: the screen
        // is a view, and scrolling it must not rewrite an answer.
        struct TurnResult
        {
            std::uint64_t turn = 0;
            std::string text;
        };

        // A guessed answer that was typed: if the same prompt is still on the
        // screen a moment later, say so (the profile's keys may not fit).
        struct PendingVerify
        {
            std::string ask_id;
            std::string session;
            std::uint64_t prompt_gen = 0;
            std::uint64_t at = 0;
            std::uint64_t screen_gen = 0; // the screen when the answer was typed
        };

        // A yes/no answer typed into a terminal that reads single keys. Some
        // programs act on the key; a line editor (readline, Node's prompts)
        // shows it and waits for Enter. If the key is all that was added to
        // the question's row a moment later, Enter follows.
        struct PendingSubmit
        {
            std::string row; // the question and the key, without spaces
            std::uint64_t at = 0;
        };
        constexpr std::uint64_t kEchoedAnswerMs = 400;

        std::string without_spaces(std::string s)
        {
            s.erase(std::remove(s.begin(), s.end(), ' '), s.end());
            return s;
        }

        // A guessed card's "Other": its text option was picked, and the
        // answer waits to be typed until the program shows that option's
        // field (or `at` passes) — the field of that question: `prompt` is
        // the card's prompt as it was when the option was picked. Not before
        // `ready`, when the keys that pick it have been read: the arrow keys
        // select the option before the Enter that opens its field, and text
        // in one read with that Enter is lost.
        struct PendingText
        {
            std::string ask_id;
            std::uint64_t ready = 0;
            std::uint64_t at = 0;
            DetectedPrompt prompt;
        };

        // `now` is the question of `card` with the same text option: the same
        // form, tab, question and options, the text option's label aside (what is
        // typed into its field replaces it).
        bool same_question(const DetectedPrompt &now, const DetectedPrompt &card)
        {
            if (now.kind != card.kind || now.form != card.form || now.active_tab != card.active_tab ||
                now.question != card.question || now.text_option != card.text_option ||
                now.labels.size() != card.labels.size())
                return false;
            for (std::size_t i = 0; i < now.labels.size(); ++i)
            {
                if (static_cast<int>(i) != card.text_option && now.labels[i] != card.labels[i])
                    return false;
            }
            return true;
        }

        // How long a picked text option may take to open its field.
        constexpr std::uint64_t kTextFieldWaitMs = 3000;

        // A prompt on the screen counts as changed (or gone) only once the
        // new state has held this long. A program that redraws its whole
        // dialog (Ink, every second while Claude counts down "auto-continue
        // in Ns") without synchronized output can be caught mid-frame, when
        // the dialog is half drawn: that must not withdraw its card and raise
        // a new one, which made an answer to the open card "cancelled".
        constexpr std::uint64_t kPromptSettleMs = 250;

        // A program's terminal mode is read this long after its last output,
        // and at most this often (see detect()).
        constexpr std::uint64_t kModeSettleMs = 100;

        // A password prompt is told by the terminal's mode, not by the program
        // having gone quiet: its card need not wait for asks.idle_ms.
        constexpr int kSecretIdleMs = 500;

        // A change of the prompt on the screen, waiting to settle.
        struct PromptChange
        {
            std::string sig;
            std::optional<DetectedPrompt> prompt;
            std::uint64_t since = 0;
        };

        // An answer to a guessed card that came while the screen was
        // changing: nothing is typed until the change settles (a frame half
        // drawn, mended — or another prompt, which the answer was not for).
        struct HeldAnswer
        {
            std::string ask_id;
            std::string session;
            std::uint64_t until = 0; // the screen never settled: given up
        };

        // How long an answer is held at most. Longer than a settle, and than
        // the wait for a synchronized frame (detect()).
        constexpr std::uint64_t kHoldAnswerMs = 1500;

        // The ask/1 "client" of a one-off run: its result goes to stdout.
        constexpr int kOnceClient = -2;

        struct SessionStream
        {
            std::uint64_t epoch = 0;
            std::uint64_t next_seq = 0;
            std::set<std::uint64_t> missing;
            std::string paused; // reason; "" = accepting input
            std::deque<std::string> seen;
        };

        class Wrapper
        {
        public:
            explicit Wrapper(RunOptions opts) : opts_(std::move(opts)) {}
            int run();

        private:
            // setup / teardown
            int setup();
            void teardown(const char *why);
            bool write_launch_files(const std::string &self,
                                    std::vector<std::pair<std::string, std::string>> *paths, std::string *err);
            void remove_launch_files();
            bool connect_stream(bool first);

            // loop pieces
            void on_stream_events();
            void on_deliver(const plugin::DeliverEvent &d);
            void on_send_ack(std::uint64_t corr, const plugin::SendTextAck &a);
            void resend_unconfirmed(std::uint64_t now);
            void on_stream_closed();
            void on_pty_readable();
            void on_stdin_readable();
            void on_signal_byte(int sig);
            void on_ask_request(const AskServer::Request &r);
            void on_ask_client_gone(int client);
            void respond(int client, const json::Value &response);
            bool client_alive(int client) const;
            Ask &post_ask(Ask a);
            void replace_subject_asks(const std::string &subject);
            void timers();
            // A time when timers() has something to do: each step that waits
            // for one says so, and the loop sleeps until the earliest. Only a
            // time still ahead — one already past would be a busy loop.
            void wake_at(std::uint64_t t)
            {
                if (t != 0 && (timer_at_ == 0 || t < timer_at_))
                    timer_at_ = t;
            }

            // screen
            void after_screen_update(std::uint64_t now);
            void update_screen_state(std::uint64_t now);
            void snapshots(std::uint64_t now, bool force, bool live = true);
            void snapshot_to(const std::string &session, const std::string &text, bool live);
            std::string snapshot_text() const;
            bool screen_shown(const std::string &session) const;
            void close_snapshots();
            void finish_snapshots();
            void begin_turn(bool prompt = false);
            void results(std::uint64_t now, bool final);
            plugin::Attachment screen_tag(bool live) const;
            std::vector<std::string> screen_view(std::size_t max_rows, bool grid = false) const;

            // guessed prompts
            void detect(std::uint64_t now);
            void track_questions(std::optional<DetectedPrompt> &p, std::uint64_t now);
            DetectedPrompt question_prompt() const;
            void raise_heuristic();
            void withdraw_heuristic(const std::string &note, bool quiet = false);
            void withdraw_in_form(const std::string &note, const std::string &form, std::uint64_t now);
            void tell_quiet_withdrawals();
            void apply_heuristic(const plugin::DeliverEvent &d, Ask &a, bool may_hold = true);
            void apply_question(const plugin::DeliverEvent &d, Ask &a);
            void apply_held_answer(std::uint64_t now);
            void type_pending_text(std::uint64_t now);
            void reject_pending_text(const std::string &problem);
            void prompt_notice(std::uint64_t now);

            // commands
            void handle_command(const plugin::DeliverEvent &d, const Command &c,
                                const std::vector<const plugin::Attachment *> &files = {});
            void do_answer(const plugin::DeliverEvent &d, const Command &c);
            void do_put(const plugin::DeliverEvent &d, const Command &c,
                        const std::vector<const plugin::Attachment *> &files);
            void do_get(const plugin::DeliverEvent &d, const Command &c);
            // "" when `text` may be typed as a prompt; otherwise why not.
            std::string text_problem(const std::string &text) const;
            // "" when the input may go to this run; otherwise why not.
            std::string run_context_problem(const plugin::DeliverEvent &d, const Command &c) const;
            bool mode_allows(CommandKind k, std::string *why) const;
            bool write_input(const std::string &session, const std::string &text, bool raw_keys);
            std::string menu_open_problem();
            // Why text was not typed into hidden input, and how to answer it.
            std::string hidden_input_problem();
            HiddenInput hidden_input() const;
            std::optional<DetectedPrompt> prompt_on_screen(HiddenInput hidden) const;
            void submit_echoed_answer(std::uint64_t now);

            // sending
            // An output message may go now (see kOutputSpacingMs); when not,
            // `wake` gets the time it may (0: when an ack frees a place).
            bool output_may_send(std::uint64_t now, std::uint64_t *wake) const;
            // See send(): true when `op` is still queued here and took the edit.
            bool merge_into_pending(const std::string &session, const std::string &op, const std::string &text,
                                    const std::vector<plugin::Attachment> &attachments);
            // Wait (handling only the daemon's frames) until it may, at most
            // until `until`: the last output before the run ends.
            void await_output_turn(std::uint64_t until);
            std::string send(const std::string &session, const std::string &text,
                             SendPurpose purpose, bool push,
                             std::vector<plugin::Attachment> attachments = {},
                             const std::string &replace = {}, const std::string &ask_id = {},
                             int notify_group = 0);
            void flush_send(std::uint64_t corr);
            void reply(const plugin::DeliverEvent &d, const std::string &text);
            void broadcast(const std::string &text, SendPurpose purpose, bool push,
                           std::vector<plugin::Attachment> attachments = {});
            // Every session's card, or only `session`'s.
            void update_cards(Ask &a, const std::string &session = {});
            void finish_ask(Ask &a);
            void dismiss_asks(const std::string &session, SendPurpose purpose);

            // pieces of text
            std::string status_text(const char *state) const;
            json::Value status_json(const char *state) const;
            // "card" (an ask is open), "input" (the screen suggests the
            // program waits for input, without a card) or "".
            std::string waiting_state() const;
            // While a card is open: "api" when any is exact, else "heuristic".
            std::string card_origin() const;
            // The shell's idle prompt for the status bar (line_output.
            // prompt_in_status), or "".
            std::string status_prompt() const;
            std::vector<plugin::Attachment> status_attachments(const char *state) const;
            json::Value commands_json() const;
            std::string help_text() const;
            void audit(const std::string &session, const char *action, const char *outcome,
                       const std::string &reason = {});

            RunOptions opts_;
            Profile profile_;
            std::string agent_; // name
            std::string run_;   // run handle
            std::string command_text_;
            std::uint64_t started_ms_ = 0;

            StreamClient stream_;
            bool online_ = false;
            std::uint64_t reconnect_at_ = 0;
            int reconnect_backoff_ms_ = 1000;
            std::uint64_t heartbeat_at_ = 0;
            std::vector<std::string> granted_;

            PtyChild child_;
            bool have_child_ = false;
            // Every terminal side of the PTY is closed while the child runs
            // on (`nohup`): Linux then reports HUP on the master for good, so
            // it is read at the loop's pace instead of polled.
            bool pty_closed_ = false;
            std::optional<int> exit_code_;
            std::unique_ptr<OutputPipeline> output_;
            os::LocalTerminal raw_;
            bool local_tty_ = false;
            bool mirror_local_ = false;
            std::uint64_t local_active_until_ = 0;
            std::uint64_t kill_escalate_at_ = 0;
            std::vector<std::regex> notice_res_;
            std::string notice_key_;       // the row the last notice was about
            std::uint64_t notice_gen_ = 0; // the screen it was last checked on

            // The screen model, and whether the phone sees it as snapshots
            // (screen state) or as mirrored lines.
            std::unique_ptr<Screen> screen_;
            std::string render_ = "line"; // line | screen | auto
            bool screen_state_ = false;
            std::uint64_t screen_gen_seen_ = 0;
            std::uint64_t screen_changed_ms_ = 0;
            std::uint64_t upward_seen_ = 0;
            std::deque<std::uint64_t> upward_times_;
            std::uint64_t redraw_until_ = 0; // auto: in-place redraws hold screen state
            std::map<std::string, LiveSnapshot> live_;
            // Per session: does that phone see the live screen? Unset = the
            // profile's live_screen; /screen [show|hide] sets it.
            std::map<std::string, bool> screen_shown_;
            // Instead of it, the answer to each turn (input that went to the
            // program), sent once the screen settles.
            std::uint64_t turn_ = 0;        // 0 = no input yet
            std::uint64_t prompt_turn_ = 0; // the latest turn that submitted something
            std::uint64_t result_gen_ = 0;  // screen generation last turned into a result
            std::map<std::string, TurnResult> results_;
            std::optional<std::regex> result_input_;
            std::optional<std::regex> result_echo_;
            // The program hands over its own answers (the profile's launch
            // hook, or a first `answer` request): the screen fallback is off.
            AskSteps steps_; // its hooks' (Antigravity)
            bool hook_answers_ = false;
            std::uint64_t sync_since_ = 0; // a synchronized update began (detect waits)
            // The profile's launch files (a hook settings file, an extension),
            // in a private directory that lives as long as the run.
            std::string launch_dir_;
            std::vector<std::string> launch_files_, launch_subdirs_;
            // An answer came: no snapshot until the next input (or /screen
            // show), so the answer stays the last thing in the chat.
            bool snapshots_held_ = false;
            std::uint64_t snapshot_gen_ = 0;   // screen generation last sent
            std::uint64_t snapshot_at_ = 0;    // when
            std::uint64_t snapshot_dirty_ = 0; // first change since then
            // After input from the phone (or the computer's Enter), the
            // next snapshot shows the program's reaction as soon as it
            // settles, not on the interval: armed by begin_turn(), with the
            // first change after it.
            bool snapshot_soon_ = false;
            std::uint64_t soon_dirty_ = 0;

            // Guessed prompts: a generation per distinct prompt on the screen.
            std::optional<DetectedPrompt> prompt_;
            std::optional<PromptChange> prompt_change_; // see kPromptSettleMs
            std::string prompt_sig_;
            std::uint64_t prompt_gen_ = 0;
            std::uint64_t prompt_since_ = 0;
            std::uint64_t carded_gen_ = 0;
            std::uint64_t detected_screen_gen_ = 0;
            HiddenInput hidden_ = HiddenInput::No; // as detect() last read it
            std::uint64_t hidden_read_ms_ = 0;
            // Someone tried to answer hidden input that has no card (nothing
            // on the screen reads like its question): it gets one.
            bool secret_wanted_ = false;
            // Questions printed above the program's input box (a "questions"
            // prompt): a card for each in turn, then one message with all the
            // answers. Kept while something else is on the screen.
            struct OpenQuestions
            {
                DetectedPrompt prompt;
                std::size_t next = 0;  // the question to ask now
                std::string message;   // the answers so far
                bool answered = false; // the message was typed
                std::uint64_t gone_since = 0;
            };
            std::optional<OpenQuestions> questions_;
            // Cards withdrawn while their multi-question form stays on the
            // screen (another of its questions, a tab switch): the phone is
            // not told — the apps drop a pending guessed card when a newer one
            // of the run arrives. Told after all if the screen settles on
            // something else (quiet_until_).
            std::vector<std::string> quiet_withdrawn_;
            std::string quiet_form_;
            std::uint64_t quiet_until_ = 0;
            std::optional<PendingVerify> verify_;
            std::optional<PendingSubmit> pending_submit_;
            std::optional<PendingText> pending_text_;
            std::optional<HeldAnswer> held_answer_;

            bool once_ = false;
            int once_exit_ = 0;
            bool once_done_ = false;
            bool keep_asks_ = false;  // sending a notify that leaves open cards alone
            bool lease_held_ = false; // the last register was refused: the name is running

            // The run's start message per session; re-sent in place when the
            // status it carries changes (what it waits on, and a card's origin).
            std::map<std::string, std::string> status_op_;
            std::string status_key_;

            AskRegistry asks_;
            AskServer server_;
            int wake_[2] = {-1, -1};

            std::map<std::uint64_t, PendingSend> sends_;
            std::map<std::string, DeliveryWatch> delivery_watch_; // by the send's message_id
            std::vector<std::string> offline_expired_;            // asks whose cards must still close
            std::uint64_t output_next_ms_ = 0;                    // see kOutputSpacingMs
            std::size_t offline_dropped_ = 0;                     // Output sends dropped while offline
            std::uint64_t op_counter_ = 0;
            std::set<std::string> run_wires_;        // mobile ids this run sent (reply context)...
            std::deque<std::string> run_wire_order_; // ...the newest kMaxRunWires of them
            std::set<std::string> shown_;            // sessions that have received a message of this run
            std::uint64_t started_unix_ = 0;
            std::map<int, NotifyGroup> notify_groups_;
            int next_notify_group_ = 1;
            std::map<std::string, SessionStream> streams_;

            LineLog audit_;
            bool stopping_ = false;
            std::uint64_t timer_at_ = 0; // see wake_at()
        };

        // -----------------------------------------------------------------
        // Setup
        // -----------------------------------------------------------------

        int Wrapper::setup()
        {
            agent_ = opts_.name;
            run_ = "r-" + random_code(6);
            started_ms_ = mono_ms();
            started_unix_ = unix_now();
            command_text_ = join_command(opts_.command);

            std::string err;
            std::vector<std::string> searched;
            auto prof = load_profile(opts_.profile, &err, &searched);
            if (!prof)
            {
                std::fprintf(stderr, "y-run: %s\n", err.c_str());
                return 64;
            }
            profile_ = *prof;
            if (opts_.message_bytes)
                profile_.limits.message_bytes = std::max<std::size_t>(256, opts_.message_bytes);
            if (opts_.prompt_budget_bytes)
                profile_.limits.prompt_budget_bytes = opts_.prompt_budget_bytes;
            if (opts_.messages_per_minute > 0)
                profile_.limits.messages_per_minute = opts_.messages_per_minute;
            for (const auto &r : opts_.redact)
            {
                try
                {
                    std::regex test(r);
                }
                catch (const std::regex_error &)
                {
                    std::fprintf(stderr, "y-run: --redact is not a valid regex: %s\n", r.c_str());
                    return 64;
                }
                profile_.redact.push_back(r);
            }
            for (const auto &p : profile_.prompt_patterns)
                notice_res_.emplace_back(p);
            if (!profile_.result.input_row.empty())
                result_input_.emplace(profile_.result.input_row);
            if (!profile_.result.echo_row.empty())
                result_echo_.emplace(profile_.result.echo_row);
            // --render overrides the profile's choice.
            render_ = opts_.render.empty() ? profile_.render : opts_.render;

            once_ = !opts_.once_request.empty();
            have_child_ = !opts_.no_child && !once_;
            local_tty_ = have_child_ && !opts_.headless && os::stdin_is_terminal();
            mirror_local_ = have_child_ && !opts_.headless;

            const std::string state = state_dir();
            const std::string sep(1, os::path_separator());
            diag().open(state + sep + agent_ + ".log", !mirror_local_ && !once_);
            audit_.open(state + sep + agent_ + ".audit.jsonl", false);
            logf("start agent=%s run=%s mode=%s profile=%s@%s (%s) command=%s",
                 agent_.c_str(), run_.c_str(), mode_name(opts_.mode), profile_.name.c_str(),
                 profile_.version.c_str(), profile_.source.c_str(), command_text_.c_str());

            if (!os::make_event_pipe(wake_) || !os::make_event_pipe(g_signal_pipe))
            {
                std::fprintf(stderr, "y-run: pipe: %s\n", std::strerror(errno));
                return 5;
            }
            os::forward_events(g_signal_pipe[1]);

            if (!connect_stream(true))
            {
                const bool no_session = granted_.empty() && online_;
                if (once_)
                {
                    auto v = json::Value::object();
                    v.set("status", no_session ? "no_session" : "unavailable");
                    v.set("error", no_session ? "none of the sessions could be granted to agent '" + agent_ + "'"
                                              : "agent '" + agent_ + "' could not register with yagentd");
                    if (lease_held_)
                        v.set("reason", "name_in_use"); // `y-run mcp` tries another name
                    std::printf("%s\n", v.dump().c_str());
                    std::fflush(stdout);
                }
                return no_session ? kExitNoSession : kExitUnavailable;
            }

            // A one-off run has no socket: it serves its one request only.
            if (!once_ && !server_.listen(agent_socket_path(agent_), &err))
            {
                std::fprintf(stderr, "y-run: %s\n", err.c_str());
                logf("cannot start: %s", err.c_str());
                stream_.close(true);
                return 5;
            }

            output_ = std::make_unique<OutputPipeline>(profile_, agent_);
            if (once_)
            {
                audit("", "start", "ok", "one-off");
                return 0;
            }

            // The scope line: what this run lets the phone do, in plain words.
            std::string sessions;
            for (const auto &s : granted_)
                sessions += (sessions.empty() ? "" : ", ") + short_id(s);
            std::fprintf(stderr, "y-run: agent '%s' ready (run %s).\n"
                                 "  Mode: %s | Profile: %s %s\n"
                                 "  Connected sessions: %s\n",
                         agent_.c_str(), run_.c_str(), mode_name(opts_.mode),
                         profile_.name.c_str(), profile_.version.c_str(), sessions.c_str());
            if (have_child_ && (opts_.mode == Mode::Prompt || opts_.mode == Mode::Keys))
            {
                std::fprintf(stderr,
                             "y-run: these phones can send text and commands to `%s`.\n"
                             "y-run: a shell or an agent with shell access can execute commands as %s.\n",
                             command_text_.c_str(), os::user_name().c_str());
            }
            else if (have_child_)
            {
                std::fprintf(stderr, "y-run: phones in those sessions can %s.\n",
                             opts_.mode == Mode::Mirror ? "watch the output"
                                                        : "watch output, answer questions and interrupt the program");
            }
            std::fprintf(stderr, "y-run: diagnostic log: %s\n", diag().path().c_str());

            if (have_child_)
            {
                os::TermSize ws{};
                if (local_tty_ && raw_.size(ws) && ws.cols > 0)
                {
                }
                else
                {
                    ws.cols = opts_.cols > 0 ? opts_.cols : 120;
                    ws.rows = opts_.rows > 0 ? opts_.rows : 40;
                }
                // The screen model sees what the terminal shows. It answers the
                // program's terminal queries only when no local terminal can
                // (one side answers, never both).
                screen_ = std::make_unique<Screen>(ws.cols, ws.rows);
                output_->set_cols(ws.cols);
                output_->set_rendered(os::pty_renders_output(), ws.rows);
                screen_->set_answer_queries(!(local_tty_ && os::stdout_is_terminal()));
                std::vector<std::pair<std::string, std::string>> env = {
                    {"YRUN_SOCKET", server_.path()},
                    {"YRUN_AGENT", agent_},
                    {"YRUN_RUN", run_},
                };
                // The program's own hooks call back with `"$YRUN_BIN" hook`
                // (or "{y-run}" in the profile's launch arguments).
                const std::string self = self_exe_path();
                if (!self.empty())
                    env.emplace_back("YRUN_BIN", self);
                // The profile's launch rule wires them in (Claude Code: Stop
                // hooks in --settings), after the program name, including
                // when it is the command of a supported wrapper.
                std::vector<std::string> argv = opts_.command;
                const auto launch_index = launch_program_index(profile_.launch, argv);
                if (launch_index)
                {
                    // Files first: arguments and variables may name them.
                    std::vector<std::pair<std::string, std::string>> files;
                    if (!profile_.launch.files.empty() && !write_launch_files(self, &files, &err))
                    {
                        std::fprintf(stderr, "y-run: %s\n", err.c_str());
                        teardown("launch files failed");
                        return 5;
                    }
                    const auto extra = launch_args(profile_.launch, self, files);
                    argv.insert(argv.begin() + static_cast<std::ptrdiff_t>(*launch_index + 1),
                                extra.begin(), extra.end());
                    for (const auto &[name, value] : profile_.launch.env)
                        env.emplace_back(name, launch_text(value, self, files));
                    hook_answers_ = profile_.launch.hook;
                    logf("launch: %zu argument(s), %zu variable(s), %zu file(s) for %s%s",
                         profile_.launch.args.size(), profile_.launch.env.size(), profile_.launch.files.size(),
                         argv[*launch_index].c_str(), hook_answers_ ? "; its answers come from its own hook" : "");
                }
                else if (!profile_.launch.program.empty())
                    logf("launch rule for %s was not applied; invoke it directly or through env, npx, or python -m",
                         profile_.launch.program.c_str());
                child_.trust_raw_console(profile_.raw_console_programs);
                if (!child_.spawn(argv, ws, env, &err))
                {
                    std::fprintf(stderr, "y-run: %s\n", err.c_str());
                    teardown("spawn failed");
                    return 5;
                }
                // Without raw mode there is nothing to read typed input from
                // on Windows (macOS/Linux read standard input either way).
                if (local_tty_ && !raw_.enter_raw(g_signal_pipe[1]) && raw_.input_fd() < 0)
                    local_tty_ = false;
            }
            agent::plugin::util::set_env("YRUN_SOCKET", server_.path());
            agent::plugin::util::set_env("YRUN_RUN", run_);

            for (const auto &s : granted_)
                status_op_[s] = send(s, status_text("started"), SendPurpose::Status, /*push*/ false,
                                     status_attachments("running"));
            audit("", "start", "ok");
            return 0;
        }

        // The profile's launch files, each 0600 in a fresh 0700 directory
        // under the runtime directory. `paths` gets KEY → path for every file
        // before any is written, so a file may name another.
        bool Wrapper::write_launch_files(const std::string &self,
                                         std::vector<std::pair<std::string, std::string>> *paths, std::string *err)
        {
            const std::string dir = os::make_temp_dir(runtime_dir(), "launch-");
            if (dir.empty())
            {
                *err = "cannot create a directory for the profile's launch files: " + std::string(std::strerror(errno));
                return false;
            }
            launch_dir_ = dir;
            const std::string sep(1, os::path_separator());
            paths->emplace_back("", dir); // {launch-dir}: a file may be in a folder of it
            for (const auto &f : profile_.launch.files)
                paths->emplace_back(f.key, dir + sep + f.name);
            for (const auto &f : profile_.launch.files)
            {
                const std::string path = dir + sep + f.name;
                if (const auto slash = f.name.find('/'); slash != std::string::npos)
                {
                    const std::string sub = dir + sep + f.name.substr(0, slash);
                    if (std::find(launch_subdirs_.begin(), launch_subdirs_.end(), sub) == launch_subdirs_.end())
                    {
                        if (!agent::plugin::util::make_private_dir(sub))
                        {
                            *err = "cannot create " + sub + ": " + std::strerror(errno);
                            return false;
                        }
                        launch_subdirs_.push_back(sub);
                    }
                }
                const std::string text = launch_text(f.content, self, *paths);
                int error = 0;
                const os::NewFile made = os::write_new_file(path, text, /*private_file*/ true, &error);
                if (made == os::NewFile::Created)
                {
                    launch_files_.push_back(path);
                    continue;
                }
                *err = "cannot write " + path + ": " + std::strerror(made == os::NewFile::Exists ? EEXIST : error);
                return false;
            }
            return true;
        }

        void Wrapper::remove_launch_files()
        {
            for (const auto &f : launch_files_)
                os::remove_file(f);
            launch_files_.clear();
            for (const auto &d : launch_subdirs_)
                os::remove_dir(d);
            launch_subdirs_.clear();
            if (!launch_dir_.empty())
                os::remove_dir(launch_dir_);
            launch_dir_.clear();
        }

        bool Wrapper::connect_stream(bool first)
        {
            StreamConfig cfg;
            cfg.socket_path = opts_.plugin_socket;
            cfg.plugin_id = std::string(plugin::kStreamPluginIdPrefix) + agent_;
            cfg.token = opts_.token;
            cfg.sessions = opts_.sessions;
            cfg.description = have_child_ ? "y-run: " + command_text_ + " (" + mode_name(opts_.mode) + ")"
                                          : std::string("y-run: asks and notices");
            auto out = stream_.connect(cfg, wake_[1]);
            lease_held_ = !out.ok && out.lease_held;
            if (!out.ok)
            {
                if (first)
                {
                    if (out.incompatible)
                        std::fprintf(stderr, "y-run: yagentd does not support remote control (stream/1). "
                                             "Upgrade Y Agent and restart its daemon.\n");
                    else if (out.lease_held)
                        std::fprintf(stderr, "y-run: agent '%s' is already running. "
                                             "Choose another --name or stop the existing run.\n",
                                     agent_.c_str());
                    else
                        std::fprintf(stderr, "y-run: %s\n", out.error.c_str());
                    if (out.error.find("no requested session") != std::string::npos)
                    {
                        online_ = true; // reached the daemon; nothing grantable → exit 3
                        granted_.clear();
                    }
                }
                logf("register failed: %s", out.error.c_str());
                // Y Agent was installed anew, or the agent forgotten: the
                // next run of this name gets a new token and this one's is
                // void. It must not keep that run from starting.
                if (!first && out.refused && server_.listen_fd() >= 0)
                {
                    logf("the daemon does not accept this run any more: its name is free for another run");
                    server_.close_all();
                }
                return false;
            }
            if (std::string err; !first && !once_ && server_.listen_fd() < 0 &&
                                 !server_.listen(agent_socket_path(agent_), &err))
                logf("local requests are off: %s", err.c_str());
            granted_.clear();
            for (const auto &s : out.ack.stream_sessions)
            {
                granted_.push_back(s.session_id);
                auto &st = streams_[s.session_id];
                if (st.epoch != 0 && st.epoch != s.stream_epoch)
                {
                    // The daemon lost the stream (restart): input pauses until
                    // the phone confirms with /resume.
                    st.paused = "the delivery stream restarted";
                    st.missing.clear();
                }
                if (st.epoch != s.stream_epoch)
                {
                    st.epoch = s.stream_epoch;
                    st.next_seq = s.next_seq;
                }
            }
            for (const auto &r : out.ack.stream_rejected)
            {
                std::fprintf(stderr, "y-run: session %s not granted: %s\n",
                             short_id(r.session_id).c_str(), r.reason.c_str());
                logf("session %s not granted: %s", short_id(r.session_id).c_str(), r.reason.c_str());
            }
            online_ = true;
            reconnect_backoff_ms_ = 1000;
            heartbeat_at_ = mono_ms() + 15000;
            logf("registered: %zu session(s) granted", granted_.size());
            if (offline_dropped_ > 0)
            {
                logf("%zu output message(s) dropped while offline (the newest %zu are sent)",
                     offline_dropped_, kMaxOfflineOutput);
                offline_dropped_ = 0;
            }
            return !granted_.empty();
        }

        void Wrapper::teardown(const char *why)
        {
            raw_.restore();
            logf("stopping: %s", why);
            reject_pending_text("the agent stopped");
            // Nothing old survives a wrapper exit: every waiting caller hears
            // "cancelled", and every open card is dismissed — it closes as
            // expired, which the apps remove.
            for (Ask *a : asks_.pending())
            {
                a->state = AskState::Cancelled;
                if (client_alive(a->requester))
                    respond(a->requester, ask_result(*a));
                a->requester = -1;
                a->state = AskState::Expired;
                a->outcome_note = "the agent stopped";
                update_cards(*a);
            }
            for (auto &[id, g] : notify_groups_)
            {
                auto r = json::Value::object();
                r.set("status", g.delivered ? "delivered" : "unavailable");
                respond(g.client, r);
            }
            notify_groups_.clear();
            server_.close_all();
            if (online_)
            {
                // Best effort: give in-flight sends a moment to be acked.
                const std::uint64_t until = mono_ms() + 1500;
                while (!sends_.empty() && mono_ms() < until && stream_.connected())
                {
                    ipc::PollFd pfd{wake_[0], ipc::kPollIn, 0};
                    if (ipc::poll_sockets(&pfd, 1, 100) > 0)
                    {
                        os::drain_events(wake_[0]);
                        on_stream_events();
                    }
                }
            }
            stream_.close(true);
            remove_launch_files();
            audit("", "stop", "ok", why);
        }

        // -----------------------------------------------------------------
        // Sending
        // -----------------------------------------------------------------

        std::string Wrapper::send(const std::string &session, const std::string &text,
                                  SendPurpose purpose, bool push,
                                  std::vector<plugin::Attachment> attachments,
                                  const std::string &replace, const std::string &ask_id,
                                  int notify_group)
        {
            // Only the turn's final answer ends the live snapshot (and the
            // program exiting, close_snapshots): the next snapshot starts a
            // new message under it. Anything else lands under the live
            // screen, which goes on updating in place.
            if (purpose == SendPurpose::Answer || purpose == SendPurpose::Result)
                live_[session].open = false;
            dismiss_asks(session, purpose);
            // An edit of a message still waiting to be sent (its first try
            // failed, or the daemon is away): that message goes out as
            // edited. Sent apart, the edit would find nothing to replace and
            // the old text would win (a resolved card would come back open).
            if (!replace.empty() && merge_into_pending(session, replace, text, attachments))
                return replace;
            PendingSend p;
            p.req.session_id = session;
            p.req.message_id = run_ + "-" + std::to_string(++op_counter_);
            p.req.text = text;
            p.req.suppress_push = !push;
            p.req.attachments = std::move(attachments);
            p.req.replace = replace;
            p.purpose = purpose;
            p.ask_id = ask_id;
            p.notify_group = notify_group;
            if (purpose == SendPurpose::Output)
                output_next_ms_ = mono_ms() + kOutputSpacingMs;
            if (!online_ && purpose == SendPurpose::Output)
            {
                // Offline: drop the oldest queued output (kMaxOfflineOutput).
                std::size_t queued = 0;
                for (const auto &[c, q] : sends_)
                    queued += q.purpose == SendPurpose::Output ? 1 : 0;
                for (auto it = sends_.begin(); queued >= kMaxOfflineOutput && it != sends_.end();)
                {
                    if (it->second.purpose != SendPurpose::Output)
                    {
                        ++it;
                        continue;
                    }
                    it = sends_.erase(it);
                    --queued;
                    ++offline_dropped_;
                }
            }
            const std::uint64_t corr = stream_.next_correlation();
            const std::string op = p.req.message_id;
            sends_[corr] = std::move(p);
            flush_send(corr);
            return op;
        }

        void Wrapper::flush_send(std::uint64_t corr)
        {
            auto it = sends_.find(corr);
            if (it == sends_.end())
                return;
            if (!online_)
            {
                it->second.retry_at = mono_ms() + 1000; // after reconnect
                return;
            }
            plugin::Frame f;
            f.kind = plugin::Kind::SendText;
            f.correlation_id = corr;
            f.payload = it->second.req;
            ++it->second.attempts;
            it->second.retry_at = 0;
            if (!stream_.send(f))
                it->second.retry_at = mono_ms() + 1000;
        }

        bool Wrapper::merge_into_pending(const std::string &session, const std::string &op, const std::string &text,
                                         const std::vector<plugin::Attachment> &attachments)
        {
            for (auto &[corr, p] : sends_)
            {
                if (p.req.session_id != session || p.req.message_id != op || p.retry_at == 0)
                    continue; // only one not in flight: the daemon has not seen it
                p.req.text = text;
                p.req.attachments = attachments;
                return true;
            }
            return false;
        }

        bool Wrapper::output_may_send(std::uint64_t now, std::uint64_t *wake) const
        {
            *wake = 0;
            std::size_t in_flight = 0;
            for (const auto &[corr, p] : sends_)
                in_flight += p.purpose == SendPurpose::Output ? 1 : 0;
            if (in_flight >= kMaxOutputInFlight)
                return false; // an ack (or failure) wakes the loop
            if (now < output_next_ms_)
            {
                *wake = output_next_ms_;
                return false;
            }
            return true;
        }

        void Wrapper::await_output_turn(std::uint64_t until)
        {
            for (std::uint64_t now = mono_ms(); now < until && online_ && stream_.connected(); now = mono_ms())
            {
                std::uint64_t wake = 0;
                if (output_may_send(now, &wake))
                    return;
                const std::uint64_t next = std::min(until, wake ? wake : now + 100);
                ipc::PollFd pfd{wake_[0], ipc::kPollIn, 0};
                if (ipc::poll_sockets(&pfd, 1, static_cast<int>(std::max<std::uint64_t>(1, next - now))) > 0)
                {
                    os::drain_events(wake_[0]);
                    on_stream_events();
                }
            }
        }

        void Wrapper::resend_unconfirmed(std::uint64_t now)
        {
            for (auto it = delivery_watch_.begin(); it != delivery_watch_.end();)
            {
                const DeliveryWatch &w = it->second;
                const bool card = w.purpose == SendPurpose::Card;
                const Ask *ask = card ? asks_.find(w.ask_id) : nullptr;
                // A card answered, cancelled, expired or withdrawn: its update
                // is watched instead.
                if ((card && (!ask || ask->state != AskState::Pending)) ||
                    std::find(granted_.begin(), granted_.end(), w.req.session_id) == granted_.end())
                {
                    it = delivery_watch_.erase(it);
                    continue;
                }
                if (now < w.resend_at || !online_)
                {
                    if (online_)
                        wake_at(w.resend_at);
                    ++it;
                    continue;
                }
                // Once, and not through send(): it is the same message in
                // the same place, so nothing about the chat changes.
                PendingSend p;
                p.req = std::move(it->second.req);
                p.req.resend = true;
                p.purpose = card ? SendPurpose::CardResend : SendPurpose::Resend;
                p.ask_id = w.ask_id;
                const char *what = card ? "card" : w.purpose == SendPurpose::CardUpdate ? "card update"
                                                                                        : "answer";
                logf("%s %s not confirmed by %s in %llu s: sending it again", what, p.req.message_id.c_str(),
                     short_id(p.req.session_id).c_str(), static_cast<unsigned long long>(card_resend_ms() / 1000));
                it = delivery_watch_.erase(it);
                const std::uint64_t corr = stream_.next_correlation();
                sends_[corr] = std::move(p);
                flush_send(corr);
            }
        }

        void Wrapper::reply(const plugin::DeliverEvent &d, const std::string &text)
        {
            send(d.session_id, text, SendPurpose::Reply, /*push*/ false);
        }

        void Wrapper::broadcast(const std::string &text, SendPurpose purpose, bool push,
                                std::vector<plugin::Attachment> attachments)
        {
            for (const auto &s : granted_)
                send(s, text, purpose, push, attachments);
        }

        void Wrapper::on_send_ack(std::uint64_t corr, const plugin::SendTextAck &a)
        {
            auto it = sends_.find(corr);
            if (it == sends_.end())
                return;
            PendingSend p = it->second;
            if (a.delivered)
            {
                sends_.erase(it);
                if (run_wires_.insert(a.wire_id).second)
                {
                    run_wire_order_.push_back(a.wire_id);
                    if (run_wire_order_.size() > kMaxRunWires)
                    {
                        run_wires_.erase(run_wire_order_.front());
                        run_wire_order_.pop_front();
                    }
                }
                shown_.insert(p.req.session_id);
                if (p.purpose == SendPurpose::Card)
                {
                    if (Ask *ask = asks_.find(p.ask_id))
                        ask->card_wire[p.req.session_id] = a.wire_id;
                }
                // Only a daemon that tells us about the phone's D; can tell
                // us it did not come.
                if (stream_.delivery() &&
                    (p.purpose == SendPurpose::Card || p.purpose == SendPurpose::CardUpdate ||
                     p.purpose == SendPurpose::Answer || p.purpose == SendPurpose::Result))
                    delivery_watch_[p.req.message_id] =
                        DeliveryWatch{p.req, p.purpose, p.ask_id, mono_ms() + card_resend_ms()};
                if (p.purpose == SendPurpose::CardResend)
                {
                    logf("card %s for ask %s sent again to %s", p.req.message_id.c_str(), p.ask_id.c_str(),
                         short_id(p.req.session_id).c_str());
                    audit(p.req.session_id, "ask", "resent", p.ask_id);
                }
                if (p.purpose == SendPurpose::Resend)
                {
                    logf("%s sent again to %s", p.req.message_id.c_str(), short_id(p.req.session_id).c_str());
                    audit(p.req.session_id, p.ask_id.empty() ? "answer" : "ask", "resent", p.ask_id);
                }
                if (p.notify_group)
                {
                    auto g = notify_groups_.find(p.notify_group);
                    if (g != notify_groups_.end())
                    {
                        ++g->second.delivered;
                        if (--g->second.outstanding == 0)
                        {
                            auto r = json::Value::object();
                            r.set("status", "delivered");
                            r.set("sessions", g->second.delivered);
                            respond(g->second.client, r);
                            notify_groups_.erase(g);
                        }
                    }
                }
                return;
            }
            logf("send %s to %s failed: %s", p.req.message_id.c_str(),
                 short_id(p.req.session_id).c_str(), a.error.c_str());
            if (a.error == "send_failed" && p.attempts < 4)
            {
                // Same message_id: the daemon makes the retry idempotent.
                it->second.retry_at = mono_ms() + 2000u * static_cast<unsigned>(p.attempts);
                return;
            }
            // The edit reached the daemon before what it edits, which failed
            // and waits to be tried again: that one carries the edit now.
            if (a.error == "replace_unknown" && merge_into_pending(p.req.session_id, p.req.replace, p.req.text,
                                                                   p.req.attachments))
            {
                sends_.erase(it);
                return;
            }
            if (a.error == "not_granted")
                granted_.erase(std::remove(granted_.begin(), granted_.end(), p.req.session_id),
                               granted_.end());
            if (p.purpose == SendPurpose::Snapshot)
                live_[p.req.session_id].open = false; // e.g. replace_unknown: start a new one
            if (p.purpose == SendPurpose::StatusUpdate)
                status_op_.erase(p.req.session_id); // stop updating that one
            sends_.erase(it);
            if (p.purpose == SendPurpose::File && a.error != "not_granted")
            {
                const std::string name = p.req.attachments.empty() ? "the file" : p.req.attachments[0].name;
                send(p.req.session_id,
                     agent_ + ": could not send " + name + " (" +
                         (a.error == "attachment_too_large" ? "too large for yagentd" : a.error) + ").",
                     SendPurpose::Reply, /*push*/ false);
            }
            if (p.notify_group)
            {
                auto g = notify_groups_.find(p.notify_group);
                if (g != notify_groups_.end() && --g->second.outstanding == 0)
                {
                    auto r = json::Value::object();
                    r.set("status", g->second.delivered ? "delivered" : "unavailable");
                    r.set("sessions", g->second.delivered);
                    respond(g->second.client, r);
                    notify_groups_.erase(g);
                }
            }
        }

        // -----------------------------------------------------------------
        // Stream events
        // -----------------------------------------------------------------

        void Wrapper::on_stream_events()
        {
            for (auto &maybe : stream_.drain())
            {
                if (!maybe)
                {
                    on_stream_closed();
                    continue;
                }
                const plugin::Frame &f = *maybe;
                switch (f.kind)
                {
                case plugin::Kind::Deliver:
                    on_deliver(std::get<plugin::DeliverEvent>(f.payload));
                    break;
                case plugin::Kind::SendTextAck:
                    on_send_ack(f.correlation_id, std::get<plugin::SendTextAck>(f.payload));
                    break;
                case plugin::Kind::Error:
                {
                    const auto &e = std::get<plugin::ErrorResponse>(f.payload);
                    logf("daemon error %u: %s", e.code, e.message.c_str());
                    // An Error in place of a SendTextAck: that send failed for
                    // good (its notify caller and a /get hear so).
                    if (sends_.count(f.correlation_id))
                    {
                        plugin::SendTextAck failed;
                        failed.delivered = false;
                        failed.error = "daemon_error";
                        on_send_ack(f.correlation_id, failed);
                    }
                    break;
                }
                case plugin::Kind::DeliveryNotice:
                {
                    // The phone has it: no reason to send it again.
                    const auto &n = std::get<plugin::DeliveryNoticeEvent>(f.payload);
                    delivery_watch_.erase(n.message_id);
                    break;
                }
                case plugin::Kind::DeliverCancel:
                case plugin::Kind::ReplyAck:
                case plugin::Kind::HeartbeatAck:
                case plugin::Kind::BindNotice:
                case plugin::Kind::UnbindNotice:
                default:
                    break;
                }
            }
        }

        void Wrapper::on_stream_closed()
        {
            if (!online_)
                return;
            online_ = false;
            reject_pending_text("the connection was lost");
            logf("lost the daemon connection; the child keeps running, remote input is off");
            stream_.close(false);
            // Sends written but not acknowledged may never have arrived: each
            // goes again after the reconnect, under the same message_id (the
            // daemon makes that idempotent). Otherwise an answer or a card
            // update sent as the daemon restarted would be lost — and kept
            // forever. Not a card: its ask expires below, and sent again it
            // would come back open (and push) for an ask that is gone.
            for (auto it = sends_.begin(); it != sends_.end();)
            {
                if (it->second.purpose == SendPurpose::Card || it->second.purpose == SendPurpose::CardResend)
                {
                    it = sends_.erase(it);
                    continue;
                }
                if (it->second.retry_at == 0)
                    it->second.retry_at = mono_ms();
                ++it;
            }
            // Asks cannot be answered while offline: expire them. Their
            // cards are closed on the phones once the daemon is back.
            for (Ask *a : asks_.pending())
            {
                a->state = AskState::Expired;
                finish_ask(*a);
                if (!a->card_op.empty())
                    offline_expired_.push_back(a->id);
            }
            reconnect_at_ = mono_ms() + static_cast<std::uint64_t>(reconnect_backoff_ms_);
            audit("", "offline", "ok");
        }

        void Wrapper::on_deliver(const plugin::DeliverEvent &d)
        {
            // Acknowledge consumption at once — not execution. This releases
            // the daemon's in-flight slot whatever we decide below.
            {
                plugin::Frame ack;
                ack.kind = plugin::Kind::ReplyText;
                ack.correlation_id = stream_.next_correlation();
                plugin::ReplyTextRequest body;
                body.message_id = d.message_id;
                body.session_id = d.session_id;
                body.acknowledged = true;
                ack.payload = body;
                (void)stream_.send(ack);
            }
            if (std::find(granted_.begin(), granted_.end(), d.session_id) == granted_.end())
                return; // revoked meanwhile

            auto &st = streams_[d.session_id];
            // Deduplicate by (session, message_id): replay after a reconnect
            // re-sends what we may already have consumed.
            if (std::find(st.seen.begin(), st.seen.end(), d.message_id) != st.seen.end())
                return;
            st.seen.push_back(d.message_id);
            while (st.seen.size() > 256)
                st.seen.pop_front();

            // Sequence bookkeeping. A gap pauses mutating input until the
            // missing deliveries are replayed (or the phone says /resume).
            if (d.stream_epoch != st.epoch)
            {
                if (st.epoch != 0)
                    st.paused = "the delivery stream restarted";
                st.epoch = d.stream_epoch;
                st.missing.clear();
                st.next_seq = d.seq + 1;
            }
            else if (d.seq >= st.next_seq)
            {
                for (std::uint64_t s = st.next_seq; s < d.seq && st.missing.size() < 1024; ++s)
                    st.missing.insert(s);
                if (!st.missing.empty() && st.paused.empty())
                    st.paused = "messages are missing from the stream";
                st.next_seq = d.seq + 1;
            }
            else
            {
                st.missing.erase(d.seq);
                if (st.missing.empty() && st.paused == "messages are missing from the stream")
                    st.paused.clear();
            }

            const std::string body = lower(d.command_name) == lower(agent_) ? d.command_args : d.text;
            // Files the phone attached (anything but our own vnd.y payloads):
            // the message is a /put, and its text, if any, goes with them.
            std::vector<const plugin::Attachment *> files;
            for (const auto &a : d.attachments)
            {
                if (!starts_with(a.mime, "application/vnd.y."))
                    files.push_back(&a);
            }
            Command c;
            if (!files.empty() && trim(body).empty())
                c.kind = CommandKind::Put;
            else
                c = parse_command(body);
            handle_command(d, c, files);
        }

        // -----------------------------------------------------------------
        // Commands from the phone
        // -----------------------------------------------------------------

        bool Wrapper::mode_allows(CommandKind k, std::string *why) const
        {
            Mode need = Mode::Mirror;
            switch (k)
            {
            case CommandKind::Answer:
            case CommandKind::Stop:
                need = Mode::Approve;
                break;
            case CommandKind::Prompt:
            case CommandKind::ChildCommand:
            case CommandKind::Input:
            case CommandKind::Control:
            case CommandKind::Kill:
            case CommandKind::Get: // reads files as the user, like a shell would
            case CommandKind::Put:
                need = Mode::Prompt;
                break;
            case CommandKind::Keys:
                need = Mode::Keys;
                break;
            default:
                return true;
            }
            if (static_cast<int>(opts_.mode) >= static_cast<int>(need))
                return true;
            if (why)
                *why = std::string("not allowed in ") + mode_name(opts_.mode) +
                       " mode. This command requires " + mode_name(need) +
                       " mode or higher. Restart the run on the computer with --mode " + mode_name(need) + ".";
            return false;
        }

        std::string Wrapper::run_context_problem(const plugin::DeliverEvent &d,
                                                 const Command &c) const
        {
            // 1. An explicit handle must name this run.
            if (!c.handle.empty())
            {
                if (lower(c.handle) == lower(run_))
                    return {};
                return "unknown run handle '" + c.handle + "' — the current run is " + run_ + ".";
            }
            // 2. A reply to something this run sent.
            if (!d.reply_to.empty() && run_wires_.count(d.reply_to))
                return {};
            const std::string how = "Reply to one of this run's messages, or send /" + agent_ +
                                    " /input " + run_ + " --text \"...\".";
            if (opts_.strict_context)
                return "no run context: this command must identify the run it controls. " + how;
            // 3. Plain text — never "whatever happens to be running": the phone
            //    must already have been shown this run, and the message must
            //    not predate it (a message queued for an earlier run, or one
            //    delivered out of order, is refused).
            if (!shown_.count(d.session_id))
                return "this run has not reached your phone yet. " + how;
            if (d.late)
                return "that message arrived out of order; send it again.";
            constexpr std::uint64_t kClockSkew = 60;
            if (d.sent_at != 0 && d.sent_at + kClockSkew < started_unix_)
            {
                return "that message was written before this run started (run " + run_ +
                       "); send it again.";
            }
            return {};
        }

        bool Wrapper::write_input(const std::string &session, const std::string &text, bool raw_keys)
        {
            if (raw_keys)
            {
                output_->cancel_input_echo();
                return child_.queue_input({text});
            }
            const PromptWrite w =
                frame_prompt(text, profile_.submit, screen_ && screen_->bracketed_paste(), profile_.paste);
            // Inspect the terminal, not just the launch profile: a shell can
            // start a TUI that treats text plus Enter in one burst as a paste.
            const int delay = child_.line_input() ? profile_.submit_delay_ms
                                                  : std::max(profile_.submit_delay_ms, kRawSubmitGapMs);
            const bool queued = delay <= 0
                                    ? child_.queue_input({w.text + w.submit})
                                    : child_.queue_input({w.text, w.submit}, delay);
            if (queued)
                output_->on_input(text, mono_ms());
            return queued;
        }

        // What the profile recognises on the screen as it is now.
        std::optional<DetectedPrompt> Wrapper::prompt_on_screen(HiddenInput hidden) const
        {
            const auto rows = screen_->text_rows();
            const int cursor = screen_->shown_cursor_row();
            // "$ echo 'Continue? y/n": a command being typed, not a question.
            if (hidden != HiddenInput::Line && !screen_->alt_screen() && cursor >= 0 &&
                cursor < static_cast<int>(rows.size()) &&
                output_->at_command_line(rows[static_cast<std::size_t>(cursor)]))
                return std::nullopt;
            auto p = detect_prompt(rows, cursor, profile_.asks, screen_->background_rows(),
                                   questions_ ? &questions_->prompt : nullptr, hidden, screen_->wrapped_rows());
            if (!p && secret_wanted_ && child_.echo_off())
                p = unnamed_secret(rows, screen_->cursor_row());
            // What is above the command that asks is another command's output.
            for (std::size_t i = p ? p->detail.size() : 0; i > 0; --i)
            {
                if (!output_->at_command_line(p->detail[i - 1]))
                    continue;
                p->detail.erase(p->detail.begin(), p->detail.begin() + static_cast<std::ptrdiff_t>(i - 1));
                set_prompt_signature(*p);
                break;
            }
            return p;
        }

        // The terminal hides what is typed, as far as the profile's cards go
        // (asks.secret). A full-screen program reads keys without an echo all
        // the time; what it draws is not a password prompt of a shell's.
        HiddenInput Wrapper::hidden_input() const
        {
            if (!profile_.asks.secret.enabled || !have_child_ || exit_code_)
                return HiddenInput::No;
            const HiddenInput h = child_.hidden_input();
            return h == HiddenInput::Keys && screen_->alt_screen() ? HiddenInput::No : h;
        }

        std::string Wrapper::hidden_input_problem()
        {
            const std::string what = "the program has hidden terminal input, possibly for a password. "
                                     "Your text was not typed. ";
            if (!profile_.asks.secret.enabled)
                return what + "Type the response on the computer.";
            for (const Ask *a : asks_.pending())
            {
                if (a->origin == "heuristic")
                    return what + "To answer, use its card, or send:\n/" + agent_ + " /answer " + a->id +
                           (a->secret ? " --text \"...\"\nFor an empty answer, send /" + agent_ + " /return."
                                      : " --select N");
            }
            secret_wanted_ = true;
            detected_screen_gen_ = 0; // detect() reads the screen again
            carded_gen_ = 0;          // and a prompt whose card is closed gets another
            return what + "Its card follows: answer there. For an empty answer, send /" + agent_ + " /return.";
        }

        // "" unless the screen shows a menu the profile recognises: then text
        // must not be typed (a digit in it would pick an option) — the phone
        // answers the menu instead. Checked on the screen as it is now.
        std::string Wrapper::menu_open_problem()
        {
            if (!screen_ || !profile_.asks.any())
                return {};
            auto p = prompt_on_screen(hidden_input());
            // A choice list read key by key too: the text's first character
            // would be taken as the answer. Read as a line ("Choice [1-2]:"
            // waiting on `read`), the text is the answer, as typed.
            const bool line_keys = p && p->kind == "line" && !child_.line_input();
            if (!p || (p->kind != "menu" && p->kind != "buttons" && !line_keys))
                return {};
            if (p->kind == "menu" && p->labels.empty())
            {
                return "this menu needs review on the computer. Your text was not sent. /" + agent_ +
                       " /screen show displays the current screen.";
            }
            // Its text option is selected ("Type something."): text goes there.
            keep_text_option(*p, prompt_);
            if (p->text_option >= 0 && p->cursor == p->text_option)
                return {};
            for (const Ask *a : asks_.pending())
            {
                if (a->origin == "heuristic" && a->prompt_signature == p->signature)
                {
                    return "a menu is open on the screen. Choose an option on its card, or send:\n/" + agent_ +
                           " /answer " + a->id + " --select N\nReplace N with an option number (1-" +
                           std::to_string(a->options.size()) + "). Your text was not sent to the program.";
                }
            }
            return "a menu is open on the screen. Wait for its question card, then choose an option. "
                   "Your text was not sent to the program.";
        }

        void Wrapper::handle_command(const plugin::DeliverEvent &d, const Command &c,
                                     const std::vector<const plugin::Attachment *> &files)
        {
            const auto &st = streams_[d.session_id];
            // A file goes with text for the program (its prompt) or a /put,
            // never with one of our commands: refuse rather than drop it.
            if (!files.empty() && c.kind != CommandKind::Prompt && c.kind != CommandKind::ChildCommand &&
                c.kind != CommandKind::Input && c.kind != CommandKind::Put)
            {
                reply(d, agent_ + ": a file can only be sent on its own or with text for the program. "
                                  "Nothing was done; send the command and the file separately.");
                audit(d.session_id, command_name(c.kind), "rejected", "file with a command");
                return;
            }
            switch (c.kind)
            {
            case CommandKind::Invalid:
                reply(d, agent_ + ": " + c.error);
                return;
            case CommandKind::Help:
                reply(d, help_text());
                return;
            case CommandKind::Status:
                reply(d, status_text(nullptr));
                return;
            case CommandKind::Screen:
            {
                if (!have_child_)
                {
                    reply(d, agent_ + ": no program is running, so there is no screen to show.");
                    return;
                }
                // This phone's live screen: shown or hidden. A bare /screen
                // toggles what it sees now — with no live screen running (line
                // output), that is "show".
                const bool live_now = screen_state_ && screen_shown(d.session_id);
                const bool show = c.text.empty() ? !live_now : c.text == "show";
                screen_shown_[d.session_id] = show;
                // Hidden: ended; shown: a new one, at the bottom. Either way
                // the old one is sent once more, no longer live, so the apps
                // close it.
                if (auto &live = live_[d.session_id]; live.open && live.tagged_live && online_)
                    send(d.session_id, live.text, SendPurpose::Snapshot, /*push*/ false, {screen_tag(false)}, live.op);
                live_[d.session_id].open = false;
                live_[d.session_id].tagged_live = false;
                if (!show)
                    reply(d, agent_ + ": live screen hidden; " +
                                 (screen_state_ ? "answers, cards and notices" : "output, cards and notices") +
                                 " will still arrive. Send /" + agent_ + " /screen show to show it again.");
                else if (screen_state_)
                {
                    snapshots_held_ = false;                                   // asked for: live again, even after an answer
                    snapshot_to(d.session_id, snapshot_text(), /*live*/ true); // a new one, at the bottom
                }
                else
                    // No live screen right now: the screen once, as it is (a
                    // reply, so not live).
                    send(d.session_id, snapshot_text(), SendPurpose::Reply, false, {screen_tag(false)});
                logf("live screen %s for %s", show ? "shown" : "hidden", short_id(d.session_id).c_str());
                audit(d.session_id, "screen", "ok", show ? "show" : "hide");
                return;
            }
            case CommandKind::Resume:
            {
                auto &s = streams_[d.session_id];
                s.paused.clear();
                s.missing.clear();
                reply(d, agent_ + ": input resumed.");
                audit(d.session_id, "resume", "ok");
                return;
            }
            case CommandKind::Answer:
                do_answer(d, c);
                return;
            default:
                break;
            }

            // Everything below changes the child.
            std::string why;
            auto refuse = [&](const std::string &reason)
            {
                reply(d, agent_ + ": " + reason);
                audit(d.session_id, command_name(c.kind), "rejected", reason);
            };
            // Files: what the program can do comes first — it is the
            // program's nature (its profile), not this run's permissions.
            const bool putting = !files.empty() || c.kind == CommandKind::Put;
            if (putting && !profile_.multimedia.read)
                return refuse("this program does not take files (profile '" + profile_.name +
                              "'). Nothing was saved. For the program's own /put command, send //put.");
            if (c.kind == CommandKind::Get && !profile_.multimedia.write)
                return refuse("this program has no files to fetch (profile '" + profile_.name +
                              "'). For the program's own /get command, send //get.");
            if (!mode_allows(c.kind, &why))
                return refuse(why);
            if (c.kind == CommandKind::Kill && !opts_.allow_kill)
                return refuse("/kill is disabled. Restart the run on the computer with --allow-kill to enable it.");
            if (!st.paused.empty())
                return refuse("input paused: " + st.paused + ". Send /" + agent_ +
                              " /resume to continue.");
            if (!have_child_)
                return refuse("no program is running (--no-child). This agent only handles questions and notifications.");
            if (exit_code_)
                return refuse("the run has ended.");
            if (const std::string problem = run_context_problem(d, c); !problem.empty())
            {
                logf("refused %s from %s: %s (reply_to: %s)", command_name(c.kind),
                     short_id(d.session_id).c_str(), problem.c_str(),
                     d.reply_to.empty() ? "none" : run_wires_.count(d.reply_to) ? "this run"
                                                                                : "unknown message");
                return refuse(problem);
            }
            if (c.kind == CommandKind::Get)
                return do_get(d, c);
            if (putting)
                return do_put(d, c, files);
            // While a menu is open, the phone answers it — it does not type.
            if (c.kind == CommandKind::Prompt || c.kind == CommandKind::ChildCommand ||
                c.kind == CommandKind::Input)
            {
                if (const std::string why = menu_open_problem(); !why.empty())
                    return refuse(why);
            }

            switch (c.kind)
            {
            case CommandKind::Stop:
                output_->cancel_input_echo();
                // Input not typed yet must not follow the interrupt: it is
                // dropped (the rest of a chunk already begun is finished).
                if (const std::size_t dropped = child_.clear_input())
                    logf("stop: %zu byte(s) of input not typed yet were dropped", dropped);
                child_.queue_input(profile_.interrupt, 150); // separate presses
                begin_turn();
                reply(d, agent_ + ": interrupt sent.");
                audit(d.session_id, "stop", "ok");
                return;
            case CommandKind::Control:
            {
                // Keys, as typed: allowed while a menu is open (Esc dismisses
                // it, Return picks) and while someone types on the computer,
                // like /stop. Text between them is text: not while someone
                // types, nor into hidden input. Raw escape sequences stay with
                // /keys (keys mode).
                std::vector<std::string> chunks;
                std::string sent, audited;
                bool has_text = false;
                for (const auto &p : c.presses)
                {
                    const bool text = p.name.empty();
                    has_text |= text;
                    std::string bytes = text && profile_.ascii_punctuation ? ascii_punctuation(p.bytes) : p.bytes;
                    // A plain arrow (ESC [ A) as the terminal sends it in
                    // application cursor mode: ESC O A.
                    if (!text && bytes.size() == 3 && starts_with(bytes, "\x1b[") && bytes[2] >= 'A' &&
                        bytes[2] <= 'D' && screen_ && screen_->app_cursor_keys())
                        bytes[1] = 'O';
                    chunks.push_back(std::move(bytes));
                    const std::string shown =
                        p.bytes.size() > 40 ? p.bytes.substr(0, utf8_safe_cut(p.bytes, 40)) + "…" : p.bytes;
                    sent += (sent.empty() ? "" : " ") + (text ? "\"" + shown + "\"" : p.name);
                    audited += (audited.empty() ? "" : " ") + (text ? std::string("text") : p.name);
                }
                if (has_text && mono_ms() < local_active_until_)
                    return refuse("busy: someone is typing on the computer. Try again in a moment.");
                if (has_text && child_.echo_off())
                    return refuse(hidden_input_problem());
                output_->cancel_input_echo();
                const int gap = chunks.size() > 1 ? std::max(profile_.submit_delay_ms, kKeyGapMs) : 0;
                if (!child_.queue_input(std::move(chunks), gap))
                    return refuse(kInputBacklog);
                begin_turn(c.text.find('\r') != std::string::npos);
                reply(d, agent_ + ": " + sent + " sent.");
                audit(d.session_id, "control", "ok", audited);
                return;
            }
            case CommandKind::Kill:
                child_.end_group();
                kill_escalate_at_ = mono_ms() + 3000;
                reply(d, agent_ + ": terminating the process group.");
                audit(d.session_id, "kill", "ok");
                return;
            case CommandKind::Keys:
            {
                auto keys = decode_keys(c.text);
                if (!keys || keys->empty())
                    return refuse("invalid key sequence. Use keys such as ^C, <enter> or <up>, "
                                  "or an escape such as \\u001b.");
                if (child_.echo_off())
                    logf("raw keys sent while echo is off (session %s)", short_id(d.session_id).c_str());
                if (!write_input(d.session_id, *keys, true))
                    return refuse(kInputBacklog);
                begin_turn(keys->find_first_of("\r\n") != std::string::npos);
                audit(d.session_id, "keys", "ok");
                return;
            }
            default:
                break;
            }

            // Prompt / ChildCommand / Input: text into the child. "\r\n" from a
            // phone is a newline.
            std::string text = profile_.ascii_punctuation ? ascii_punctuation(c.text) : c.text;
            for (std::size_t at; (at = text.find("\r\n")) != std::string::npos;)
                text.erase(at, 1);
            if (mono_ms() < local_active_until_)
                return refuse("busy: someone is typing on the computer. Try again in a moment.");
            if (child_.echo_off())
                return refuse(hidden_input_problem());
            if (const std::string why = text_problem(text); !why.empty())
                return refuse(why);
            if (!write_input(d.session_id, text, false))
                return refuse(kInputBacklog);
            begin_turn(/*prompt*/ true);
            audit(d.session_id, command_name(c.kind), "ok");
        }

        std::string Wrapper::text_problem(const std::string &text) const
        {
            for (const char ch : text)
            {
                const auto u = static_cast<unsigned char>(ch);
                if (ch == '\n' && profile_.input_mode == "prompt")
                    continue;
                if (ch == '\n')
                    return "this agent takes one line at a time (profile '" + profile_.name +
                           "'). Send each line as a separate message.";
                if (u < 0x20 && ch != '\t')
                    return "control characters are not allowed in prompts (keys mode has /keys).";
                if (u == 0x7f)
                    return "control characters are not allowed in prompts.";
            }
            return {};
        }

        // Files from the phone (a /put): saved where the profile says — the
        // program's current directory, a private /tmp directory — never over
        // an existing file. A program that takes a prompt (multimedia.prompt)
        // then gets the paths typed with the message's text; for one that
        // only stores files (a shell), the text is not used.
        void Wrapper::do_put(const plugin::DeliverEvent &d, const Command &c,
                             const std::vector<const plugin::Attachment *> &files)
        {
            auto refuse = [&](const std::string &reason)
            {
                reply(d, agent_ + ": " + reason);
                audit(d.session_id, "put", "rejected", reason);
            };
            if (files.empty())
                return refuse("attach a file or a picture (the + menu) to send it to the program; "
                              "the attachment is the /put.");
            const auto &mm = profile_.multimedia;
            // "/put NAME" names the file; any other text is the prompt.
            const bool named = c.kind == CommandKind::Put && !c.text.empty();
            if (named && files.size() > 1)
                return refuse("/put NAME takes one file. Nothing was saved.");
            std::string text = c.kind == CommandKind::Put   ? std::string{}
                               : profile_.ascii_punctuation ? ascii_punctuation(c.text)
                                                            : c.text;
            for (std::size_t at; (at = text.find("\r\n")) != std::string::npos;)
                text.erase(at, 1);
            const bool types = !mm.prompt.empty();
            if (types)
            {
                // Checked before anything is saved: typing must be possible.
                if (const std::string why = menu_open_problem(); !why.empty())
                    return refuse(why);
                if (mono_ms() < local_active_until_)
                    return refuse("busy: someone is typing on the computer. Try again in a moment.");
                if (child_.echo_off())
                    return refuse("the program has hidden terminal input, possibly for a password. "
                                  "Nothing was saved.");
                if (const std::string why = text_problem(text); !why.empty())
                    return refuse(why);
            }

            std::string err;
            const std::string cwd = child_.program_cwd();
            const std::string dir = put_directory(mm.dir, cwd, &err);
            if (dir.empty())
                return refuse(err + ". Nothing was saved.");
            std::vector<SavedFile> saved;
            for (const auto *a : files)
            {
                const auto bytes = plugin::util::base64_decode(a->data);
                if (!bytes || bytes->empty())
                    return refuse("an attachment arrived damaged. Nothing more was saved.");
                if (bytes->size() > plugin::kMaxMediaBytes)
                    return refuse("files up to " + human_bytes(plugin::kMaxMediaBytes) + " can be sent.");
                const std::string name = safe_file_name(named ? c.text : a->name, a->mime, unix_now());
                auto s = save_new_file(dir, name, std::string(bytes->begin(), bytes->end()),
                                       mm.dir == "tmp", &err);
                if (!s)
                    return refuse(err + ".");
                logf("put: %zu bytes saved as %s", s->bytes, s->path.c_str());
                saved.push_back(std::move(*s));
            }

            std::string list;
            std::vector<std::string> paths;
            for (const auto &s : saved)
            {
                list += (list.empty() ? "" : ", ") + s.name + " (" + human_bytes(s.bytes) + ")";
                paths.push_back(s.path);
            }
            const std::string where = "saved " + list + " in " + dir;
            if (types)
            {
                const auto prompt = expand_put_prompt(mm.prompt, text, paths, mm.quote);
                if (!prompt)
                    return refuse("this program cannot be given the path: it has a double quote. The file was " +
                                  where + ".");
                if (const std::string why = text_problem(*prompt); !why.empty())
                    return refuse(why + " The file was " + where + ".");
                if (!write_input(d.session_id, *prompt, false))
                    return refuse(std::string(kInputBacklog) + " The file was " + where + ".");
                begin_turn(/*prompt*/ true);
            }
            std::string msg = agent_ + ": " + where + ".";
            if (!types && !trim(text).empty())
                msg += " The message text was not used: this program only stores files.";
            reply(d, msg);
            audit(d.session_id, "put", "ok", std::to_string(saved.size()) + " file(s)");
        }

        // A file for the phone (/get): read as the user — what the program's
        // own terminal could `cat` — from its current directory unless the
        // path is absolute, and sent as the message's attachment.
        void Wrapper::do_get(const plugin::DeliverEvent &d, const Command &c)
        {
            auto refuse = [&](const std::string &reason)
            {
                reply(d, agent_ + ": " + reason);
                audit(d.session_id, "get", "rejected", reason);
            };
            if (!stream_.media())
                return refuse("this yagentd cannot send files (it lacks media/1). "
                              "Upgrade Y Agent and restart its daemon.");
            const std::string path = resolve_path(c.text, child_.program_cwd());
            std::string err;
            auto bytes = read_file_for_phone(path, c.text, plugin::kMaxMediaBytes, &err);
            if (!bytes)
                return refuse(err);
            const std::string name = os::base_name(path);
            const std::size_t size = bytes->size();
            plugin::Attachment file{mime_for_name(name), b64(*bytes), name};
            bytes.reset();
            send(d.session_id, agent_ + ": " + c.text + " (" + human_bytes(size) + ")", SendPurpose::File,
                 /*push*/ false, {std::move(file)});
            logf("get: %s (%zu bytes) sent to %s", path.c_str(), size, short_id(d.session_id).c_str());
            audit(d.session_id, "get", "ok", human_bytes(size));
        }

        void Wrapper::do_answer(const plugin::DeliverEvent &d, const Command &c)
        {
            std::string why;
            if (!mode_allows(CommandKind::Answer, &why))
            {
                reply(d, agent_ + ": " + why);
                audit(d.session_id, "answer", "rejected", why);
                return;
            }
            // A guessed answer types into the terminal: it is mutating input,
            // so a paused stream holds it like any other.
            if (const Ask *pre = asks_.find(c.handle); pre && pre->origin == "heuristic")
            {
                if (const auto &st = streams_[d.session_id]; !st.paused.empty())
                {
                    const std::string why = "input paused: " + st.paused + ". Send /" + agent_ +
                                            " /resume to continue.";
                    reply(d, agent_ + ": " + why);
                    audit(d.session_id, "answer", "rejected", "paused");
                    return;
                }
            }
            // Invalid yremote_ handles are rejected here and never reach the child.
            auto res = asks_.claim(c.handle, d.session_id, run_, c.selects, c.answer_text, mono_ms(),
                                   c.fields);
            if (!res.ok)
            {
                // A card this phone answers after it was closed (answered,
                // withdrawn, expired) is one it still shows open: it missed
                // the update that closed it. That update goes to it again,
                // in place, so the card closes there now.
                if (Ask *closed = res.ask; closed && closed->state != AskState::Pending &&
                                           closed->state != AskState::Claimed &&
                                           closed->card_op.count(d.session_id))
                    update_cards(*closed, d.session_id);
                reply(d, agent_ + ": " + res.detail + ".");
                audit(d.session_id, "answer", "rejected", res.error);
                return;
            }
            Ask &a = *res.ask;
            logf("ask %s claimed by %s", a.id.c_str(), short_id(d.session_id).c_str());
            if (a.origin == "heuristic")
                return apply_heuristic(d, a);
            audit(d.session_id, "answer", "ok", a.id);
            finish_ask(a);
        }

        // Type a guessed answer — only if the very prompt the card was raised
        // for is still on the screen. Consumption is recorded before the
        // write (at-most-once): a crash around it is an unknown outcome,
        // never a retry.
        void Wrapper::apply_heuristic(const plugin::DeliverEvent &d, Ask &a, bool may_hold)
        {
            output_->cancel_input_echo();
            std::string problem;
            std::optional<DetectedPrompt> now_prompt;
            std::size_t index = 0;
            if (!have_child_ || exit_code_ || !screen_)
                problem = "the program has ended";
            else if (mono_ms() < local_active_until_)
                problem = "someone is typing on the computer";
            else
            {
                now_prompt = prompt_on_screen(hidden_input());
                // Caught while the screen changes (see kPromptSettleMs): a
                // frame half drawn, or another prompt. Nothing is typed until
                // it settles (apply_held_answer), and then only into the
                // card's prompt.
                if (may_hold && !held_answer_ && prompt_change_ && a.prompt_gen == prompt_gen_ && prompt_ &&
                    prompt_->signature == a.prompt_signature &&
                    (!now_prompt || now_prompt->signature != a.prompt_signature))
                {
                    held_answer_ = HeldAnswer{a.id, d.session_id, mono_ms() + kHoldAnswerMs};
                    logf("ask %s answered while the screen changes: held until it settles", a.id.c_str());
                    return;
                }
                if (a.prompt_gen != prompt_gen_ || !now_prompt ||
                    now_prompt->signature != a.prompt_signature)
                    problem = "the prompt changed on the computer";
            }
            if (problem.empty() && now_prompt->kind == "questions")
                return apply_question(d, a);
            std::vector<std::string> keys;
            bool text_option = false; // the option that then waits for typed text
            // A text card: the answer is typed into the field like a prompt,
            // then submitted — with the checks a prompt gets.
            const bool secret = problem.empty() && now_prompt->kind == "secret";
            const bool typed = secret || (problem.empty() && now_prompt->kind == "text");
            // "Other": the text option is picked, then the answer is typed into
            // its field — with the same checks.
            const bool other = problem.empty() && !typed && !now_prompt->multi && !a.selected.empty() &&
                               a.selected[0] == "other";
            if (typed || other)
            {
                if (child_.echo_off() && !secret)
                    problem = "the program has hidden terminal input, possibly for a password";
                else if (secret && a.text.find('\n') != std::string::npos)
                    problem = "a hidden answer is one line";
                else if ((problem = text_problem(a.text)).ends_with('.'))
                    problem.pop_back();
            }
            if (problem.empty() && other)
            {
                if (now_prompt->text_option < 0)
                    problem = "the program's text option is gone";
                else
                {
                    index = static_cast<std::size_t>(now_prompt->text_option);
                    // Its field is open already (moved there on the computer):
                    // a digit would be typed into it.
                    if (now_prompt->cursor != now_prompt->text_option)
                        keys = answer_keys(*now_prompt, index, profile_.asks, child_.line_input());
                }
            }
            else if (problem.empty() && !typed && now_prompt->multi)
            {
                std::vector<std::size_t> chosen;
                for (const auto &k : a.selected)
                    chosen.push_back(static_cast<std::size_t>(std::stoul(k) - 1));
                keys = answer_keys_multi(*now_prompt, chosen, profile_.asks);
            }
            else if (problem.empty() && !typed)
            {
                index = a.selected.empty() ? 0 : static_cast<std::size_t>(std::stoul(a.selected[0]) - 1);
                keys = answer_keys(*now_prompt, index, profile_.asks, child_.line_input());
                text_option = static_cast<int>(index) == now_prompt->text_option;
            }
            const bool field_open = other && problem.empty() && now_prompt->cursor == now_prompt->text_option;
            if (problem.empty() && !typed && !field_open && keys.empty())
                problem = "the profile has no keys for that answer";
            if (!problem.empty())
            {
                a.state = AskState::Rejected;
                a.outcome_note = problem + "; nothing was typed";
                reply(d, agent_ + ": " + problem + " \xE2\x80\x94 nothing was typed. /" + agent_ +
                             " /screen show displays the current screen.");
                audit(d.session_id, "answer", "rejected", "stale_prompt");
                update_cards(a);
                if (a.prompt_gen == prompt_gen_ && prompt_ && (prompt_->kind == "questions" || prompt_->kind == "secret"))
                    carded_gen_ = 0; // still open: it gets a new card
                return;
            }
            // A newer answer takes over the terminal. Never leave a previous
            // field's text waiting for a later screen.
            reject_pending_text("another question was answered");
            constexpr int kKeyGapMs = 40; // one key per read
            const std::uint64_t keys_read =
                keys.empty() ? 0 : mono_ms() + (keys.size() - 1) * kKeyGapMs + kRawSubmitGapMs;
            bool queued = true;
            if (secret)
            {
                // Passwords are literal, including Unicode punctuation. Never
                // apply prompt corrections, paste markers or echo tracking.
                queued = child_.queue_input({a.text + profile_.submit});
                if (queued)
                    output_->expect_reply();
                a.text.clear();
                secret_wanted_ = false;
            }
            else if (typed)
                queued = write_input(d.session_id, a.text, false);
            else if (!keys.empty())
                queued = child_.queue_input(std::move(keys), kKeyGapMs);
            if (!queued)
            {
                // The input queue is full. The card stays used up (it was
                // answered once); the prompt, still open, gets a new one.
                a.state = AskState::Rejected;
                a.outcome_note = "the program has not read the input sent before; nothing was typed";
                reply(d, agent_ + ": " + kInputBacklog);
                audit(d.session_id, "answer", "rejected", "input_backlog");
                update_cards(a);
                ++prompt_gen_;
                prompt_since_ = mono_ms();
                return;
            }
            // Selecting Other only opens the field. Keep the claim until the
            // text and submit key have both been accepted by the input queue.
            if (other)
            {
                if (!field_open)
                    begin_turn();
                pending_text_ = PendingText{a.id, keys_read, mono_ms() + kTextFieldWaitMs, std::move(*now_prompt)};
                return type_pending_text(mono_ms());
            }
            if (now_prompt->kind == "yes_no" && !child_.line_input() && !profile_.asks.yes_no.enter_always)
                pending_submit_ = PendingSubmit{
                    without_spaces(now_prompt->question + answer_keys(*now_prompt, index, profile_.asks, false).front()),
                    mono_ms() + kEchoedAnswerMs};
            a.state = AskState::Applied;
            audit(d.session_id, "answer", "ok", a.id + " typed");
            begin_turn();
            // A text option stays on the screen, waiting for its text: no
            // "still on the screen" warning, but where the text goes.
            if (text_option)
                reply(d, agent_ + ": \"" + a.options[index].label +
                             "\" is open. Send your answer as a message: it is typed there.");
            else
                verify_ = PendingVerify{a.id, d.session_id, prompt_gen_, mono_ms() + 2500, screen_->generation()};
            update_cards(a);
        }

        // See PendingSubmit.
        void Wrapper::submit_echoed_answer(std::uint64_t now)
        {
            if (!pending_submit_)
                return;
            if (now < pending_submit_->at)
                return wake_at(pending_submit_->at);
            const std::string row = std::move(pending_submit_->row);
            pending_submit_.reset();
            if (!have_child_ || exit_code_ || now < local_active_until_ || child_.line_input() ||
                without_spaces(phone_row(screen_->row_text(screen_->cursor_row()))) != row)
                return;
            child_.queue_input({profile_.submit});
        }

        // An answer to one of the open questions. The program reads them as
        // a message, so they wait until the last one is answered: the first
        // alone would start it working. Each answer goes with its question.
        void Wrapper::apply_question(const plugin::DeliverEvent &d, Ask &a)
        {
            const auto &all = questions_->prompt.questions;
            const OpenQuestion &q = all[questions_->next];
            std::string answer = a.text;
            if (!a.selected.empty() && a.selected[0] != "other")
            {
                answer = q.options[static_cast<std::size_t>(std::stoul(a.selected[0]) - 1)];
                if (!a.text.empty())
                    answer += ". " + a.text;
            }
            const bool last = questions_->next + 1 == all.size();
            const std::string message = questions_->message + (questions_->message.empty() ? "" : "\n") + q.title +
                                        (std::string("?:.!").find(q.title.back()) == std::string::npos ? ": " : " ") +
                                        answer;
            std::string problem = text_problem(answer);
            if (problem.empty() && child_.echo_off())
                problem = "the program has hidden terminal input, possibly for a password.";
            if (problem.empty() && last && !write_input(d.session_id, message, false))
                problem = kInputBacklog;
            if (!problem.empty())
            {
                a.state = AskState::Rejected;
                a.outcome_note = problem.ends_with('.') ? problem.substr(0, problem.size() - 1) : problem;
                reply(d, agent_ + ": " + problem);
                audit(d.session_id, "answer", "rejected", a.id);
                update_cards(a);
                carded_gen_ = 0; // still open: it gets a new card
                return;
            }
            a.state = AskState::Applied;
            audit(d.session_id, "answer", "ok", a.id + (last ? " typed" : " kept for the other questions"));
            if (last)
            {
                questions_->answered = true;
                begin_turn(/*prompt*/ true);
            }
            else
            {
                questions_->message = message;
                ++questions_->next;
                ++prompt_gen_; // the next question's card
            }
            update_cards(a);
        }

        // "Other" on a guessed card: once the picked text option shows its
        // field (the state in which phone text is typed there anyway), the
        // answer goes in and is submitted, then checked like any answer.
        void Wrapper::type_pending_text(std::uint64_t now)
        {
            if (!pending_text_)
                return;
            if (!have_child_ || exit_code_ || !screen_)
                return reject_pending_text("the program has ended");
            if (now < pending_text_->ready)
                return wake_at(pending_text_->ready);
            auto on_screen = prompt_on_screen(hidden_input());
            if (on_screen)
                keep_text_option(*on_screen, prompt_);
            const bool open = on_screen && on_screen->text_option >= 0 && on_screen->cursor == on_screen->text_option;
            // Wait through a redraw, but stop as soon as a different field
            // opens or a different question settles.
            if (on_screen && (open || !prompt_change_) && !same_question(*on_screen, pending_text_->prompt))
                return reject_pending_text("the program asks another question now");
            if (!open)
            {
                if (now < pending_text_->at)
                    return wake_at(std::min(pending_text_->at, now + 100)); // the screen may not redraw
                return reject_pending_text("its text field did not open");
            }
            if (now < local_active_until_)
                return reject_pending_text("someone is typing on the computer");
            if (child_.echo_off())
                return reject_pending_text("the program has hidden terminal input, possibly for a password");
            Ask *a = asks_.find(pending_text_->ask_id);
            if (!a || a->state != AskState::Claimed)
            {
                pending_text_.reset();
                return;
            }
            if (!write_input(a->answered_by, a->text, false))
                return reject_pending_text("the program has not read the input sent before");
            pending_text_.reset();
            a->state = AskState::Applied;
            audit(a->answered_by, "answer", "ok", a->id + " typed");
            begin_turn(/*prompt*/ true);
            verify_ = PendingVerify{a->id, a->answered_by, prompt_gen_, now + 2500, screen_->generation()};
            update_cards(*a);
        }

        void Wrapper::reject_pending_text(const std::string &problem)
        {
            if (!pending_text_)
                return;
            Ask *a = asks_.find(pending_text_->ask_id);
            pending_text_.reset();
            if (!a || a->state != AskState::Claimed)
                return;
            a->state = AskState::Rejected;
            a->outcome_note = problem;
            audit(a->answered_by, "answer", "rejected", a->id + " " + problem);
            if (!online_)
            {
                offline_expired_.push_back(a->id);
                return;
            }
            send(a->answered_by,
                 agent_ + ": " + problem + ", so your answer was not typed. /" + agent_ +
                     " /screen show shows the screen.",
                 SendPurpose::Reply, false);
            update_cards(*a);
        }

        // An answer held while the screen changed (apply_heuristic): once the
        // change settles, or the wait is over, it is typed if the screen shows
        // the card's prompt, and refused if not.
        void Wrapper::apply_held_answer(std::uint64_t now)
        {
            if (!held_answer_)
                return;
            if (prompt_change_ && now < held_answer_->until && have_child_ && !exit_code_)
                return wake_at(held_answer_->until); // detect() wakes us when it settles
            const HeldAnswer h = *held_answer_;
            held_answer_.reset();
            Ask *a = asks_.find(h.ask_id);
            if (!a || a->state != AskState::Claimed)
                return;
            plugin::DeliverEvent d;
            d.session_id = h.session;
            apply_heuristic(d, *a, /*may_hold*/ false);
        }

        // Return the result to the caller and resolve the card everywhere.
        void Wrapper::finish_ask(Ask &a)
        {
            if (client_alive(a.requester))
                respond(a.requester, ask_result(a));
            a.requester = -1;
            if (a.state == AskState::Claimed)
                a.state = AskState::Applied;
            update_cards(a);
        }

        void Wrapper::update_cards(Ask &a, const std::string &only)
        {
            if (!online_)
                return;
            const std::string text = render_ask_resolution(a, agent_);
            const std::string card = ask_card(a, agent_).dump();
            for (const auto &[session, op] : a.card_op)
            {
                if (!only.empty() && session != only)
                    continue;
                send(session, text, SendPurpose::CardUpdate, /*push*/ false,
                     {{"application/vnd.y.ask+json", b64(card), ""}}, op, a.id);
            }
        }

        // A newer message from the agent dismisses the cards still open in
        // that session: the conversation moved on. They close as expired —
        // the apps remove an expired card — and their callers get "timeout".
        // A guessed card already lives exactly as long as its prompt is on
        // the screen, so only the program's own final answer dismisses it
        // (its turn is over). An exact card goes with any newer message;
        // output only counts once bytes arrived after the card, so lines
        // still batched from before it don't take it away.
        void Wrapper::dismiss_asks(const std::string &session, SendPurpose purpose)
        {
            const bool final_answer = purpose == SendPurpose::Answer || purpose == SendPurpose::Result;
            if (!final_answer && purpose != SendPurpose::Output && purpose != SendPurpose::Notify)
                return;
            if (keep_asks_)
                return;
            for (Ask *a : asks_.pending())
            {
                if (std::find(a->sessions.begin(), a->sessions.end(), session) == a->sessions.end())
                    continue;
                if (a->origin == "heuristic" && !final_answer)
                    continue;
                if (purpose == SendPurpose::Output && (!output_ || output_->last_output_ms() <= a->created_mono))
                    continue;
                // The turn is over, its questions are not: a new card follows.
                if (a->origin == "heuristic" && a->prompt_gen == prompt_gen_ && prompt_ &&
                    prompt_->kind == "questions")
                {
                    carded_gen_ = 0;
                }
                a->state = AskState::Expired;
                a->outcome_note = "a newer message replaced it";
                logf("ask %s dismissed: a newer message", a->id.c_str());
                audit("", "ask", "dismissed", a->id);
                finish_ask(*a);
            }
        }

        // -----------------------------------------------------------------
        // ask/1 requests
        // -----------------------------------------------------------------

        void Wrapper::respond(int client, const json::Value &response)
        {
            if (client == kOnceClient)
            {
                if (once_done_)
                    return;
                once_done_ = true;
                std::printf("%s\n", response.dump().c_str());
                std::fflush(stdout);
                const std::string status = response.get_string("status");
                once_exit_ = status == "delivered" ? notify_exit_code(status) : ask_exit_code(status);
                stopping_ = true;
                return;
            }
            server_.reply(client, response);
        }

        bool Wrapper::client_alive(int client) const
        {
            if (client == kOnceClient)
                return !once_done_;
            return client >= 0 && server_.has_client(client);
        }

        // Record an ask and send its card to every session it names. An ask
        // is always its own message: never split, merged into output or
        // counted against the output budget.
        Ask &Wrapper::post_ask(Ask a)
        {
            Ask &rec = asks_.create(std::move(a));
            const std::string text = render_ask_text(rec, agent_, unix_now());
            const std::string card = ask_card(rec, agent_).dump();
            for (const auto &s : rec.sessions)
            {
                rec.card_op[s] = send(s, text, SendPurpose::Card, rec.push,
                                      {{"application/vnd.y.ask+json", b64(card), ""}}, {}, rec.id);
            }
            logf("ask %s (%s) sent to %zu session(s)", rec.id.c_str(), rec.origin.c_str(),
                 rec.sessions.size());
            audit("", "ask", "ok", rec.id + (rec.origin == "heuristic" ? " heuristic" : ""));
            return rec;
        }

        // A newer exact ask about the same subject replaces the older open
        // one: the caller of the old one hears "cancelled" — not "timeout",
        // so a caller that re-asks on timeout doesn't fight the newer ask —
        // and its card closes as expired, which the apps remove.
        void Wrapper::replace_subject_asks(const std::string &subject)
        {
            for (Ask *old : asks_.pending())
            {
                if (old->origin != "api" || old->subject != subject)
                    continue;
                old->state = AskState::Cancelled;
                if (client_alive(old->requester))
                    respond(old->requester, ask_result(*old));
                old->requester = -1;
                old->state = AskState::Expired;
                old->outcome_note = "a newer card about the same subject replaced it";
                logf("ask %s replaced: a newer ask about the same subject", old->id.c_str());
                audit("", "ask", "replaced", old->id);
                update_cards(*old);
            }
        }

        void Wrapper::on_ask_request(const AskServer::Request &r)
        {
            auto reply_status = [&](const char *status, const std::string &error = {})
            {
                auto v = json::Value::object();
                v.set("v", kAskProtocol);
                v.set("status", status);
                if (!error.empty())
                    v.set("error", error);
                respond(r.client, v);
            };
            if (!r.body.is_object())
                return reply_status("error", "request is not a JSON object");
            if (r.body.get_string("v") != kAskProtocol)
                return reply_status("incompatible", "this y-run speaks " + std::string(kAskProtocol));
            if (const std::string run = r.body.get_string("run"); !run.empty() && run != run_)
                return reply_status("unavailable", "run " + run + " is no longer connected; agent '" + agent_ +
                                                       "' is another run now");
            const std::string op = r.body.get_string("op");

            if (op == "hello")
            {
                auto v = json::Value::object();
                v.set("v", kAskProtocol);
                v.set("status", "ok");
                v.set("agent", agent_);
                v.set("run", run_);
                v.set("mode", mode_name(opts_.mode));
                v.set("online", online_);
                auto s = json::Value::array();
                for (const auto &id : granted_)
                    s.push_back(id);
                v.set("sessions", s);
                respond(r.client, v);
                return;
            }
            if (op == "step")
            {
                auto v = steps_.handle(r.body);
                v.set("v", kAskProtocol);
                return respond(r.client, v);
            }
            if (op == "answer")
            {
                // The program's own final answer to a turn (its hook, through
                // `y-run hook` — Claude Code's Stop): every phone gets it,
                // live screen or not, as plain markdown in new messages that
                // are never updated afterwards, and it is the last word: the
                // live snapshot above it shows the final screen and stops,
                // and no new one follows until the next input. While offline
                // it is queued. The hook is not kept waiting. It is program
                // output like any other: redacted before it leaves.
                const std::string raw_text = r.body.get_string("text");
                const std::string raw_error = r.body.get_string("error");
                if (raw_text.size() > kMaxAnswerBytes || raw_error.size() > kMaxAnswerBytes - raw_text.size())
                    return reply_status("error", "answer exceeds 10 MiB (text and errors combined)");
                const std::string text = output_->redact_text(raw_text);
                const std::string error = trim(output_->redact_text(raw_error));
                if (trim(text).empty() && error.empty())
                    return reply_status("error", "answer needs text");
                std::vector<std::string> msgs;
                constexpr std::size_t parts = std::numeric_limits<std::size_t>::max();
                if (!error.empty())
                {
                    for (auto &m : format_answer(agent_ + " stopped: " + neutralize(error),
                                                 agent_, profile_.limits.message_bytes, parts))
                        msgs.push_back(std::move(m));
                }
                for (auto &m : format_answer(text, agent_, profile_.limits.message_bytes, parts))
                    msgs.push_back(std::move(m));
                if (granted_.empty())
                    return reply_status("no_session", "no granted session");
                finish_snapshots();
                snapshots_held_ = true;
                for (const auto &s : granted_)
                {
                    for (std::size_t i = 0; i < msgs.size(); ++i)
                        send(s, msgs[i], SendPurpose::Answer, /*push*/ i == 0);
                }
                if (!hook_answers_)
                    logf("answers come from the program's own hook now; the screen fallback is off");
                hook_answers_ = true;
                audit("", "answer", "ok", error.empty() ? "" : "stopped");
                return reply_status("accepted");
            }
            if (!online_)
                return reply_status("unavailable", "y-run is not connected to yagentd");
            if (granted_.empty())
                return reply_status("no_session", "no granted session");

            if (op == "notify")
            {
                const std::string text = trim(r.body.get_string("text"));
                if (text.empty())
                    return reply_status("error", "notify needs text");
                const std::string priority = r.body.get_string("priority", "normal");
                const bool push = priority != "low";
                const int gid = next_notify_group_++;
                NotifyGroup g;
                g.client = r.client;
                g.outstanding = granted_.size();
                g.deadline = mono_ms() + 30000;
                notify_groups_[gid] = g;
                const std::string body = (priority == "high" ? "\xE2\x9D\x97 " : "") + agent_ +
                                         ": " + neutralize(text);
                keep_asks_ = r.body.get_bool("keep_asks");
                for (const auto &s : granted_)
                    send(s, body, SendPurpose::Notify, push, {}, {}, {}, gid);
                keep_asks_ = false;
                audit("", "notify", "ok");
                return;
            }
            if (op != "ask")
                return reply_status("error", "unknown op '" + op + "'");

            Ask a;
            a.id = "yremote_" + random_code(6);
            a.run = run_;
            a.origin = "api";
            a.kind = r.body.get_string("kind", "approval");
            a.question = trim(r.body.get_string("question"));
            a.multi = r.body.get_bool("multi", false);
            a.allow_other = r.body.get_bool("other", false);
            a.push = r.body.get_string("priority", "normal") != "low";
            a.subject = r.body.get_string("subject");
            if (a.question.empty())
                return reply_status("error", "ask needs a question");
            if (r.body.contains("subject") && !valid_subject(a.subject))
                return reply_status("error", "subject must be 1-" + std::to_string(kMaxSubjectBytes) +
                                                 " bytes without control characters");
            if (a.kind != "approval" && a.kind != "choice" && a.kind != "text" && a.kind != "form")
                return reply_status("error", "kind must be approval, choice, text or form");
            if (const auto *opts = r.body.find("options"); opts && opts->is_array())
            {
                for (const auto &o : opts->items())
                {
                    AskOption opt;
                    opt.key = o.get_string("key");
                    opt.label = o.get_string("label", opt.key);
                    opt.description = trim(o.get_string("description"));
                    if (opt.key.empty())
                        return reply_status("error", "every option needs a key");
                    if (reserved_option_key(opt.key, a.allow_other))
                        return reply_status("error", kReservedOptionKey);
                    a.options.push_back(opt);
                }
            }
            if (const auto *fields = r.body.find("fields"); fields && fields->is_array())
            {
                for (const auto &f : fields->items())
                {
                    std::string why;
                    auto field = parse_field(f, &why);
                    if (!field)
                        return reply_status("error", why);
                    for (const auto &prior : a.fields)
                    {
                        if (lower(prior.key) == lower(field->key))
                            return reply_status("error", "field '" + field->key + "' appears twice");
                    }
                    a.fields.push_back(*field);
                }
            }
            if (a.kind == "approval" && a.options.empty())
                a.options = {{"approve", "Approve"}, {"deny", "Deny"}};
            if ((a.kind == "approval" || a.kind == "choice") && a.options.empty())
                return reply_status("error", "a choice needs options");
            if (a.kind == "form" && a.fields.empty())
                return reply_status("error", "a form needs at least one field");
            if (a.kind == "form" || a.kind == "text")
            {
                a.options.clear();
                a.multi = a.allow_other = false;
            }
            long long timeout = r.body.get_int("timeout", static_cast<long long>(kMaxAskSeconds));
            timeout = std::clamp<long long>(timeout, 5, static_cast<long long>(kMaxAskSeconds));
            a.created_unix = unix_now();
            a.created_mono = mono_ms();
            a.expires_unix = a.created_unix + static_cast<std::uint64_t>(timeout);
            a.expires_mono = a.created_mono + static_cast<std::uint64_t>(timeout) * 1000;
            a.sessions = granted_;
            a.requester = r.client;
            if (!a.subject.empty())
                replace_subject_asks(a.subject);
            post_ask(std::move(a));
        }

        void Wrapper::on_ask_client_gone(int client)
        {
            // The caller went away before an answer: the ask is cancelled.
            for (Ask *a : asks_.for_requester(client))
            {
                a->requester = -1;
                if (a->state == AskState::Pending)
                {
                    a->state = AskState::Cancelled;
                    update_cards(*a);
                    audit("", "ask", "cancelled", a->id);
                }
            }
            for (auto it = notify_groups_.begin(); it != notify_groups_.end();)
                it = it->second.client == client ? notify_groups_.erase(it) : std::next(it);
            if (client != kOnceClient)
                server_.drop(client);
        }

        // -----------------------------------------------------------------
        // Local terminal + child
        // -----------------------------------------------------------------

        void Wrapper::on_pty_readable()
        {
            char buf[65536];
            std::size_t total = 0;
            while (total < 512 * 1024)
            {
                const std::ptrdiff_t n = ipc::read_some(child_.master_fd(), buf, sizeof(buf));
                if (n > 0)
                {
                    pty_closed_ = false;
                    total += static_cast<std::size_t>(n);
                    if (mirror_local_)
                        raw_.write_out(buf, static_cast<std::size_t>(n));
                    const std::string_view chunk(buf, static_cast<std::size_t>(n));
                    output_->on_bytes(chunk, mono_ms());
                    screen_->feed(chunk);
                    if (std::string answers = screen_->take_responses(); !answers.empty())
                        child_.queue_input({std::move(answers)});
                    after_screen_update(mono_ms());
                    continue;
                }
                if (n < 0 && errno == EINTR)
                    continue;
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                {
                    pty_closed_ = false; // open again (a reopened /dev/tty)
                    return;
                }
                // EOF / EIO: the child side closed.
                pty_closed_ = true;
                child_.poll_exit();
                return;
            }
        }

        void Wrapper::on_stdin_readable()
        {
            char buf[kStdinChunk];
            const std::ptrdiff_t n = ipc::read_some(raw_.input_fd(), buf, sizeof(buf));
            if (n <= 0)
            {
                local_tty_ = false; // stdin closed: stop polling it
                return;
            }
            const std::string chunk(buf, static_cast<std::size_t>(n));
            // Always room: stdin is polled only while a chunk fits the queue.
            child_.queue_input({chunk}, 0, /*as_typed*/ true);
            if (is_terminal_report(chunk))
                return; // the terminal answering a query, or focus in/out
            output_->cancel_input_echo();
            // Local input wins: it goes straight through and fences off remote
            // text for a moment (no hidden queue — remote gets "busy"), and a
            // guessed card is void — the prompt it was about may be answered.
            local_active_until_ = mono_ms() + 3000;
            if (chunk.find_first_of("\r\n") != std::string::npos)
                begin_turn(/*prompt*/ true); // submitted on the computer: the phone gets the answer too
            // A message being written does not answer the open questions; the
            // screen tells when it was sent.
            if (prompt_ && prompt_->kind == "questions")
                return;
            if (prompt_ && !prompt_->form.empty())
                withdraw_in_form("answered or changed on the computer", prompt_->form, mono_ms());
            else
                withdraw_heuristic("answered or changed on the computer");
            ++prompt_gen_;
            prompt_since_ = mono_ms();
        }

        void Wrapper::on_signal_byte(int sig)
        {
            switch (static_cast<char>(sig))
            {
            case os::kEventResize:
            {
                os::TermSize ws{};
                if (local_tty_ && raw_.size(ws))
                {
                    child_.resize(ws);
                    output_->set_cols(ws.cols);
                    output_->set_rendered(os::pty_renders_output(), ws.rows);
                    if (screen_)
                        screen_->resize(ws.cols, ws.rows);
                }
                break;
            }
            case os::kEventChild:
                if (have_child_)
                    child_.poll_exit();
                break;
            case os::kEventStop:
                stopping_ = true;
                break;
            default:
                break;
            }
        }

        // -----------------------------------------------------------------
        // Timers
        // -----------------------------------------------------------------

        void Wrapper::timers()
        {
            const std::uint64_t now = mono_ms();
            timer_at_ = 0;

            if (have_child_)
            {
                // Input waiting for a gap (a submit delay, separate key
                // presses). A full terminal takes the rest on POLLOUT (run()).
                child_.flush_input(now);
                wake_at(child_.input_wait_until(now));
            }

            if (have_child_ && output_)
            {
                const bool hold = now < local_active_until_;
                std::uint64_t turn_at = 0;
                if (output_may_send(now, &turn_at))
                {
                    for (auto &m : output_->poll(now, false, hold))
                    {
                        // Routine output never pushes; it rides the next fetch.
                        for (const auto &s : granted_)
                            send(s, m, SendPurpose::Output, false);
                    }
                    wake_at(output_->next_deadline(hold));
                }
                else
                    wake_at(turn_at); // 0 while the last one is in flight: its ack wakes us
                if (hold)
                    wake_at(local_active_until_); // the held partial line, once typing stops
            }

            for (Ask *a : asks_.expire(now))
            {
                logf("ask %s expired", a->id.c_str());
                finish_ask(*a);
            }

            wake_at(asks_.next_deadline());
            resend_unconfirmed(now);

            for (auto it = notify_groups_.begin(); it != notify_groups_.end();)
            {
                if (now >= it->second.deadline)
                {
                    auto r = json::Value::object();
                    r.set("status", it->second.delivered ? "delivered" : "unavailable");
                    r.set("sessions", it->second.delivered);
                    respond(it->second.client, r);
                    it = notify_groups_.erase(it);
                }
                else
                {
                    wake_at(it->second.deadline);
                    ++it;
                }
            }

            // Retries (same message_id — idempotent at the daemon).
            for (auto &[corr, p] : sends_)
            {
                if (p.retry_at != 0 && now >= p.retry_at && online_)
                    flush_send(corr);
                if (p.retry_at != 0 && online_)
                    wake_at(p.retry_at);
            }

            if (online_ && now >= heartbeat_at_)
            {
                plugin::Frame hb;
                hb.kind = plugin::Kind::Heartbeat;
                hb.correlation_id = stream_.next_correlation();
                hb.payload = plugin::HeartbeatRequest{};
                (void)stream_.send(hb);
                heartbeat_at_ = now + 15000;
            }
            if (online_)
                wake_at(heartbeat_at_);

            if (!online_ && now >= reconnect_at_)
            {
                if (connect_stream(false))
                {
                    logf("reconnected");
                    audit("", "online", "ok");
                    carded_gen_ = 0; // a prompt still showing gets a fresh card (offline expired the old)
                    // What waited for the daemon goes first, in the order it
                    // was sent (the daemon stamps messages as it takes them)...
                    for (auto &[corr, p] : sends_)
                    {
                        if (p.retry_at != 0)
                            flush_send(corr);
                    }
                    // ...then the cards that expired meanwhile close on the
                    // phones too (they could not be told while offline).
                    for (const auto &id : offline_expired_)
                    {
                        if (Ask *a = asks_.find(id))
                            update_cards(*a);
                    }
                    offline_expired_.clear();
                }
                else
                {
                    reconnect_backoff_ms_ = std::min(reconnect_backoff_ms_ * 2, 30000);
                    reconnect_at_ = now + static_cast<std::uint64_t>(reconnect_backoff_ms_);
                }
            }
            if (!online_)
                wake_at(reconnect_at_);

            if (have_child_ && screen_ && !exit_code_)
            {
                update_screen_state(now);
                detect(now);
                snapshots(now, false);
                prompt_notice(now);
                results(now, false);
            }

            // A card opened or closed, the program looks blocked or busy
            // again, or the shell's prompt changed (a cd): the start
            // message's status says so.
            if (const std::string key = waiting_state() + "/" + card_origin() + "/" + status_prompt();
                online_ && !once_ && key != status_key_ && !status_op_.empty())
            {
                status_key_ = key;
                for (const auto &[s, op] : status_op_)
                    send(s, status_text("started"), SendPurpose::StatusUpdate, /*push*/ false,
                         status_attachments(exit_code_ ? "exited" : "running"), op);
            }

            apply_held_answer(now);
            type_pending_text(now);
            submit_echoed_answer(now);

            // A guessed answer was typed: is the prompt still there?
            if (verify_ && now < verify_->at)
                wake_at(verify_->at);
            else if (verify_)
            {
                if (prompt_ && prompt_gen_ == verify_->prompt_gen)
                {
                    // The same prompt after the answer: the next question of
                    // a queue that reads the same (Claude's permission
                    // requests, "8 of 9"), or the program did not take the
                    // keys. Either way it is open and gets a card of its
                    // own — without one, phone text would be refused (a menu
                    // is open) and nothing could answer it.
                    ++prompt_gen_;
                    prompt_since_ = now;
                    if (screen_->generation() == verify_->screen_gen)
                    {
                        send(verify_->session,
                             agent_ + ": the prompt is still on the screen after the answer \xE2\x80\x94 " +
                                 (prompt_->kind == "secret"
                                      ? "the program may still be checking it. /"
                                      : "the profile's answer keys may not fit this program version. /") +
                                 agent_ + " /screen show shows it.",
                             SendPurpose::Reply, false);
                        audit(verify_->session, "answer", "unconfirmed", verify_->ask_id);
                        logf("answer %s typed but the prompt is still shown (profile %s@%s)",
                             verify_->ask_id.c_str(), profile_.name.c_str(), profile_.version.c_str());
                    }
                    else
                        logf("answer %s typed; the same prompt is shown again: a new card", verify_->ask_id.c_str());
                    detect(now);
                }
                verify_.reset();
            }

            if (kill_escalate_at_ && now >= kill_escalate_at_)
            {
                child_.kill_group();
                kill_escalate_at_ = 0;
            }
            wake_at(kill_escalate_at_);
        }

        // -----------------------------------------------------------------
        // The screen: snapshots instead of lines
        // -----------------------------------------------------------------

        void Wrapper::after_screen_update(std::uint64_t now)
        {
            if (screen_->generation() != screen_gen_seen_)
            {
                screen_gen_seen_ = screen_->generation();
                screen_changed_ms_ = now;
                if (snapshot_dirty_ == 0)
                    snapshot_dirty_ = now;
                if (snapshot_soon_ && soon_dirty_ == 0)
                    soon_dirty_ = now;
            }
            // auto: the cursor going back up three times within 2 s is a
            // program redrawing in place (a TUI that keeps the main screen,
            // multi-line progress). Line mirroring would turn that into noise.
            const std::uint64_t up = screen_->upward_moves();
            for (std::uint64_t i = upward_seen_; i < up && upward_times_.size() < 16; ++i)
                upward_times_.push_back(now);
            upward_seen_ = up;
            while (!upward_times_.empty() && upward_times_.front() + 2000 < now)
                upward_times_.pop_front();
            if (render_ == "auto" && upward_times_.size() >= 3)
                redraw_until_ = now + 10000;
            update_screen_state(now);
        }

        void Wrapper::update_screen_state(std::uint64_t now)
        {
            const bool want = render_ == "screen" || screen_->alt_screen() ||
                              (render_ == "auto" && now < redraw_until_);
            if (render_ == "auto" && now < redraw_until_)
                wake_at(redraw_until_); // the redraws may have ended by then
            if (want == screen_state_)
                return;
            screen_state_ = want;
            output_->set_screen_mode(want, /*keep_pending*/ screen_->alt_screen());
            if (want)
                logf("screen snapshots on (%s)", screen_->alt_screen() ? "full-screen program"
                                                 : render_ == "screen" ? "profile"
                                                                       : "in-place redraws");
            else
            {
                close_snapshots();
                logf("screen snapshots off");
            }
        }

        // One message per session shows the screen for a turn; until the
        // turn's final answer or the program exiting (or /screen) it is
        // updated in place (`replace`, no push), whatever follows it in that
        // chat, at most once per snapshot interval and only when the screen
        // changed.
        // application/vnd.y.screen+json — what makes a message a screen
        // snapshot for the apps (the text stays the fallback). `live` is false
        // on the last update before the program exits or the screen state ends.
        plugin::Attachment Wrapper::screen_tag(bool live) const
        {
            auto v = json::Value::object();
            v.set("v", 1);
            v.set("agent", agent_);
            v.set("run", run_);
            v.set("cols", screen_ ? screen_->cols() : 0);
            v.set("rows", screen_ ? screen_->rows() : 0);
            v.set("live", live);
            return {"application/vnd.y.screen+json", b64(v.dump()), ""};
        }

        // The open snapshots stop being live: each gets one last update that
        // says so, then the next snapshot starts a new message.
        void Wrapper::close_snapshots()
        {
            for (auto &[s, live] : live_)
            {
                if (live.open && live.tagged_live && online_ &&
                    std::find(granted_.begin(), granted_.end(), s) != granted_.end())
                    send(s, live.text, SendPurpose::Snapshot, /*push*/ false, {screen_tag(false)}, live.op);
                live.open = false;
                live.tagged_live = false;
            }
        }

        // The open snapshots show the screen as it is now, no longer live,
        // and are closed — when an answer ends the turn. A phone without an
        // open one gets none: the answer says it.
        void Wrapper::finish_snapshots()
        {
            if (!screen_ || !online_)
                return;
            const std::string text = snapshot_text();
            for (auto &[s, live] : live_)
            {
                if (live.open && std::find(granted_.begin(), granted_.end(), s) != granted_.end())
                    snapshot_to(s, text, /*live*/ false);
            }
            snapshot_gen_ = screen_->generation();
            close_snapshots();
        }

        void Wrapper::snapshots(std::uint64_t now, bool force, bool live_tag)
        {
            if (!screen_ || !online_ || !screen_state_ || (snapshots_held_ && !force) ||
                screen_->generation() == snapshot_gen_)
                return;
            const bool soon = soon_dirty_ != 0; // see snapshot_soon_
            if (!force)
            {
                const auto interval = static_cast<std::uint64_t>(profile_.limits.snapshot_interval_ms);
                if (!soon && now < snapshot_at_ + interval)
                    return wake_at(snapshot_at_ + interval);
                // Settled for a moment, or changing nonstop for a whole
                // interval (half a second, after input: a spinner never settles).
                const std::uint64_t since = soon ? soon_dirty_ : snapshot_dirty_;
                const std::uint64_t nonstop = soon ? 500 : interval;
                if (now < screen_changed_ms_ + 300 && now < since + nonstop)
                    return wake_at(std::min(screen_changed_ms_ + 300, since + nonstop));
            }
            const std::string text = snapshot_text();
            snapshot_gen_ = screen_->generation();
            snapshot_at_ = now;
            snapshot_dirty_ = 0;
            if (soon)
            {
                snapshot_soon_ = false;
                soon_dirty_ = 0;
            }
            for (const auto &s : granted_)
            {
                if (screen_shown(s))
                    snapshot_to(s, text, live_tag);
            }
        }

        // One session's snapshot: its open message updated in place, or a new
        // message when it has none open.
        void Wrapper::snapshot_to(const std::string &s, const std::string &text, bool live_tag)
        {
            auto &live = live_[s];
            if (live.open && live.text == text && live.tagged_live == live_tag)
                return;
            if (live.open)
                send(s, text, SendPurpose::Snapshot, /*push*/ false, {screen_tag(live_tag)}, live.op);
            else
            {
                live.op = send(s, text, SendPurpose::Snapshot, /*push*/ false, {screen_tag(live_tag)});
                live.open = true;
            }
            live.text = text;
            live.tagged_live = live_tag;
        }

        std::string Wrapper::snapshot_text() const
        {
            return format_snapshot(screen_view(static_cast<std::size_t>(profile_.limits.screen_lines), /*grid*/ true),
                                   agent_ + " \xC2\xB7 screen", profile_.limits.message_bytes);
        }

        bool Wrapper::screen_shown(const std::string &session) const
        {
            const auto it = screen_shown_.find(session);
            return it == screen_shown_.end() ? profile_.live_screen : it->second;
        }

        // Input went to the program: what it shows once it settles answers it.
        // `prompt`: the input submitted something (text, Enter), so the same
        // answer as before is a new reply; keys alone only redraw.
        void Wrapper::begin_turn(bool prompt)
        {
            ++turn_;
            if (prompt)
                prompt_turn_ = turn_;
            if (output_)
                output_->new_prompt(); // a fresh output budget
            snapshots_held_ = false;   // the live screen follows the new turn
            snapshot_soon_ = true;     // and shows the reaction at once
            soon_dirty_ = 0;
            if (screen_)
                result_gen_ = screen_->generation(); // only what changes from here
        }

        // The fallback for programs that do not hand over their answers (no
        // launch hook): a phone with the live screen hidden still gets one
        // answer per input. Once the screen has settled after input (quiet
        // for result.idle_ms, no card or notice up, nobody typing), the part
        // of it that answers the input goes out as a chat message — never a
        // screen — and is never rewritten: later changes without new input
        // (scrolling, a clock) are ignored. It is only what is visible, so a
        // long answer arrives as its tail. `final`: the program exited.
        void Wrapper::results(std::uint64_t now, bool final)
        {
            if (hook_answers_ || !screen_ || !online_ || !screen_state_ || (turn_ == 0 && !final))
                return;
            if (!final)
            {
                if ((prompt_ && prompt_->kind != "questions") || !notice_key_.empty() ||
                    screen_->generation() == result_gen_)
                    return;
                if (const std::uint64_t settled = std::max(local_active_until_,
                                                           screen_changed_ms_ + static_cast<std::uint64_t>(profile_.result.idle_ms));
                    now < settled)
                    return wake_at(settled);
            }
            bool wanted = false;
            for (const auto &s : granted_)
                wanted = wanted || !screen_shown(s);
            if (!wanted)
                return;
            result_gen_ = screen_->generation();

            const auto rows = output_->redact_rows(screen_->text_rows(), screen_->wrapped_rows());
            bool cut = false;
            const auto answer = result_rows(rows, result_input_ ? &*result_input_ : nullptr, &cut,
                                            result_echo_ ? &*result_echo_ : nullptr, profile_.result.side_panel);
            const std::string text = format_result(answer, cut, profile_.limits.message_bytes,
                                                   screen_->cols());
            if (text.empty())
                return;
            bool sent = false;
            for (const auto &s : granted_)
            {
                if (screen_shown(s))
                    continue;
                auto &r = results_[s];
                if (r.turn == turn_ && (!final || r.text == text))
                    continue; // one answer per input, never rewritten
                if (r.text == text && r.turn >= prompt_turn_)
                    continue; // nothing submitted since: a redraw, not a new reply
                sent = true;
                send(s, text, SendPurpose::Result, /*push*/ true); // what the phone was waiting for
                r.turn = turn_;
                r.text = text;
            }
            if (sent)
                audit("", "result", "ok", final ? "final" : "");
        }

        // The bottom `max_rows` rows of the screen, redacted, without blank
        // rows at the ends or runs of them inside. `grid`: the rows as drawn,
        // for a screen snapshot — the apps lay it out column for column and
        // never rewrap it, so phone_row()'s shortened rules and stripped
        // borders would shift what is beside them (a box next to a menu).
        // Otherwise through phone_row(), for chat text, which wraps.
        std::vector<std::string> Wrapper::screen_view(std::size_t max_rows, bool grid) const
        {
            if (!screen_)
                return {};
            // Redacted before blank rows are tidied away, so rows the
            // terminal wrapped are still next to each other.
            auto rows = screen_->text_rows();
            if (!grid)
            {
                for (auto &r : rows)
                    r = phone_row(r);
            }
            rows = tidy_rows(output_->redact_rows(rows, screen_->wrapped_rows()));
            if (rows.size() > max_rows)
                rows.erase(rows.begin(), rows.end() - static_cast<std::ptrdiff_t>(max_rows));
            return rows;
        }

        // -----------------------------------------------------------------
        // Guessed prompts (profile "asks")
        // -----------------------------------------------------------------

        void Wrapper::detect(std::uint64_t now)
        {
            if (!profile_.asks.any())
                return;
            // Mid-frame (a synchronized update), the screen is half redrawn:
            // wait for the frame — or a second, if it never ends.
            if (screen_->synchronized_update())
            {
                if (!sync_since_)
                    sync_since_ = now;
                if (now < sync_since_ + 1000)
                    return wake_at(sync_since_ + 1000);
            }
            else
                sync_since_ = 0;
            // A program turns the echo off without printing a byte, often just
            // after its question: look again once its output has paused.
            // Not more often: on Windows a helper process reads the mode.
            bool hidden_changed = false;
            if (profile_.asks.secret.enabled)
            {
                if (now >= hidden_read_ms_ + kModeSettleMs)
                {
                    const HiddenInput before = hidden_;
                    hidden_ = hidden_input();
                    hidden_read_ms_ = now;
                    hidden_changed = hidden_ != before;
                    secret_wanted_ = secret_wanted_ && child_.echo_off();
                }
                if (now < screen_changed_ms_ + kModeSettleMs)
                    wake_at(screen_changed_ms_ + kModeSettleMs);
            }
            if (screen_->generation() != detected_screen_gen_ || hidden_changed)
            {
                detected_screen_gen_ = screen_->generation();
                auto p = prompt_on_screen(hidden_);
                if (p)
                    keep_text_option(*p, prompt_);
                track_questions(p, now);
                std::string sig = p ? p->signature : std::string{};
                if (sig == prompt_sig_)
                {
                    prompt_ = std::move(p); // the same prompt (its cursor may have moved)
                    prompt_change_.reset(); // a broken frame, mended
                }
                else if (!prompt_change_ || prompt_change_->sig != sig)
                    prompt_change_ = PromptChange{std::move(sig), std::move(p), now};
                else
                    prompt_change_->prompt = std::move(p);
            }
            if (prompt_change_ && now < prompt_change_->since + kPromptSettleMs)
                return wake_at(prompt_change_->since + kPromptSettleMs); // no card while it settles
            if (prompt_change_)
            {
                // A new prompt generation: whatever was guessed before no
                // longer describes the screen.
                PromptChange change = std::move(*prompt_change_);
                prompt_change_.reset();
                auto &p = change.prompt;
                prompt_sig_ = change.sig;
                ++prompt_gen_;
                prompt_since_ = change.since;
                const char *note = "the prompt is gone from the screen (answered on the computer, or it changed)";
                // Another question of the same form, or a frame without
                // any prompt in between: quietly, until the screen settles.
                const std::string left = prompt_ && !prompt_->form.empty() ? prompt_->form : quiet_form_;
                if (!left.empty() && (!p || p->form == left))
                    withdraw_in_form(note, left, now);
                else
                {
                    tell_quiet_withdrawals();
                    withdraw_heuristic(note);
                }
                prompt_ = std::move(p);
            }
            const bool questions = prompt_ && prompt_->kind == "questions";
            if (questions_ && questions_->gone_since && !questions)
            {
                if (now < questions_->gone_since + kPromptSettleMs)
                    wake_at(questions_->gone_since + kPromptSettleMs);
                else
                    questions_.reset();
            }
            // The form is no longer on the settled screen: its quietly
            // withdrawn cards are withdrawn on the phone too.
            if (!quiet_withdrawn_.empty() && (!prompt_ || prompt_->form != quiet_form_))
            {
                if (now < quiet_until_)
                    wake_at(quiet_until_);
                else
                    tell_quiet_withdrawals();
            }
            if (!prompt_ || carded_gen_ == prompt_gen_ || !online_ || granted_.empty())
                return;
            if (questions && (!questions_ || questions_->answered))
                return; // the screen is about to drop them
            // Its text option selected: the program waits for text there, as
            // in its input box — no card; phone text is typed into it.
            if (prompt_->text_option >= 0 && prompt_->cursor == prompt_->text_option)
                return;
            // The prompt must sit unchanged for a moment, with nobody typing.
            const int idle_ms = prompt_->kind == "secret" ? std::min(profile_.asks.idle_ms, kSecretIdleMs)
                                                          : profile_.asks.idle_ms;
            if (const std::uint64_t settled = std::max(prompt_since_ + static_cast<std::uint64_t>(idle_ms),
                                                       local_active_until_);
                now < settled)
                return wake_at(settled);
            carded_gen_ = prompt_gen_;
            raise_heuristic();
        }

        // Keeps questions_ in step with the prompt just read, and drops the
        // prompt once its answers were typed: until the program takes the
        // message, its questions still look open.
        void Wrapper::track_questions(std::optional<DetectedPrompt> &p, std::uint64_t now)
        {
            if (!p || p->kind != "questions")
            {
                if (!questions_)
                    return;
                if (p) // a menu over them
                    questions_->gone_since = 0;
                else if (!questions_->gone_since)
                    questions_->gone_since = now;
                return;
            }
            if (!questions_ || questions_->prompt.signature != p->signature)
            {
                OpenQuestions fresh;
                // More questions in the same turn: go on after the old ones.
                if (questions_ && questions_->prompt.asked_after == p->asked_after &&
                    questions_->prompt.questions.size() < p->questions.size() &&
                    std::equal(questions_->prompt.questions.begin(), questions_->prompt.questions.end(),
                               p->questions.begin()))
                {
                    fresh.next = questions_->answered ? questions_->prompt.questions.size() : questions_->next;
                    fresh.message = questions_->answered ? std::string{} : questions_->message;
                }
                fresh.prompt = *p;
                questions_ = std::move(fresh);
            }
            questions_->gone_since = 0;
            if (questions_->answered)
                p.reset();
        }

        // The card for the open question whose turn it is: its suggestions,
        // and "Other" for an answer of one's own.
        DetectedPrompt Wrapper::question_prompt() const
        {
            const auto &all = questions_->prompt.questions;
            const OpenQuestion &q = all[questions_->next];
            DetectedPrompt p;
            p.kind = q.options.empty() ? "text" : "menu";
            p.question = q.title;
            if (all.size() > 1)
                p.detail.push_back("Question " + std::to_string(questions_->next + 1) + " of " +
                                   std::to_string(all.size()));
            p.detail.insert(p.detail.end(), questions_->prompt.detail.begin(), questions_->prompt.detail.end());
            if (!q.options.empty())
            {
                p.labels = q.options;
                p.text_option = static_cast<int>(p.labels.size());
                p.labels.push_back("Other");
            }
            return p;
        }

        void Wrapper::raise_heuristic()
        {
            const DetectedPrompt p = prompt_->kind == "questions" ? question_prompt() : *prompt_;
            // Mirror mode: the phone may not answer. A prompt no key answers
            // (buttons whose selection the screen does not show, checkboxes
            // without a submit row): neither can a card. Either way, say
            // input is needed.
            // A field waiting for text (crush's free-text question): the
            // answer is typed there, so a text card.
            const bool answerable = p.kind == "text" || p.kind == "secret" ||
                                    (p.multi ? !answer_keys_multi(p, {}, profile_.asks).empty()
                                             : !answer_keys(p, 0, profile_.asks, child_.line_input()).empty());
            if (opts_.mode < Mode::Approve || !answerable)
            {
                auto rows = screen_view(10);
                std::string body = agent_ + ": input may be needed (inferred from the screen):\n";
                for (auto &m : format_output(rows, agent_, profile_.limits.message_bytes))
                {
                    for (const auto &s : granted_)
                        send(s, body + m, SendPurpose::Notice, true);
                    body.clear();
                }
                audit("", "notice", "ok",
                      opts_.mode < Mode::Approve ? "prompt in mirror mode" : "prompt without answer keys");
                return;
            }
            // Terminal text is untrusted: redacted and neutralised like output.
            // Redacted as on the screen: a match the terminal wrapped onto the
            // next row is cut from the card's text, each piece of it.
            const auto rows = screen_->text_rows();
            const auto hits = output_->redact_hits(rows, screen_->wrapped_rows());
            auto clean = [&](const std::string &t)
            { return neutralize(output_->redact_screen_text(t, rows, hits)); };
            Ask a;
            a.id = "yremote_" + random_code(6);
            a.run = run_;
            a.origin = "heuristic";
            a.secret = p.kind == "secret";
            a.kind = a.secret || p.kind == "text" ? "text" : "choice";
            a.question = clean(p.question);
            for (const auto &row : p.detail)
                a.detail += (a.detail.empty() ? "" : "\n") + clean(row);
            // A single choice's text option ("Type something."): not an option
            // of the card but its "Other", whose text is typed into it
            // (apply_heuristic). Keys stay the screen's numbers.
            const bool text_other = !p.multi && p.text_option >= 0 &&
                                    static_cast<std::size_t>(p.text_option) < p.labels.size();
            for (std::size_t i = 0; i < p.labels.size(); ++i)
            {
                if (text_other && static_cast<int>(i) == p.text_option)
                    continue;
                a.options.push_back({std::to_string(i + 1), clean(p.labels[i]),
                                     i < p.descriptions.size() ? clean(p.descriptions[i]) : std::string{}});
            }
            a.allow_other = text_other;
            a.multi = p.multi;
            a.push = true;
            a.created_unix = unix_now();
            a.created_mono = mono_ms();
            a.expires_unix = a.created_unix + kMaxAskSeconds;
            a.expires_mono = a.created_mono + kMaxAskSeconds * 1000;
            a.sessions = granted_;
            a.prompt_gen = prompt_gen_;
            a.prompt_signature = prompt_sig_;
            // Its form's quietly withdrawn cards give way to this one.
            if (!quiet_withdrawn_.empty() && p.form == quiet_form_)
                quiet_withdrawn_.clear();
            else
                tell_quiet_withdrawals();
            post_ask(std::move(a));
            snapshot_at_ = 0; // the live screen shows the dialog now, with its card
        }

        void Wrapper::withdraw_heuristic(const std::string &note, bool quiet)
        {
            for (Ask *a : asks_.pending())
            {
                if (a->origin != "heuristic")
                    continue;
                a->state = AskState::Cancelled;
                a->outcome_note = note;
                if (quiet)
                    quiet_withdrawn_.push_back(a->id);
                else
                    update_cards(*a);
                audit("", "ask", "withdrawn", a->id + (quiet ? " (another question of its form)" : ""));
            }
        }

        void Wrapper::withdraw_in_form(const std::string &note, const std::string &form, std::uint64_t now)
        {
            if (form != quiet_form_)
                tell_quiet_withdrawals();
            withdraw_heuristic(note, /*quiet*/ true);
            quiet_form_ = form;
            quiet_until_ = now + static_cast<std::uint64_t>(profile_.asks.idle_ms);
        }

        void Wrapper::tell_quiet_withdrawals()
        {
            for (const auto &id : quiet_withdrawn_)
            {
                if (Ask *a = asks_.find(id); a && a->state == AskState::Cancelled)
                    update_cards(*a);
            }
            quiet_withdrawn_.clear();
            quiet_form_.clear();
        }

        // "Input may be needed": a profile pattern near the bottom of a quiet
        // screen that is not a recognised prompt. A hint with the last rows —
        // never a guessed card. Once per prompt.
        void Wrapper::prompt_notice(std::uint64_t now)
        {
            if (!profile_.prompt_notice || notice_res_.empty() || !online_ || prompt_)
                return;
            // A new notice waits for a quiet screen. One that is up is
            // re-checked on every change: once its row is gone the program
            // no longer looks blocked, and the status says so.
            const std::uint64_t quiet_at = screen_changed_ms_ + static_cast<std::uint64_t>(profile_.prompt_idle_ms);
            const bool quiet = now >= quiet_at;
            if (!quiet)
                wake_at(quiet_at);
            if (!quiet && (notice_key_.empty() || screen_->generation() == notice_gen_))
                return;
            notice_gen_ = screen_->generation();
            const auto rows = screen_view(static_cast<std::size_t>(screen_->rows()));
            // row_text(-1) is "": a hidden cursor's row says nothing.
            std::vector<std::string> look{output_->redact(screen_->row_text(screen_->shown_cursor_row()))};
            for (std::size_t i = rows.size(), n = 0; i > 0 && n < 3; --i)
            {
                if (!rows[i - 1].empty())
                {
                    look.push_back(rows[i - 1]);
                    ++n;
                }
            }
            std::string hit;
            for (const auto &row : look)
            {
                for (const auto &re : notice_res_)
                {
                    if (hit.empty() && !row.empty() && std::regex_search(row, re))
                        hit = row;
                }
            }
            if (hit.empty())
            {
                notice_key_.clear();
                return;
            }
            if (hit == notice_key_ || !quiet)
                return;
            notice_key_ = hit;
            std::vector<std::string> last(rows.end() - static_cast<std::ptrdiff_t>(std::min<std::size_t>(rows.size(), 8)),
                                          rows.end());
            std::string body = agent_ + ": input may be needed (inferred from the screen):\n";
            for (auto &m : format_output(last, agent_, profile_.limits.message_bytes))
            {
                for (const auto &s : granted_)
                    send(s, body + m, SendPurpose::Notice, true);
                body.clear();
            }
            audit("", "notice", "ok");
        }

        // -----------------------------------------------------------------
        // Text
        // -----------------------------------------------------------------

        std::string Wrapper::status_text(const char *state) const
        {
            std::string out;
            if (state && std::string(state) == "started")
            {
                out = "\xE2\x96\xB6 " + agent_ + (have_child_ ? " \xC2\xB7 running `" + command_text_ + "`" : " \xC2\xB7 ready for questions and notifications (no program)");
            }
            else
            {
                out = agent_ + " \xC2\xB7 ";
                if (!have_child_)
                    out += "ready for questions and notifications (no program)";
                else if (exit_code_)
                    out += "exited with code " + std::to_string(*exit_code_);
                else
                {
                    const std::uint64_t quiet = mono_ms() - std::max(output_->last_output_ms(), started_ms_);
                    out += "running `" + command_text_ + "`, last output " + duration_text(quiet) + " ago";
                }
            }
            out += "\nMode: " + std::string(mode_name(opts_.mode)) + " \xC2\xB7 Run: " + run_ +
                   "\nProfile: " + profile_.name + " " + profile_.version;
            if (const std::size_t open = asks_.pending_count())
                out += "\nQuestions awaiting an answer: " + std::to_string(open);
            else if (waiting_state() == "input")
                out += "\nThe program may be waiting for input.";
            if (have_child_ && opts_.mode >= Mode::Prompt)
            {
                if (opts_.strict_context)
                    out += "\nReply to this message to send text to the program, or send /" + agent_ + " /input " +
                           run_ + " --text \"...\".";
                else
                    out += "\nSend /" + agent_ + " <text> to type into the program. "
                                                 "Plain text works too; if this chat has other agents, first send /bind " +
                           agent_ + ".";
            }
            if (have_child_ && hook_answers_)
                out += "\nFinal answers arrive as separate messages.";
            else if (have_child_ && !profile_.live_screen)
                out += "\nWhen the live screen is hidden, replies are taken from the screen after output settles.";
            if (have_child_ && !profile_.live_screen)
                out += "\nThe live screen starts hidden. Send /" + agent_ + " /screen show to view it.";
            out += "\nSend /" + agent_ + " /help for available commands.";
            return out;
        }

        json::Value Wrapper::status_json(const char *state) const
        {
            auto v = json::Value::object();
            v.set("v", 1);
            v.set("type", "status");
            v.set("agent", agent_);
            v.set("run", run_);
            // observed activity vs. an API wait vs. an inferred wait, never mixed.
            v.set("state", state);
            v.set("mode", mode_name(opts_.mode));
            v.set("command", command_text_);
            v.set("stop_allowed", opts_.mode >= Mode::Approve && have_child_);
            v.set("kill_allowed", opts_.allow_kill && opts_.mode >= Mode::Prompt && have_child_);
            v.set("profile", profile_.name + "@" + profile_.version);
            // How the phone's input bar should look for this agent (the
            // profile's input.mode: one line, or multi-line prompts).
            auto input = json::Value::object();
            input.set("mode", profile_.input_mode);
            // The program takes files: the phone offers its attachment menu.
            if (have_child_ && profile_.multimedia.read && opts_.mode >= Mode::Prompt)
                input.set("attachments", true);
            v.set("input", input);
            if (const std::string w = waiting_state(); !w.empty())
                v.set("waiting", w);
            if (const std::string o = card_origin(); !o.empty())
                v.set("card_origin", o);
            // The shell's user and folder, for the status bar.
            if (const std::string p = status_prompt(); !p.empty())
                v.set("prompt", p);
            return v;
        }

        std::string Wrapper::status_prompt() const
        {
            return profile_.line_output.prompt_in_status && output_ ? output_->shell_prompt() : std::string{};
        }

        std::string Wrapper::waiting_state() const
        {
            if (asks_.pending_count() > 0)
                return "card"; // someone has to answer a card
            // Inferred: a notice row is on the screen, or (mirror mode) a
            // recognised prompt that got a notice instead of a card.
            if (!notice_key_.empty() ||
                (prompt_ && opts_.mode < Mode::Approve && carded_gen_ == prompt_gen_))
                return "input";
            return {};
        }

        std::string Wrapper::card_origin() const
        {
            if (asks_.pending_count("api") > 0)
                return "api";
            return asks_.pending_count() > 0 ? "heuristic" : "";
        }

        std::vector<plugin::Attachment> Wrapper::status_attachments(const char *state) const
        {
            return {{"application/vnd.y.status+json", b64(status_json(state).dump()), ""},
                    {"application/vnd.y.commands+json", b64(commands_json().dump()), ""}};
        }

        json::Value Wrapper::commands_json() const
        {
            auto v = json::Value::object();
            v.set("v", 1);
            v.set("type", "commands");
            v.set("agent", agent_);
            auto list = json::Value::array();
            auto add = [&](const char *cmd, const char *label, bool needs_run)
            {
                auto c = json::Value::object();
                c.set("command", "/" + agent_ + " " + cmd + (needs_run ? " " + run_ : std::string{}));
                c.set("label", label);
                list.push_back(c);
            };
            add("/status", "Status", false);
            if (have_child_)
                add("/screen", "Screen", false);
            if (have_child_ && opts_.mode >= Mode::Approve)
                add("/stop", "Stop", true);
            if (have_child_ && opts_.allow_kill && opts_.mode >= Mode::Prompt)
                add("/kill", "Kill", true);
            if (have_child_ && profile_.multimedia.write && opts_.mode >= Mode::Prompt)
                add("/get", "Get file", false);
            v.set("commands", list);
            return v;
        }

        std::string Wrapper::help_text() const
        {
            const std::string a = "/" + agent_;
            std::string out = agent_ + " commands\nMode: " + mode_name(opts_.mode) + " | Run: " + run_ + "\n\n";
            auto command = [&](const std::string &syntax, const std::string &description)
            {
                out += a + " " + syntax + "\n  " + description + "\n";
            };
            command("/status", "Show activity, run ID and pending questions.");
            if (have_child_)
            {
                command("/screen show", "Show the current screen and follow live updates when available.");
                command("/screen hide", "Hide live updates; answers and question cards still arrive.");
                out += "  /screen alone toggles live updates, or shows a single snapshot.\n";
            }
            if (opts_.mode >= Mode::Approve)
            {
                out += "\nAnswer a question (use the request ID from its card):\n";
                command("/answer ID --select N", "Choose option N; use 1,3 for multiple selections when allowed.");
                command("/answer ID --text \"answer\"", "Send a text answer or an Other response.");
                command("/answer ID --field key=value", "Fill in a form. Repeat --field; combine with --select if needed.");
            }
            if (have_child_ && opts_.mode >= Mode::Approve)
            {
                out += "\nControl the program:\n";
                command("/stop " + run_, "Send the profile's interrupt key (usually Ctrl-C).");
            }
            if (have_child_ && opts_.mode >= Mode::Prompt)
            {
                command("/input " + run_ + " --text \"...\"", "Send text to this run.");
                command("/esc " + run_, "Send Esc, including while a menu is open.");
                command("/return " + run_, "Press Return (also /enter), including while a menu is open.");
                command("/tab " + run_, "Press Tab.");
                command("/up " + run_, "Arrow keys: /up, /down, /left, /right.");
                command("/ctrl KEY " + run_, "Send a Ctrl key; replace KEY with c for Ctrl-C (also /ctrl+c), d for Ctrl-D, etc.");
                command("/alt KEY " + run_, "Alt (Meta) with a key: /alt b, /alt+enter. /cmd KEY is sent as Alt.");
                command("/shift KEY " + run_, "Shift with a key: /shift+tab, /shift up.");
                out += "  Keys combine with text in one message, written \\key or /key:\n  " + a +
                       " \\esc :q! \\return   " + a + " /esc /ctrl c /down /return\n";
                if (opts_.allow_kill)
                    command("/kill " + run_, "Terminate the program and its process group.");
                if (opts_.mode == Mode::Keys)
                    command("/keys " + run_ + " ^C <enter> <up>", "Send a sequence of raw keys.");
                if (profile_.multimedia.write)
                    command("/get FILE", "Send a file to this chat (up to " + human_bytes(plugin::kMaxMediaBytes) +
                                             "). A relative path starts in the program's current directory.");
                if (profile_.multimedia.read)
                    out += std::string("\nAttach a file or picture to send it to the program. It is saved ") +
                           (profile_.multimedia.dir == "cwd"   ? "in the program's current directory"
                            : profile_.multimedia.dir == "tmp" ? "in a private folder under /tmp"
                                                               : "in " + profile_.multimedia.dir) +
                           (profile_.multimedia.prompt.empty()
                                ? "; message text is not used. /put NAME with the file renames it.\n"
                                : ", and its path goes to the program with your message as the prompt.\n");
                out += opts_.strict_context
                           ? "\nTo send plain text or a program command, reply to a message from this run.\n"
                           : "\nSend plain text or " + a + " <text> to type into the program.\n"
                                                           "If this chat has other agents, use /bind " +
                                 agent_ + " for plain text.\n";
                out += "Use " + a + " /command for a program's own command; use //command if its\n"
                                    "name conflicts with a command above.\n";
                out += profile_.input_mode == "line" ? "Send one line per message.\n"
                                                     : "Multiline messages are sent as one prompt.\n";
            }
            out += "\n";
            command("/resume", "Resume input after a connection or message-delivery interruption.");
            out += "Permissions are set on the computer with --mode; they cannot be changed from this chat.";
            return out;
        }

        void Wrapper::audit(const std::string &session, const char *action, const char *outcome,
                            const std::string &reason)
        {
            // Identity, run, versions, action, outcome and reason — never raw
            // answers, prompts or transcripts.
            auto v = json::Value::object();
            v.set("ts", unix_now());
            v.set("agent", agent_);
            v.set("run", run_);
            if (!session.empty())
                v.set("session", short_id(session));
            v.set("action", action);
            v.set("outcome", outcome);
            if (!reason.empty())
                v.set("reason", reason);
            v.set("y_run", kVersion);
            v.set("profile", profile_.name + "@" + profile_.version);
            v.set("mode", mode_name(opts_.mode));
            audit_.write(v.dump());
        }

        // -----------------------------------------------------------------
        // The loop
        // -----------------------------------------------------------------

        int Wrapper::run()
        {
            if (int rc = setup(); rc != 0)
                return rc;
            if (once_)
            {
                AskServer::Request req;
                req.client = kOnceClient;
                if (auto body = json::Value::parse(opts_.once_request))
                    req.body = std::move(*body);
                on_ask_request(req);
                if (opts_.once_until_eof)
                {
                    // Detached: it ends with the process, blocked or not.
                    std::thread([]
                                {
                                    char buf[256];
                                    while (os::read_stdin(buf, sizeof(buf)) > 0)
                                    {
                                    }
                                    os::post_event(g_signal_pipe[1], os::kEventStop); })
                        .detach();
                }
            }

            bool final_flushed = false;
            while (true)
            {
                if (stopping_)
                    break;
                if (have_child_ && child_.exit_code() && !final_flushed)
                {
                    // Drain whatever is left in the PTY, then the final flush
                    // — after the output before it, and the exit after both.
                    on_pty_readable();
                    exit_code_ = child_.exit_code();
                    await_output_turn(mono_ms() + 5000);
                    bool sent_output = false;
                    for (auto &m : output_->poll(mono_ms(), true))
                    {
                        for (const auto &s : granted_)
                            send(s, m, SendPurpose::Output, false);
                        sent_output = true;
                    }
                    if (sent_output)
                        await_output_turn(mono_ms() + 5000);
                    snapshots(mono_ms(), /*force*/ true, /*live*/ false); // the screen it left behind
                    close_snapshots();
                    results(mono_ms(), /*final*/ true); // ...and as an answer where it is hidden
                    const std::string done = "\xE2\x96\xA0 " + agent_ + " \xC2\xB7 `" + command_text_ +
                                             "` exited with code " + std::to_string(*exit_code_) +
                                             " after " + duration_text(mono_ms() - started_ms_);
                    broadcast(done, SendPurpose::Status, /*push*/ true,
                              {{"application/vnd.y.status+json", b64(status_json("exited").dump()), ""}});
                    audit("", "exit", "ok", std::to_string(*exit_code_));
                    final_flushed = true;
                    break;
                }

                std::vector<ipc::PollFd> fds;
                const int idx_wake = static_cast<int>(fds.size());
                fds.push_back({wake_[0], ipc::kPollIn, 0});
                const int idx_sig = static_cast<int>(fds.size());
                fds.push_back({g_signal_pipe[0], ipc::kPollIn, 0});
                int idx_listen = -1;
                if (server_.listen_fd() >= 0)
                {
                    idx_listen = static_cast<int>(fds.size());
                    fds.push_back({server_.listen_fd(), ipc::kPollIn, 0});
                }
                const std::uint64_t now = mono_ms();
                int idx_pty = -1, idx_stdin = -1;
                if (have_child_ && !child_.exit_code() && pty_closed_)
                    on_pty_readable(); // not polled: see pty_closed_
                else if (have_child_ && !child_.exit_code())
                {
                    idx_pty = static_cast<int>(fds.size());
                    const short events = ipc::kPollIn | (child_.wants_write(now) ? ipc::kPollOut : 0);
                    fds.push_back({child_.master_fd(), events, 0});
                }
                if (local_tty_ && child_.queued_input() + kStdinChunk <= PtyChild::kMaxQueuedInput)
                {
                    idx_stdin = static_cast<int>(fds.size());
                    fds.push_back({raw_.input_fd(), ipc::kPollIn, 0});
                }
                const auto clients = server_.clients();
                const int idx_clients = static_cast<int>(fds.size());
                for (const auto &[fd, _] : clients)
                    fds.push_back({fd, ipc::kPollIn, 0});

                // Sleep until the earliest timer timers() reported, and at
                // least once a second. A few milliseconds at least: a timer
                // that stays in the past (a bug) costs a little, not a core.
                constexpr std::uint64_t kMinSleepMs = 5;
                const std::uint64_t next =
                    timer_at_ ? std::min(std::max(timer_at_, now + kMinSleepMs), now + 1000) : now + 1000;
                const int timeout = static_cast<int>(next - now);

                const int pr = ipc::poll_sockets(fds.data(), fds.size(), timeout);
                if (pr < 0 && errno != EINTR)
                {
                    logf("poll: %s", std::strerror(errno));
                    break;
                }
                if (pr > 0)
                {
                    if (fds[idx_sig].revents & ipc::kPollIn)
                    {
                        for (const char ev : os::read_events(g_signal_pipe[0]))
                            on_signal_byte(static_cast<unsigned char>(ev));
                    }
                    if (fds[idx_wake].revents & ipc::kPollIn)
                    {
                        os::drain_events(wake_[0]);
                        on_stream_events();
                    }
                    if (idx_pty >= 0 && (fds[idx_pty].revents & (ipc::kPollIn | ipc::kPollHup | ipc::kPollErr)))
                        on_pty_readable();
                    if (idx_pty >= 0 && (fds[idx_pty].revents & ipc::kPollOut))
                        child_.flush_input(mono_ms(), /*writable*/ true);
                    if (idx_stdin >= 0 && (fds[idx_stdin].revents & (ipc::kPollIn | ipc::kPollHup)))
                        on_stdin_readable();
                    if (idx_listen >= 0 && (fds[idx_listen].revents & ipc::kPollIn))
                        server_.accept_ready();
                    for (std::size_t i = 0; i < clients.size(); ++i)
                    {
                        if (!(fds[idx_clients + static_cast<int>(i)].revents & (ipc::kPollIn | ipc::kPollHup | ipc::kPollErr)))
                            continue;
                        const int client = clients[i].second;
                        bool gone = false;
                        for (const auto &req : server_.read_client(client, &gone))
                            on_ask_request(req);
                        // A client that sent its request and is waiting stays;
                        // one that hung up first cancels what it asked.
                        if (gone && server_.has_client(client))
                            on_ask_client_gone(client);
                    }
                }
                if (have_child_)
                    child_.poll_exit();
                timers();
            }

            const bool ended_by_us = have_child_ && !child_.exit_code();
            if (ended_by_us)
                child_.terminate(); // the wrapper owns the process group
            if (!once_ && !final_flushed)
            {
                // Stopped by a signal (its terminal closed, a kill): the
                // phones must not keep showing a live run with a Stop button.
                std::string done = "\xE2\x96\xA0 " + agent_ + " \xC2\xB7 stopped";
                if (have_child_)
                {
                    exit_code_ = child_.exit_code();
                    close_snapshots();
                    done = "\xE2\x96\xA0 " + agent_ + " \xC2\xB7 `" + command_text_ + "` " +
                           (ended_by_us || !exit_code_ ? std::string("stopped with y-run")
                                                       : "exited with code " + std::to_string(*exit_code_)) +
                           " after " + duration_text(mono_ms() - started_ms_);
                }
                broadcast(done, SendPurpose::Status, /*push*/ true,
                          {{"application/vnd.y.status+json", b64(status_json("exited").dump()), ""}});
            }
            teardown(stopping_ ? "signal" : "child exited");
            if (have_child_)
            {
                const int code = child_.exit_code().value_or(exit_code_.value_or(1));
                std::fprintf(stderr, "\ny-run: %s finished (exit %d)\n", agent_.c_str(), code);
                return code;
            }
            return once_ ? once_exit_ : 0;
        }

    } // namespace

    int run_wrapper(const RunOptions &opts)
    {
        Wrapper w(opts);
        return w.run();
    }

} // namespace yrun
