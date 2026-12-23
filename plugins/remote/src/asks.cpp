// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Ask registry and rendering — see asks.h.
#include "asks.h"

#include "common.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <regex>

namespace yrun
{
    namespace
    {
        bool valid_key(const std::string &k)
        {
            if (k.empty() || k.size() > 40)
                return false;
            for (const char c : k)
            {
                const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                                (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
                if (!ok)
                    return false;
            }
            return true;
        }

        std::string canonical_type(const std::string &t)
        {
            const std::string l = lower(t);
            if (l == "string" || l == "text" || l.empty())
                return "string";
            if (l == "integer" || l == "int")
                return "integer";
            if (l == "number" || l == "float" || l == "decimal")
                return "number";
            if (l == "boolean" || l == "bool")
                return "boolean";
            if (l == "enum" || l == "choice")
                return "enum";
            return {};
        }

        std::string number_text(double d)
        {
            return json::Value(d).dump();
        }

        // The typed value of `raw` for field `f`, or nullopt + *why.
        std::optional<json::Value> typed_value(const AskField &f, const std::string &raw,
                                               std::string *why)
        {
            const std::string v = trim(raw);
            auto range_ok = [&](double d) -> bool
            {
                if ((f.min && d < *f.min) || (f.max && d > *f.max))
                {
                    *why = "'" + f.key + "' must be " + describe_field(f);
                    return false;
                }
                return true;
            };
            if (f.type == "string")
            {
                if (v.size() > f.max_length)
                {
                    *why = "'" + f.key + "' is longer than " + std::to_string(f.max_length) + " characters";
                    return std::nullopt;
                }
                if (!f.pattern.empty())
                {
                    bool ok = false;
                    try
                    {
                        ok = std::regex_match(v, std::regex(f.pattern));
                    }
                    catch (const std::regex_error &)
                    {
                    }
                    if (!ok)
                    {
                        *why = "'" + f.key + "' does not have the expected format (" + f.pattern + ")";
                        return std::nullopt;
                    }
                }
                return json::Value(v);
            }
            if (f.type == "integer")
            {
                const std::size_t digits_at = (!v.empty() && (v[0] == '-' || v[0] == '+')) ? 1 : 0;
                if (v.size() <= digits_at || v.size() > 16 ||
                    v.find_first_not_of("0123456789", digits_at) != std::string::npos)
                {
                    *why = "'" + f.key + "' must be a whole number";
                    return std::nullopt;
                }
                const long long n = std::stoll(v);
                if (!range_ok(static_cast<double>(n)))
                    return std::nullopt;
                return json::Value(n);
            }
            if (f.type == "number")
            {
                char *end = nullptr;
                const double d = v.empty() ? 0 : std::strtod(v.c_str(), &end);
                if (v.empty() || end != v.c_str() + v.size() || !std::isfinite(d))
                {
                    *why = "'" + f.key + "' must be a number";
                    return std::nullopt;
                }
                if (!range_ok(d))
                    return std::nullopt;
                return json::Value(d);
            }
            if (f.type == "boolean")
            {
                const std::string l = lower(v);
                if (l == "yes" || l == "y" || l == "true" || l == "1" || l == "on")
                    return json::Value(true);
                if (l == "no" || l == "n" || l == "false" || l == "0" || l == "off")
                    return json::Value(false);
                *why = "'" + f.key + "' must be yes or no";
                return std::nullopt;
            }
            // enum: a choice by name (any case), or by its number.
            for (const auto &c : f.choices)
            {
                if (lower(c) == lower(v))
                    return json::Value(c);
            }
            if (!v.empty() && v.size() <= 3 && v.find_first_not_of("0123456789") == std::string::npos)
            {
                const std::size_t idx = static_cast<std::size_t>(std::stoul(v));
                if (idx >= 1 && idx <= f.choices.size())
                    return json::Value(f.choices[idx - 1]);
            }
            *why = "'" + f.key + "' must be " + describe_field(f);
            return std::nullopt;
        }

        std::string value_text(const json::Value &v)
        {
            if (v.is_string())
                return v.as_string();
            if (v.is_bool())
                return v.as_bool() ? "yes" : "no";
            return v.dump();
        }
    } // namespace

