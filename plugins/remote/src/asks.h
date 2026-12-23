// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Exact asks.
//
// An ask is recorded with its id, run handle, origin, options, the sessions it
// was sent to and a monotonic expiry (≤ 2 h). ONE arbiter — AskRegistry::
// claim — validates an answer and atomically moves the ask from pending to
// claimed; the first valid answer wins and every later one gets "already
// answered". Answers go back to the caller over the ask/1 socket; they are
// never typed into the PTY.
//
// States: pending → claimed → applied, or → cancelled / expired / rejected.
// "applied" means the answer was returned to the caller (an exact ask) or
// typed into the terminal (a guessed one) — not that anyone acted on it.
//
// Typed fields ride along with any kind ("form" has fields only): each has a
// type — string, integer, number, boolean or enum — and is validated by the
// arbiter before the answer is accepted. Deny never needs fields.
#pragma once

#include "common.h"
#include "json.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace yrun
{
    // Also the default: a card stays until it is answered, withdrawn or
    // dismissed (a newer message, the agent stopping), or for 2 hours.
    inline constexpr std::uint64_t kMaxAskSeconds = 7200;

    // `yagent ask --subject ID`: what an exact ask is about (a user id, a
    // ticket). A newer ask with the same subject replaces the older open one,
    // here and on the phone. 1–64 bytes, no control characters.
    inline constexpr std::size_t kMaxSubjectBytes = 64;
    bool valid_subject(const std::string &subject);

    // "other" as an answer's key means the free text of allow_other, here and in
    // the apps, so no option may have it (in any case, when both are offered).
    inline bool reserved_option_key(const std::string &key, bool allow_other)
    {
        return key == "other" || (allow_other && lower(key) == "other");
    }
    constexpr const char *kReservedOptionKey =
        "the option key \"other\" is reserved for a free-text answer; give the option another key";

    struct AskOption
    {
        std::string key;
        std::string label;
        std::string description; // optional: a line under the label

        // {key, label} stays enough: no -Wmissing-field-initializers for
        // the optional description.
        AskOption() = default;
        AskOption(std::string k, std::string l, std::string d = {})
            : key(std::move(k)), label(std::move(l)), description(std::move(d))
        {
        }
    };

    struct AskField
    {
        std::string key;
        std::string label;
        std::string type = "string"; // string | integer | number | boolean | enum
        bool required = true;
        std::optional<json::Value> default_value;
        std::vector<std::string> choices; // enum
        std::optional<double> min, max;   // integer / number
        std::string pattern;              // string: ECMAScript, whole value
        std::size_t max_length = 1000;    // string
    };

    // Parse and check one field definition (ask/1 "fields" item). nullopt +
    // *err when it is malformed.
    std::optional<AskField> parse_field(const json::Value &v, std::string *err);
    // "KEY[:TYPE][=DEFAULT]" from `yagent ask --field` (TYPE may be "a|b|c"
    // for an enum; a trailing "?" on KEY makes it optional) → its JSON form.
    std::optional<json::Value> field_from_spec(const std::string &spec, std::string *err);
    // How the text fallback describes a field: "whole number 1–10, default 3".
    std::string describe_field(const AskField &f);

    enum class AskState
    {
        Pending,
        Claimed,
        Applied,
        Rejected,
        Cancelled,
        Expired,
    };

    const char *ask_state_name(AskState s);

    struct Ask
    {
        std::string id;                // "yremote_" + 6 random symbols
        std::string run;               // run handle the ask belongs to
        std::string origin = "api";    // "api" (exact) | "heuristic" (guessed from the screen)
        std::string kind = "approval"; // approval | choice | text | form
        std::string question;
        std::string detail;  // heuristic: what the prompt is about (rows above it)
        std::string subject; // exact asks: what it is about ("" = nothing; see valid_subject)
        std::vector<AskOption> options;
        std::vector<AskField> fields;
        bool multi = false;
        bool allow_other = false;
        // The program hides this input (a password): the answer is typed and
        // then forgotten — no card update, log or result shows it.
        bool secret = false;
        bool push = true;
        std::vector<std::string> sessions; // where the card went
        std::uint64_t created_unix = 0;
        std::uint64_t created_mono = 0; // output after this dismisses an exact card
        std::uint64_t expires_unix = 0; // advisory, shown on the card
        std::uint64_t expires_mono = 0; // the real deadline
        AskState state = AskState::Pending;
        int requester = -1; // ask/1 client that is waiting

        // Per session: the SendText op id of the card (for `replace`) and the
        // mobile id it went out under (for reply_to correlation).
        std::map<std::string, std::string> card_op;
        std::map<std::string, std::string> card_wire;

        // Outcome.
        std::vector<std::string> selected; // option keys
        std::string text;
        json::Value field_values = json::Value::object(); // key → typed value
        std::string answered_by;                          // session id

        // Heuristic asks: the prompt generation and signature the card was
        // raised for. The answer is typed only while both still hold.
        std::uint64_t prompt_gen = 0;
        std::string prompt_signature;
        std::string outcome_note; // why it was withdrawn or not applied

        // The option that means "no" ([X] on a card denies only if one exists).
        std::string deny_key() const;
    };

    struct ClaimResult
    {
        bool ok = false;
        // "unknown_request", "not_for_this_session", "stale_run",
        // "already_answered", "expired", "cancelled", "invalid_selection"
        std::string error;
        std::string detail; // human-readable
        Ask *ask = nullptr;
    };

    class AskRegistry
    {
    public:
        Ask &create(Ask a);
        Ask *find(const std::string &id);
        Ask *find_by_wire(const std::string &wire_id);

        // The single arbiter. Validates session, run, state, expiry and the
        // selection, then moves pending → claimed.
        ClaimResult claim(const std::string &id,
                          const std::string &session_id,
                          const std::string &current_run,
                          const std::vector<std::string> &selects,
                          const std::string &text,
                          std::uint64_t now_mono,
                          const std::vector<std::pair<std::string, std::string>> &fields = {});

        // Pending asks whose deadline passed → Expired. Returns them.
        std::vector<Ask *> expire(std::uint64_t now_mono);
        // Earliest pending deadline, or 0.
        std::uint64_t next_deadline() const;
        std::vector<Ask *> pending();
        std::size_t pending_count() const;
        std::size_t pending_count(const std::string &origin) const; // "api" | "heuristic"
        std::vector<Ask *> for_requester(int requester);
        void erase(const std::string &id);
        std::size_t size() const { return asks_.size(); }

        // Asks kept, resolved ones included (see create()).
        static constexpr std::size_t kMaxKept = 256;

    private:
        std::vector<std::unique_ptr<Ask>> asks_;
    };

    // Text every app can show (and answer from), with or without the card.
    std::string render_ask_text(const Ask &a, const std::string &agent, std::uint64_t now_unix);
    // The replacement text once the ask is resolved.
    std::string render_ask_resolution(const Ask &a, const std::string &agent);
    // application/vnd.y.ask+json, schema v1.
    json::Value ask_card(const Ask &a, const std::string &agent);
    // What `yagent ask` prints.
    json::Value ask_result(const Ask &a);

} // namespace yrun