    bool valid_subject(const std::string &subject)
    {
        if (subject.empty() || subject.size() > kMaxSubjectBytes)
            return false;
        for (const char c : subject)
        {
            const auto u = static_cast<unsigned char>(c);
            if (u < 0x20 || u == 0x7F)
                return false;
        }
        return true;
    }

    const char *ask_state_name(AskState s)
    {
        switch (s)
        {
        case AskState::Pending:
            return "pending";
        case AskState::Claimed:
            return "claimed";
        case AskState::Applied:
            return "answered";
        case AskState::Rejected:
            return "rejected";
        case AskState::Cancelled:
            return "cancelled";
        case AskState::Expired:
            return "expired";
        }
        return "unknown";
    }

    // -------------------------------------------------------------------------
    // Fields
    // -------------------------------------------------------------------------

    std::optional<AskField> parse_field(const json::Value &v, std::string *err)
    {
        auto fail = [&](const std::string &why) -> std::optional<AskField>
        {
            if (err)
                *err = why;
            return std::nullopt;
        };
        if (!v.is_object())
            return fail("every field is an object with a \"key\"");
        AskField f;
        f.key = v.get_string("key");
        if (!valid_key(f.key))
            return fail("field key '" + f.key + "' must be 1-40 letters, digits, '_', '-' or '.'");
        f.label = trim(v.get_string("label", f.key));
        if (f.label.empty())
            f.label = f.key;
        f.type = canonical_type(v.get_string("type", "string"));
        if (f.type.empty())
            return fail("field '" + f.key + "': type must be string, integer, number, boolean or enum");
        if (const auto *c = v.find("choices"); c && c->is_array())
        {
            for (const auto &item : c->items())
            {
                const std::string s = item.is_string() ? item.as_string() : item.dump();
                if (!trim(s).empty())
                    f.choices.push_back(trim(s));
            }
        }
        if (f.type == "enum" && f.choices.size() < 2)
            return fail("field '" + f.key + "': an enum needs at least two choices");
        if (const auto *m = v.find("min"); m && m->is_number())
            f.min = m->as_number();
        if (const auto *m = v.find("max"); m && m->is_number())
            f.max = m->as_number();
        if (f.min && f.max && *f.min > *f.max)
            return fail("field '" + f.key + "': min is above max");
        f.pattern = v.get_string("pattern");
        if (!f.pattern.empty())
        {
            try
            {
                std::regex re(f.pattern);
            }
            catch (const std::regex_error &)
            {
                return fail("field '" + f.key + "': pattern is not a valid regex");
            }
        }
        if (const long long ml = v.get_int("max_length", 0); ml > 0)
            f.max_length = static_cast<std::size_t>(std::min<long long>(ml, 100000));
        const auto *def = v.find("default");
        f.required = v.get_bool("required", def == nullptr);
        if (def && !def->is_null())
        {
            std::string why;
            const std::string raw = def->is_string() ? def->as_string()
                                    : def->is_bool() ? (def->as_bool() ? "true" : "false")
                                                     : def->dump();
            auto typed = typed_value(f, raw, &why);
            if (!typed)
                return fail("field '" + f.key + "': default: " + why);
            f.default_value = *typed;
        }
        return f;
    }

    std::optional<json::Value> field_from_spec(const std::string &spec, std::string *err)
    {
        std::string left = spec, def;
        bool has_default = false;
        if (const auto eq = spec.find('='); eq != std::string::npos)
        {
            left = spec.substr(0, eq);
            def = spec.substr(eq + 1);
            has_default = true;
        }
        std::string key = left, type = "string";
        if (const auto colon = left.find(':'); colon != std::string::npos)
        {
            key = left.substr(0, colon);
            type = left.substr(colon + 1);
        }
        bool optional = false;
        if (!key.empty() && key.back() == '?')
        {
            optional = true;
            key.pop_back();
        }
        auto v = json::Value::object();
        v.set("key", trim(key));
        if (type.find('|') != std::string::npos)
        {
            v.set("type", "enum");
            auto choices = json::Value::array();
            for (const auto &c : split(type, '|'))
                choices.push_back(trim(c));
            v.set("choices", choices);
        }
        else
            v.set("type", type);
        v.set("required", !optional && !has_default);
        if (has_default)
            v.set("default", def);
        std::string why;
        if (!parse_field(v, &why))
        {
            if (err)
                *err = "--field " + spec + ": " + why;
            return std::nullopt;
        }
        return v;
    }

    std::string describe_field(const AskField &f)
    {
        std::string out;
        if (f.type == "string")
            out = "text";
        else if (f.type == "boolean")
            out = "yes or no";
        else if (f.type == "enum")
        {
            out = "one of ";
            for (std::size_t i = 0; i < f.choices.size(); ++i)
                out += (i ? ", " : "") + f.choices[i];
        }
        else
        {
            out = f.type == "integer" ? "a whole number" : "a number";
            if (f.min && f.max)
                out += " " + number_text(*f.min) + "\xE2\x80\x93" + number_text(*f.max);
            else if (f.min)
                out += " \xE2\x89\xA5 " + number_text(*f.min);
            else if (f.max)
                out += " \xE2\x89\xA4 " + number_text(*f.max);
        }
        if (f.default_value)
            out += ", default " + value_text(*f.default_value);
        else if (f.required)
            out += ", required";
        return out;
    }

    std::string Ask::deny_key() const
    {
        for (const auto &o : options)
        {
            const std::string k = lower(o.key);
            if (k == "deny" || k == "no" || k == "reject")
                return o.key;
        }
        // Guessed menus number their options: "No, and tell Claude ..." denies.
        if (origin == "heuristic")
        {
            for (const auto &o : options)
            {
                const std::string l = lower(o.label);
                if (l == "no" || starts_with(l, "no,") || starts_with(l, "no ") || starts_with(l, "no."))
                    return o.key;
            }
        }
        return {};
    }

    // -------------------------------------------------------------------------
    // Registry
    // -------------------------------------------------------------------------

    Ask &AskRegistry::create(Ask a)
    {
        // A long run raises thousands of cards: the oldest resolved ones go
        // (an answer to one of those is then "unknown"). Keep open cards and
        // claims still waiting for the terminal to accept their answers.
        for (auto it = asks_.begin(); asks_.size() >= kMaxKept && it != asks_.end();)
        {
            if ((*it)->state == AskState::Pending || (*it)->state == AskState::Claimed)
                ++it;
            else
                it = asks_.erase(it);
        }
        asks_.push_back(std::make_unique<Ask>(std::move(a)));
        return *asks_.back();
    }

    Ask *AskRegistry::find(const std::string &id)
    {
        // Typed from a phone: any case ("/answer YREMOTE_abc123").
        const std::string wanted = lower(id);
        for (auto &a : asks_)
        {
            if (lower(a->id) == wanted)
                return a.get();
        }
        return nullptr;
    }

    Ask *AskRegistry::find_by_wire(const std::string &wire_id)
    {
        if (wire_id.empty())
            return nullptr;
        for (auto &a : asks_)
        {
            for (const auto &[_, w] : a->card_wire)
            {
                if (w == wire_id)
                    return a.get();
            }
        }
        return nullptr;
    }

    ClaimResult AskRegistry::claim(const std::string &id,
                                   const std::string &session_id,
                                   const std::string &current_run,
                                   const std::vector<std::string> &selects,
                                   const std::string &text,
                                   std::uint64_t now_mono,
                                   const std::vector<std::pair<std::string, std::string>> &fields)
    {
        ClaimResult r;
        Ask *a = find(id);
        if (!a)
        {
            r.error = "unknown_request";
            r.detail = "no request " + id + " on this agent";
            return r;
        }
        r.ask = a;
        // The id is not a secret: who answers and for which run is checked.
        if (std::find(a->sessions.begin(), a->sessions.end(), session_id) == a->sessions.end())
        {
            r.error = "not_for_this_session";
            r.detail = "request " + id + " was not sent to this conversation";
            return r;
        }
        if (a->run != current_run)
        {
            r.error = "stale_run";
            r.detail = "request " + id + " belongs to an earlier run";
            return r;
        }
        if (a->state == AskState::Pending && now_mono >= a->expires_mono)
            a->state = AskState::Expired;
        switch (a->state)
        {
        case AskState::Pending:
            break;
        case AskState::Claimed:
        case AskState::Applied:
            r.error = "already_answered";
            r.detail = "request " + id + " was already answered";
            return r;
        case AskState::Expired:
            r.error = "expired";
            r.detail = "request " + id + " expired";
            return r;
        case AskState::Cancelled:
        case AskState::Rejected:
            r.error = "cancelled";
            r.detail = "request " + id + " was withdrawn" +
                       (a->outcome_note.empty() ? std::string{} : " (" + a->outcome_note + ")");
            return r;
        }

        auto invalid = [&](const std::string &why) -> ClaimResult
        {
            r.error = "invalid_selection";
            r.detail = why;
            return r;
        };

        // Resolve the selection. Never guess: anything ambiguous is refused.
        std::vector<std::string> keys;
        std::string answer_text = text;
        if (a->kind == "form")
        {
            if (!selects.empty())
                return invalid("this request takes --field values only");
            answer_text.clear();
        }
        else if (a->kind == "text")
        {
            if (a->secret ? answer_text.empty() : trim(answer_text).empty())
                return invalid("this request needs --text \"your answer\"");
        }
        else
        {
            std::vector<std::string> picks;
            for (const auto &sel : selects)
            {
                for (const auto &part : split(sel, ',')) // "--select 1,3"
                {
                    if (!trim(part).empty())
                        picks.push_back(trim(part));
                }
            }
            for (const auto &sel : picks)
            {
                std::string key;
                const bool numeric = !sel.empty() && sel.size() <= 4 &&
                                     sel.find_first_not_of("0123456789") == std::string::npos;
                if (numeric)
                {
                    const std::size_t idx = static_cast<std::size_t>(std::stoul(sel));
                    if (idx >= 1 && idx <= a->options.size())
                        key = a->options[idx - 1].key;
                    else if (a->allow_other && idx == a->options.size() + 1)
                        key = "other";
                }
                else
                {
                    for (const auto &o : a->options)
                    {
                        if (lower(o.key) == lower(sel))
                            key = o.key;
                    }
                    if (key.empty() && a->allow_other && lower(sel) == "other")
                        key = "other";
                }
                if (key.empty())
                    return invalid("'" + sel + "' is not an option of " + id);
                if (std::find(keys.begin(), keys.end(), key) == keys.end())
                    keys.push_back(key);
            }
            // "Other" with only --text.
            if (keys.empty() && a->allow_other && !trim(answer_text).empty())
                keys.push_back("other");
            if (keys.empty())
                return invalid("choose an option with --select N");
            if (!a->multi && keys.size() != 1)
                return invalid("this request takes exactly one option");
            const bool other = std::find(keys.begin(), keys.end(), "other") != keys.end();
            if (other && trim(answer_text).empty())
                return invalid("'Other' needs --text \"...\"");
            if (!other && !a->allow_other)
                answer_text.clear();
        }

        // Typed fields: every value checked, defaults filled in, required
        // ones present — unless the answer is the deny option.
        auto values = json::Value::object();
        for (const auto &[k, raw] : fields)
        {
            const AskField *f = nullptr;
            for (const auto &cand : a->fields)
            {
                if (lower(cand.key) == lower(trim(k)))
                    f = &cand;
            }
            if (!f)
            {
                std::string names;
                for (const auto &cand : a->fields)
                    names += (names.empty() ? "" : ", ") + cand.key;
                return invalid("'" + trim(k) + "' is not a field of " + id +
                               (names.empty() ? std::string(" (it has none)") : " (fields: " + names + ")"));
            }
            if (trim(raw).empty())
                continue; // "--field notes=" leaves it out (a required one is then missing)
            std::string why;
            auto typed = typed_value(*f, raw, &why);
            if (!typed)
                return invalid(why);
            values.set(f->key, *typed);
        }
        const std::string deny = a->deny_key();
        const bool denying = !deny.empty() && keys.size() == 1 && keys[0] == deny;
        auto ordered = json::Value::object();
        for (const auto &f : a->fields)
        {
            if (const auto *v = values.find(f.key))
                ordered.set(f.key, *v);
            else if (f.default_value)
                ordered.set(f.key, *f.default_value);
            else if (f.required && !denying)
                return invalid("'" + f.key + "' is required: --field " + f.key + "=...");
        }

        a->state = AskState::Claimed;
        a->selected = keys;
        a->text = answer_text;
        a->field_values = ordered;
        a->answered_by = session_id;
        r.ok = true;
        return r;
    }

    std::vector<Ask *> AskRegistry::expire(std::uint64_t now_mono)
    {
        std::vector<Ask *> out;
        for (auto &a : asks_)
        {
            if (a->state == AskState::Pending && now_mono >= a->expires_mono)
            {
                a->state = AskState::Expired;
                out.push_back(a.get());
            }
        }
        return out;
    }

    std::uint64_t AskRegistry::next_deadline() const
    {
        std::uint64_t best = 0;
        for (const auto &a : asks_)
        {
            if (a->state == AskState::Pending && (best == 0 || a->expires_mono < best))
                best = a->expires_mono;
        }
        return best;
    }

    std::vector<Ask *> AskRegistry::pending()
    {
        std::vector<Ask *> out;
        for (auto &a : asks_)
        {
            if (a->state == AskState::Pending)
                out.push_back(a.get());
        }
        return out;
    }

    std::size_t AskRegistry::pending_count() const
    {
        return static_cast<std::size_t>(std::count_if(
            asks_.begin(), asks_.end(),
            [](const std::unique_ptr<Ask> &a)
            { return a->state == AskState::Pending; }));
    }

    std::size_t AskRegistry::pending_count(const std::string &origin) const
    {
        return static_cast<std::size_t>(std::count_if(
            asks_.begin(), asks_.end(),
            [&](const std::unique_ptr<Ask> &a)
            { return a->state == AskState::Pending && a->origin == origin; }));
    }

    std::vector<Ask *> AskRegistry::for_requester(int requester)
    {
        std::vector<Ask *> out;
        for (auto &a : asks_)
        {
            if (a->requester == requester)
                out.push_back(a.get());
        }
        return out;
    }

    void AskRegistry::erase(const std::string &id)
    {
        asks_.erase(std::remove_if(asks_.begin(), asks_.end(),
                                   [&](const std::unique_ptr<Ask> &a)
                                   { return a->id == id; }),
                    asks_.end());
    }

    // -------------------------------------------------------------------------
    // Rendering
    // -------------------------------------------------------------------------

    namespace
    {
        // Stands for a secret answer, whatever its length.
        constexpr const char *kHiddenAnswer = "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2"; // ••••••

        std::string headline(const Ask &a, const std::string &agent)
        {
            std::string out = "Request " + a.id + " \xC2\xB7 " + agent;
            if (a.origin == "heuristic")
                out += " (guessed from the screen)";
            out += ": " + a.question + "\n";
            if (!a.detail.empty())
            {
                for (const auto &line : split(a.detail, '\n'))
                    out += "  " + line + "\n";
            }
            return out;
        }

        // " --field version=… --field replicas=…" for the required fields
        // (or the first one, bracketed, when none is required).
        std::string field_hint(const Ask &a)
        {
            std::string out;
            for (const auto &f : a.fields)
            {
                if (f.required && !f.default_value)
                    out += " --field " + f.key + "=\xE2\x80\xA6";
            }
            if (out.empty() && !a.fields.empty())
                out = " [--field " + a.fields.front().key + "=\xE2\x80\xA6]";
            return out;
        }
    } // namespace

    std::string render_ask_text(const Ask &a, const std::string &agent, std::uint64_t now_unix)
    {
        std::string out = headline(a, agent);
        const std::string reply = "/" + agent + " /answer " + a.id;
        if (a.kind != "text" && a.kind != "form")
        {
            for (std::size_t i = 0; i < a.options.size(); ++i)
            {
                out += std::to_string(i + 1) + ") " + a.options[i].label + "\n";
                if (!a.options[i].description.empty())
                    out += "   " + a.options[i].description + "\n";
            }
            if (a.allow_other)
                out += std::to_string(a.options.size() + 1) + ") Other\n";
            out += "\n";
        }
        if (!a.fields.empty())
        {
            out += "Fields:\n";
            for (const auto &f : a.fields)
            {
                out += "  " + f.key;
                if (f.label != f.key)
                    out += " (" + f.label + ")";
                out += " \xE2\x80\x94 " + describe_field(f) + "\n";
            }
        }
        if (a.secret)
            out += "The program hides this input. The answer is typed as it is and not shown again.\n";
        if (a.kind == "form")
            out += "Reply: " + reply + field_hint(a) + "\n";
        else if (a.kind == "text")
            out += "Reply: " + reply + " --text \"your answer\"" + field_hint(a) + "\n";
        else
        {
            out += "Reply: " + reply + " --select " +
                   (a.options.empty() ? std::string("1") : std::string("N"));
            if (a.multi)
                out += "[,M...]";
            out += field_hint(a) + "\n";
            if (a.allow_other)
                out += "Or:    " + reply + " --text \"your answer\"\n";
        }
        const std::uint64_t left = a.expires_unix > now_unix ? a.expires_unix - now_unix : 0;
        if (left == 0)
            out += "Expired.";
        else if (left < 60)
            out += "Expires in " + std::to_string(left) + " sec.";
        else if (const std::uint64_t min = (left + 59) / 60; min < 60)
            out += "Expires in " + std::to_string(min) + " min.";
        else
            out += "Expires in " + std::to_string(min / 60) + " h" +
                   (min % 60 ? " " + std::to_string(min % 60) + " min." : ".");
        return out;
    }

    std::string render_ask_resolution(const Ask &a, const std::string &agent)
    {
        std::string out = headline(a, agent);
        switch (a.state)
        {
        case AskState::Claimed:
        case AskState::Applied:
        {
            std::string labels;
            for (const auto &k : a.selected)
            {
                std::string label = k == "other" ? "Other" : k;
                for (const auto &o : a.options)
                {
                    if (o.key == k)
                        label = o.label;
                }
                labels += (labels.empty() ? "" : ", ") + label;
            }
            if (a.secret)
                labels = kHiddenAnswer;
            else if (!a.text.empty())
                labels += (labels.empty() ? "" : ": ") + std::string("\"") + a.text + "\"";
            std::string values;
            for (const auto &[k, v] : a.field_values.members())
                values += (values.empty() ? "" : ", ") + k + "=" + value_text(v);
            if (!values.empty())
                labels += (labels.empty() ? "" : " \xC2\xB7 ") + values;
            out += "\xE2\x9C\x93 Answered: " + labels;
            if (a.origin == "heuristic")
                out += " (typed into the terminal)";
            break;
        }
        case AskState::Expired:
            // A note means it was dismissed early (a newer message, the agent stopping).
            out += a.outcome_note.empty() ? std::string("\xE2\x80\x94 Expired without an answer.")
                                          : "\xE2\x80\x94 Dismissed: " + a.outcome_note + ".";
            break;
        case AskState::Rejected:
            out += "\xE2\x80\x94 Not typed: " + (a.outcome_note.empty() ? std::string("the prompt changed") : a.outcome_note) + ".";
            break;
        default:
            out += "\xE2\x80\x94 Withdrawn" + (a.outcome_note.empty() ? std::string{} : ": " + a.outcome_note) + ".";
            break;
        }
        return out;
    }

    json::Value ask_card(const Ask &a, const std::string &agent)
    {
        auto card = json::Value::object();
        card.set("v", 1);
        card.set("type", "ask");
        card.set("ask_id", a.id);
        card.set("agent", agent);
        card.set("run", a.run);
        card.set("origin", a.origin); // "api" = exact, "heuristic" = guessed from the screen
        card.set("kind", a.kind);
        card.set("question", a.question);
        if (!a.detail.empty())
            card.set("detail", a.detail);
        // A newer card with the same agent and subject replaces this one.
        if (!a.subject.empty())
            card.set("subject", a.subject);
        auto opts = json::Value::array();
        for (const auto &o : a.options)
        {
            auto item = json::Value::object();
            item.set("key", o.key);
            item.set("label", o.label);
            if (!o.description.empty())
                item.set("description", o.description);
            opts.push_back(item);
        }
        card.set("options", opts);
        card.set("multi", a.multi);
        card.set("other", a.allow_other);
        if (a.secret)
            card.set("secret", true);
        if (!a.fields.empty())
        {
            auto list = json::Value::array();
            for (const auto &f : a.fields)
            {
                auto item = json::Value::object();
                item.set("key", f.key);
                item.set("label", f.label);
                item.set("type", f.type);
                item.set("required", f.required && !f.default_value);
                if (f.default_value)
                    item.set("default", *f.default_value);
                if (!f.choices.empty())
                {
                    auto c = json::Value::array();
                    for (const auto &ch : f.choices)
                        c.push_back(ch);
                    item.set("choices", c);
                }
                if (f.min)
                    item.set("min", *f.min);
                if (f.max)
                    item.set("max", *f.max);
                if (!f.pattern.empty())
                    item.set("pattern", f.pattern);
                if (f.type == "string")
                    item.set("max_length", static_cast<unsigned long long>(f.max_length));
                list.push_back(item);
            }
            card.set("fields", list);
        }
        card.set("expires_at", a.expires_unix);
        card.set("state", ask_state_name(a.state));
        // [X] means deny only when the card declares a deny action.
        if (const std::string deny = a.deny_key(); !deny.empty())
            card.set("deny", deny);
        auto reply = json::Value::object();
        reply.set("address", "/" + agent);
        reply.set("select", "/" + agent + " /answer " + a.id + " --select {n}");
        reply.set("text", "/" + agent + " /answer " + a.id + " --text {text}");
        if (!a.fields.empty())
            reply.set("field", "--field {key}={value}");
        card.set("reply", reply);
        if (a.state == AskState::Claimed || a.state == AskState::Applied)
        {
            auto sel = json::Value::array();
            for (const auto &k : a.selected)
                sel.push_back(k);
            card.set("selected", sel);
            if (a.secret)
                card.set("answer_text", kHiddenAnswer);
            else if (!a.text.empty())
                card.set("answer_text", a.text);
            if (!a.field_values.members().empty())
                card.set("values", a.field_values);
        }
        if (!a.outcome_note.empty())
            card.set("note", a.outcome_note);
        return card;
    }

    json::Value ask_result(const Ask &a)
    {
        auto r = json::Value::object();
        switch (a.state)
        {
        case AskState::Claimed:
        case AskState::Applied:
            r.set("status", "answered");
            break;
        case AskState::Expired:
            r.set("status", "timeout");
            break;
        default:
            r.set("status", "cancelled");
            break;
        }
        r.set("ask_id", a.id);
        auto sel = json::Value::array();
        for (const auto &k : a.selected)
            sel.push_back(k);
        r.set("selected", sel);
        if (!a.text.empty())
            r.set("text", a.text);
        if (!a.field_values.members().empty())
            r.set("fields", a.field_values);
        if (!a.answered_by.empty())
            r.set("session_id", a.answered_by);
        return r;
    }

} // namespace yrun
