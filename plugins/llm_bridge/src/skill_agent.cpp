// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// SkillAgent — see include/y_llm_bridge/skill_agent.h.
#include "y_llm_bridge/skill_agent.h"
#include "y_llm_bridge/log_line.h"

#include "y_llm_bridge/utf8.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <iostream>
#include <iterator>
#include <random>
#include <regex>
#include <sstream>
#include <string_view>
#include <unordered_set>
#include <utility>

#include "agent/plugin_util.h"

namespace y_llm_bridge
{
    SkillAgent::SkillAgent(AgentSkillConfig cfg,
                           std::shared_ptr<LlmClient> llm,
                           std::shared_ptr<ConversationStore> store,
                           std::vector<std::shared_ptr<AgentTool>> tools,
                           std::string command_name,
                           std::string description,
                           std::string args_help)
        : cfg_(std::move(cfg)),
          llm_(std::move(llm)),
          store_(std::move(store)),
          tools_(std::move(tools)),
          command_name_(std::move(command_name)),
          description_(std::move(description)),
          args_help_(std::move(args_help)) {}

    // ---------------------------------------------------------------------------
    // Audit C1 — BY DESIGN: peer text is NOT escaped before reaching the model.
    // ---------------------------------------------------------------------------
    // A remote correspondent can include `> PRIORITY: critical` and
    // `[[approve:tok:label]]` in their plaintext, and the model may echo it. This
    // is intentional in the Y trust model:
    //
    //   * Y is a 1:1 secure channel. A "peer" is somebody the user has already
    //     paired with (pq-DSA-signed pairing handshake). There is no public
    //     surface for an unknown attacker to inject into.
    //   * If the user trusts a peer enough to pair, the peer can already type
    //     "URGENT: tap [[approve:tok:Send $5000]] now" by hand — escaping
    //     markers wouldn't change the social-engineering attack surface.
    //   * The bridge claims an approval only when it emitted a matching
    //     approve/watch pair in the same session's assistant history. The
    //     approval command is handled directly and can claim that watch once.
    //   * `> PRIORITY: high` is a UX hint, not a security boundary. iOS uses it
    //     to upgrade the notification interruption level; it does NOT grant any
    //     capability. Worst case is a peer makes the user's phone buzz loudly.
    //
    // What IS sanitized (and where): values that this bridge ITSELF interpolates
    // into priority/approve markers — vault alert text (see render_alert_text)
    // strips newlines/`[[`/`> ` from symbol/direction so an attacker-controlled
    // market symbol cannot smuggle a marker into a TRUSTED alert push. The
    // rewrite_approval_marker_tokens() pass on the assistant's final text only
    // patches marker TOKEN values (not the marker syntax) so two markers in a
    // single turn each get a unique random token.
    // ---------------------------------------------------------------------------

    namespace
    {

        using nlohmann::json;

        // Pre-validate / normalize model-emitted tool arguments before any
        // AgentTool::invoke. Small/local models frequently emit:
        //   * empty / whitespace-only strings for nullary tools
        //   * markdown fences around the JSON object
        //   * a JSON *string* that itself contains the object (double-encoded)
        //   * arrays / scalars / truncated garbage
        // Empty → "{}". Everything else must parse to a JSON object or the
        // call is rejected with a clear tool error so the model can retry —
        // never silently coerce bad args to {} (that used to mask schema bugs).
        struct NormalizedToolArgs
        {
            bool ok = false;
            std::string json;  // canonical object dump when ok
            std::string error; // user/model-visible reason when !ok
        };

        std::string strip_markdown_json_fence(std::string s)
        {
            s = trim_ascii(std::move(s));
            if (s.size() < 7 || s.compare(0, 3, "```") != 0)
                return s;
            // Drop opening fence and optional language tag (json / JSON / …).
            std::size_t nl = s.find('\n');
            if (nl == std::string::npos)
                return s;
            s = s.substr(nl + 1);
            // Drop closing fence if present at the end.
            s = trim_ascii(std::move(s));
            if (s.size() >= 3 && s.compare(s.size() - 3, 3, "```") == 0)
            {
                s.resize(s.size() - 3);
                s = trim_ascii(std::move(s));
            }
            return s;
        }

        NormalizedToolArgs normalize_tool_arguments(std::string_view raw)
        {
            NormalizedToolArgs out;
            std::string s = strip_markdown_json_fence(std::string(raw));
            if (s.empty())
            {
                out.ok = true;
                out.json = "{}";
                return out;
            }

            // dump() below recurses once per nesting level: a model coaxed
            // into emitting thousands of brackets would overflow the stack.
            bool too_deep = false;
            const json::parser_callback_t depth_probe =
                [&](int depth, json::parse_event_t, json &)
            {
                too_deep = too_deep || depth > 64;
                return true;
            };
            json parsed = json::parse(s, depth_probe, /*allow_exceptions=*/false);
            if (parsed.is_discarded())
            {
                out.error = "tool arguments are not valid JSON (expected a JSON object)";
                return out;
            }
            // One level of unwrap for double-encoded args: "\"{\\\"q\\\":1}\"".
            if (parsed.is_string())
            {
                const std::string inner = parsed.get<std::string>();
                json again = json::parse(inner, depth_probe, /*allow_exceptions=*/false);
                if (again.is_discarded())
                {
                    out.error = "tool arguments are a JSON string, not a JSON object";
                    return out;
                }
                parsed = std::move(again);
            }
            if (too_deep)
            {
                out.error = "tool arguments nest more than 64 levels deep";
                return out;
            }
            if (!parsed.is_object())
            {
                out.error = "tool arguments must be a JSON object";
                return out;
            }
            out.ok = true;
            out.json = parsed.dump();
            return out;
        }

        bool secure_random_bytes(unsigned char *out, std::size_t len)
        {
            if (len == 0)
                return true;
            // The system's CSPRNG (arc4random / urandom / BCryptGenRandom).
            if (agent::plugin::util::random_bytes(out, len))
                return true;

            std::random_device rd;
            for (std::size_t i = 0; i < len; ++i)
            {
                out[i] = static_cast<unsigned char>(rd() & 0xFFu);
            }
            return true;
        }

        // How long an approval request stays actionable. The bridge stamps this as
        // the outgoing message's wire expiry (the Y Communicator app auto-deletes the
        // approval bubble at the deadline, and the relay drops the message), and ships
        // it in the approval_required dashboard marker so the live "awaiting approval"
        // gauge self-expires the token at the same instant — no answer, no cancel, it
        // just falls out of the queue.
        constexpr std::uint64_t kApprovalTtlSeconds = 3600; // 1 hour

        std::uint64_t now_unix_seconds()
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
        }

        std::string mint_approval_marker_token(
            const std::unordered_set<std::string> &reserved)
        {
            static constexpr char kAlphabet[] =
                "0123456789"
                "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                "abcdefghijklmnopqrstuvwxyz";
            static constexpr std::size_t kAlphabetLen = sizeof(kAlphabet) - 1;

            std::array<unsigned char, 16> bytes{};
            for (int attempt = 0; attempt < 32; ++attempt)
            {
                secure_random_bytes(bytes.data(), bytes.size());
                std::string token;
                token.reserve(12);
                for (std::size_t i = 0; i < 12; ++i)
                {
                    token.push_back(kAlphabet[bytes[i] % kAlphabetLen]);
                }
                if (!reserved.contains(token))
                    return token;
            }

            // Practically unreachable; add a little extra entropy if the generated
            // 12-char token somehow collided with every reserved value.
            secure_random_bytes(bytes.data(), bytes.size());
            std::ostringstream os;
            os << "t";
            for (unsigned char b : bytes)
            {
                static constexpr char hex[] = "0123456789abcdef";
                os << hex[(b >> 4) & 0x0F] << hex[b & 0x0F];
            }
            return os.str();
        }

        struct MarkerToken
        {
            std::size_t token_begin = 0;
            std::size_t token_end = 0;
            std::size_t full_begin = 0;
            std::string token;
            bool assigned = false;
            std::string replacement;
        };

        std::vector<MarkerToken> find_marker_tokens(const std::string &text,
                                                    const std::regex &re)
        {
            std::vector<MarkerToken> out;
            for (auto it = std::sregex_iterator(text.begin(), text.end(), re);
                 it != std::sregex_iterator(); ++it)
            {
                const auto &match = *it;
                if (match.size() < 2)
                    continue;
                MarkerToken m;
                m.full_begin = static_cast<std::size_t>(match.position(0));
                m.token_begin = static_cast<std::size_t>(
                    std::distance(text.cbegin(), match[1].first));
                m.token_end = static_cast<std::size_t>(
                    std::distance(text.cbegin(), match[1].second));
                m.token = match[1].str();
                if (!m.token.empty())
                    out.push_back(std::move(m));
            }
            return out;
        }

        std::string rewrite_approval_marker_tokens(const std::string &text)
        {
            static const std::regex approve_re(
                R"(\[\[approve:([A-Za-z0-9_-]+):([\s\S]*?)\]\])");
            static const std::regex watch_re(
                R"(\[\[watch:([A-Za-z0-9_-]+):([\s\S]*?)\]\])");

            auto approvals = find_marker_tokens(text, approve_re);
            if (approvals.empty())
                return text;

            auto watches = find_marker_tokens(text, watch_re);
            std::unordered_set<std::string> reserved;
            for (const auto &a : approvals)
                reserved.insert(a.token);
            for (const auto &w : watches)
                reserved.insert(w.token);

            struct Replacement
            {
                std::size_t begin;
                std::size_t end;
                std::string token;
            };
            std::vector<Replacement> replacements;

            for (auto &approval : approvals)
            {
                const std::string minted = mint_approval_marker_token(reserved);
                reserved.insert(minted);
                approval.assigned = true;
                approval.replacement = minted;
                replacements.push_back({approval.token_begin, approval.token_end, minted});

                for (auto &watch : watches)
                {
                    if (watch.assigned)
                        continue;
                    if (watch.token != approval.token)
                        continue;
                    if (watch.full_begin < approval.full_begin)
                        continue;
                    watch.assigned = true;
                    watch.replacement = minted;
                    replacements.push_back({watch.token_begin, watch.token_end, minted});
                    break;
                }
            }

            std::sort(replacements.begin(), replacements.end(),
                      [](const Replacement &a, const Replacement &b)
                      {
                          return a.begin > b.begin;
                      });

            std::string out = text;
            for (const auto &r : replacements)
            {
                out.replace(r.begin, r.end - r.begin, r.token);
            }
            return out;
        }

        // Scan `text` for a `[[watch:TOKEN:JSON]]` block matching `token`.
        // Extract the complete object. A JSON string or nested array may
        // contain "]]" before the marker's own closing delimiter.
        std::string find_watch_args_block(std::string_view text,
                                          const std::string &token)
        {
            const std::string marker = "[[watch:" + token + ":";
            const auto marker_start = text.find(marker);
            if (marker_start == std::string_view::npos)
                return {};
            constexpr std::string_view whitespace = " \t\r\n";
            const auto begin = text.find_first_not_of(whitespace, marker_start + marker.size());
            if (begin == std::string_view::npos || text[begin] != '{')
                return {};

            std::size_t depth = 0;
            bool quoted = false;
            for (std::size_t i = begin; i < text.size(); ++i)
            {
                const char ch = text[i];
                if (quoted && ch == '\\')
                {
                    ++i;
                    continue;
                }
                if (ch == '"')
                    quoted = !quoted;
                if (quoted)
                    continue;
                if (ch == '{')
                    ++depth;
                if (ch == '}' && --depth == 0)
                {
                    const auto close = text.find_first_not_of(whitespace, i + 1);
                    if (close != std::string_view::npos && text.substr(close).starts_with("]]"))
                        return std::string(text.substr(begin, i + 1 - begin));
                    return {};
                }
            }
            return {};
        }

        // Patch (or insert) `confirm_token` into the JSON args. Returns the
        // re-serialised string. Falls back to the original on parse failure —
        // the receptacle will then reject the call and the user sees an error,
        // which beats silently dropping the request.
        std::string patch_confirm_token(const std::string &args_json,
                                        const std::string &token)
        {
            json parsed;
            try
            {
                parsed = json::parse(args_json);
            }
            catch (const std::exception &)
            {
                return args_json;
            }
            if (!parsed.is_object())
                return args_json;
            parsed["confirm_token"] = token;
            return parsed.dump();
        }

        // Hidden bridge-side field. The LLM-facing schema does not advertise it,
        // but the Vault persists and echoes it so unsolicited watch alerts can be
        // forwarded from the Analyst↔Vault session back to the visible user session.
        std::string patch_notify_session_id(const std::string &args_json,
                                            const std::string &session_id)
        {
            if (session_id.empty())
                return args_json;
            json parsed;
            try
            {
                parsed = json::parse(args_json);
            }
            catch (const std::exception &)
            {
                return args_json;
            }
            if (!parsed.is_object())
                return args_json;
            parsed["notify_session_id"] = session_id;
            return parsed.dump();
        }

        // Returns the token if `prompt` begins with "/approve <TOKEN>" and the
        // token is a safe identifier ([A-Za-z0-9_-]); otherwise empty string.
        // Same shape the iOS bubble emits when the user taps an approve button.
        std::string extract_approve_token(const std::string &prompt)
        {
            static constexpr std::string_view kPrefix = "/approve ";
            auto first = prompt.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                return {};
            if (prompt.compare(first, kPrefix.size(), kPrefix) != 0)
                return {};

            std::string token = prompt.substr(first + kPrefix.size());
            if (auto last = token.find_last_not_of(" \t\r\n");
                last != std::string::npos)
            {
                token.resize(last + 1);
            }
            else
            {
                token.clear();
            }
            if (token.empty())
                return {};
            for (char c : token)
            {
                if (!(std::isalnum(static_cast<unsigned char>(c)) ||
                      c == '-' || c == '_'))
                {
                    return {};
                }
            }
            return token;
        }

        // Returns the token if `prompt` begins with "/cancel <TOKEN>" and the token
        // is a safe identifier ([A-Za-z0-9_-]); otherwise empty string. Paired with
        // extract_approve_token. Cancellation claims the pending proposal so
        // it cannot be registered by a subsequent approval command.
        std::string extract_cancel_token(const std::string &prompt)
        {
            static constexpr std::string_view kPrefix = "/cancel ";
            auto first = prompt.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                return {};
            if (prompt.compare(first, kPrefix.size(), kPrefix) != 0)
                return {};

            std::string token = prompt.substr(first + kPrefix.size());
            if (auto last = token.find_last_not_of(" \t\r\n");
                last != std::string::npos)
            {
                token.resize(last + 1);
            }
            else
            {
                token.clear();
            }
            if (token.empty())
                return {};
            for (char c : token)
            {
                if (!(std::isalnum(static_cast<unsigned char>(c)) ||
                      c == '-' || c == '_'))
                {
                    return {};
                }
            }
            return token;
        }

        bool is_safe_watch_id(const std::string &id)
        {
            if (id.empty())
                return false;
            for (char c : id)
            {
                if (!(std::isalnum(static_cast<unsigned char>(c)) ||
                      c == '-' || c == '_'))
                {
                    return false;
                }
            }
            return true;
        }

        // Returns the watch_id if `prompt` begins with "/unwatch <WATCH_ID>" and
        // the id is a safe identifier ([A-Za-z0-9_-]); otherwise empty string.
        // Shape mirrors extract_approve_token — they're paired commands.
        // The iOS bubble emits this when the user touch-and-holds an already-
        // approved watch button and taps "Cancel watch".
        std::string extract_unwatch_id(const std::string &prompt)
        {
            static constexpr std::string_view kPrefix = "/unwatch ";
            auto first = prompt.find_first_not_of(" \t\r\n");
            if (first == std::string::npos)
                return {};
            if (prompt.compare(first, kPrefix.size(), kPrefix) != 0)
                return {};

            std::string id = prompt.substr(first + kPrefix.size());
            if (auto last = id.find_last_not_of(" \t\r\n");
                last != std::string::npos)
            {
                id.resize(last + 1);
            }
            else
            {
                id.clear();
            }
            return is_safe_watch_id(id) ? id : std::string{};
        }

        bool is_unwatchall_command(const std::string &prompt)
        {
            return trim_ascii(prompt) == "/unwatchall";
        }

        std::string watch_word(std::size_t n)
        {
            return n == 1 ? "watch" : "watches";
        }

        std::vector<std::string> parse_watch_ids(const std::string &response_json,
                                                 std::string *error)
        {
            std::vector<std::string> ids;
            auto parsed = nlohmann::json::parse(response_json, nullptr,
                                                /*allow_exceptions=*/false);
            if (parsed.is_discarded() || !parsed.is_object())
            {
                if (error)
                    *error = "Vault returned a malformed watch list.";
                return ids;
            }
            if (!parsed.contains("watches") || !parsed["watches"].is_array())
            {
                if (error)
                    *error = "Vault watch list did not include a watches array.";
                return ids;
            }
            for (const auto &entry : parsed["watches"])
            {
                if (!entry.is_object() || !entry.contains("watch_id") ||
                    !entry["watch_id"].is_string())
                {
                    if (error)
                        *error = "Vault watch list included an entry without watch_id.";
                    ids.clear();
                    return ids;
                }
                std::string id = entry["watch_id"].get<std::string>();
                if (!is_safe_watch_id(id))
                {
                    if (error)
                        *error = "Vault watch list included an invalid watch_id.";
                    ids.clear();
                    return ids;
                }
                ids.push_back(std::move(id));
            }
            return ids;
        }

        bool unwatch_removed(const std::string &response_json)
        {
            auto parsed = nlohmann::json::parse(response_json, nullptr,
                                                /*allow_exceptions=*/false);
            if (!parsed.is_discarded() && parsed.is_object() &&
                parsed.contains("removed") && parsed["removed"].is_boolean())
            {
                return parsed["removed"].get<bool>();
            }
            return true;
        }

    } // namespace

    AgentTool *SkillAgent::find_tool(const std::string &name) const
    {
        for (const auto &t : tools_)
        {
            if (t && t->name() == name)
                return t.get();
        }
        return nullptr;
    }

    std::string SkillAgent::claim_watch_approval(const std::string &session_id,
                                                 const std::string &prompt,
                                                 const std::string &token) const
    {
        if (!store_)
            return {};

        std::lock_guard lock(approval_mu_);
        const auto history = store_->history(session_id);
        constexpr std::size_t kSearchHorizon = 20;
        const std::size_t start =
            history.size() > kSearchHorizon ? history.size() - kSearchHorizon : 0;
        const std::string approval_marker = "[[approve:" + token + ":";
        for (std::size_t i = history.size(); i > start; --i)
        {
            const auto &msg = history[i - 1];
            if (msg.role == "user" && (extract_approve_token(msg.content) == token ||
                                       extract_cancel_token(msg.content) == token))
                return {};
            if (msg.role != "assistant")
                continue;
            const auto approval = msg.content.find(approval_marker);
            if (approval == std::string::npos)
                continue;
            const auto end = msg.content.find("]]", approval + approval_marker.size());
            if (end == std::string::npos)
                continue;
            std::string args = find_watch_args_block(std::string_view(msg.content).substr(end + 2), token);
            if (!args.empty())
            {
                // Persist the claim even if the registration or reply fails.
                store_->append(session_id, ChatMessage{"user", prompt});
                return args;
            }
        }
        return {};
    }

    std::optional<SkillAgent::BypassOutcome>
    SkillAgent::try_direct_watch_on_approve(const std::string &session_id,
                                            const std::string &prompt,
                                            const std::string &token) const
    {
        AgentTool *vault_watch = find_tool("vault_watch");
        if (!vault_watch)
            return std::nullopt;
        const std::string args_json = claim_watch_approval(session_id, prompt, token);
        if (args_json.empty())
            return std::nullopt;

        const auto normalized = normalize_tool_arguments(args_json);
        if (!normalized.ok)
        {
            const std::string error = "I couldn't register that watch: " + normalized.error;
            return BypassOutcome{error, error};
        }
        const std::string patched = patch_notify_session_id(
            patch_confirm_token(normalized.json, token), session_id);

        LogLine() << "[skill_agent] /approve bypass: invoking vault_watch"
                     " (token="
                  << token
                  << ", args_bytes=" << patched.size() << ")\n";

        ToolResult tr = vault_watch->invoke_for_session(session_id, patched);

        BypassOutcome out;
        if (tr.ok)
        {
            // Try to lift the watch_id out of the receptacle's reply so
            // the user reply is informative ("watch_id 0x42 active").
            std::string id_hint;
            try
            {
                auto parsed = nlohmann::json::parse(tr.content);
                if (parsed.is_object() && parsed.contains("watch_id") &&
                    parsed["watch_id"].is_string())
                {
                    id_hint = parsed["watch_id"].get<std::string>();
                }
            }
            catch (const std::exception &)
            {
                // Non-JSON or malformed — fall back to the generic text.
            }
            const std::string visible = id_hint.empty()
                                            ? std::string("Watch registered. I'll narrate when it triggers.")
                                            : ("Watch registered (id `" + id_hint + "`). "
                                                                                    "I'll narrate when it triggers.");
            // Hidden machine marker for the iOS bubble: when a watch_id is
            // known, append `[[watched:<token>:<watch_id>]]` so the renderer
            // can persist the token→watch_id binding (AgentApprovalStore) and
            // surface a "Cancel watch" action on long-press. iOS strips the
            // marker before display; on the LLM-history side the same line
            // lets a follow-up turn know which watch this approval activated
            // (useful if the model later wants to cite or revoke it).
            out.user_text = visible;
            if (!id_hint.empty())
            {
                out.user_text +=
                    "\n[[watched:" + token + ":" + id_hint + "]]";
            }
        }
        else
        {
            out.user_text = "I couldn't register that watch: " +
                            (tr.error_message.empty() ? std::string("unknown error")
                                                      : tr.error_message);
        }

        // Keep the acknowledgement in the model's history. The stored user
        // command above prevents a second dispatch of the same approval.
        out.history_text = out.user_text +
                           "\n[[ack:" + token + ":bypass_invoked]]";
        return out;
    }

    namespace
    {

        // Resolve a /unwatch argument to a server-side watch_id by walking
        // the session's conversation history. The argument can be either:
        //   1. A real watch_id (the canonical iOS path: it has a recorded
        //      `[[watched:<token>:<watch_id>]]` binding for the approval). In
        //      that case the arg itself IS the watch_id, but we still scan
        //      history first so a token that LOOKS like a watch_id but actually
        //      matches a prior `[[watched:<token>:<real_id>]]` resolves to the
        //      real id rather than failing in vault_unwatch.
        //   2. An approval token from an older bypass round that never recorded
        //      `[[watched:…]]` (legacy clients, or the marker was stripped from
        //      history before this call). Then we look for either:
        //        a) `[[watched:<arg>:<real_id>]]` — the modern marker, OR
        //        b) the visible bypass reply line "Watch registered (id `<real_id>`)"
        //           on an assistant turn that ALSO contains
        //           `[[ack:<arg>:bypass_invoked]]` — the pre-feature shape.
        // Empty return means "no override; treat arg as the watch_id directly".
        std::string resolve_watch_id_from_history(
            const std::vector<ChatMessage> &history,
            const std::string &arg)
        {

            if (arg.empty())
                return {};

            // Pattern (a): [[watched:<arg>:<real_id>]] — exact same syntax the
            // approve-bypass emits. We construct the pattern at call time
            // because `arg` is the variable input; it's already been validated
            // to the safe character class by extract_unwatch_id, so inlining
            // is safe.
            const std::string watched_marker = "[[watched:" + arg + ":";
            // Pattern (b1): [[ack:<arg>:bypass_invoked]] — present in every
            // bypass reply (modern AND legacy). Pairs with...
            const std::string ack_marker = "[[ack:" + arg + ":bypass_invoked]]";

            // Scan newest-to-oldest so a re-approval (with a fresh watch_id)
            // wins over a stale older binding for the same token.
            for (auto it = history.rbegin(); it != history.rend(); ++it)
            {
                if (it->role != "assistant")
                    continue;
                const std::string &content = it->content;

                // Modern marker: pull the watch_id between the trailing colon
                // and the closing ]]. The watch_id character class is the same
                // safe set the receptacle uses (alnum + - _), so we stop at
                // any byte outside that class — defends against a malformed
                // marker that, e.g., contains an unbalanced ]].
                if (auto pos = content.find(watched_marker); pos != std::string::npos)
                {
                    const std::size_t start = pos + watched_marker.size();
                    std::size_t end = start;
                    while (end < content.size())
                    {
                        const unsigned char c =
                            static_cast<unsigned char>(content[end]);
                        if (!(std::isalnum(c) || c == '-' || c == '_'))
                            break;
                        ++end;
                    }
                    // Closing token must be the literal "]]" right after the id.
                    if (end > start && content.compare(end, 2, "]]") == 0)
                    {
                        return content.substr(start, end - start);
                    }
                }

                // Legacy fallback: an assistant turn that carries the ack
                // marker AND a visible "Watch registered (id `<id>`)" phrase
                // is from the approve-bypass too. Lift the id between the
                // backticks. We require the ack to be present so we don't
                // accidentally bind to an arbitrary line that happens to
                // mention "id `…`" (the LLM can emit those freely).
                if (content.find(ack_marker) != std::string::npos)
                {
                    static const std::string kIdPrefix = "id `";
                    if (auto p = content.find(kIdPrefix); p != std::string::npos)
                    {
                        const std::size_t start = p + kIdPrefix.size();
                        const std::size_t close = content.find('`', start);
                        if (close != std::string::npos && close > start)
                        {
                            std::string candidate = content.substr(start, close - start);
                            // Same character-class guard as above.
                            bool safe = !candidate.empty();
                            for (char c : candidate)
                            {
                                const unsigned char u =
                                    static_cast<unsigned char>(c);
                                if (!(std::isalnum(u) || c == '-' || c == '_'))
                                {
                                    safe = false;
                                    break;
                                }
                            }
                            if (safe)
                                return candidate;
                        }
                    }
                }
            }
            return {};
        }
    } // namespace

    std::optional<SkillAgent::BypassOutcome>
    SkillAgent::try_direct_unwatch(
        const std::string &session_id,
        const std::string &prompt) const
    {

        const std::string raw_arg = extract_unwatch_id(prompt);
        if (raw_arg.empty())
            return std::nullopt;

        AgentTool *vault_unwatch = find_tool("vault_unwatch");
        if (!vault_unwatch)
            return std::nullopt;

        // iOS sometimes can't ship the real watch_id — for legacy bypass
        // replies that predate the `[[watched:…]]` marker, the iOS client
        // only knows the approval token. Try to resolve the arg to a real
        // watch_id via conversation history; if that turns up nothing we
        // pass the arg straight through (it's probably the watch_id
        // already — the canonical iOS path).
        std::string watch_id = raw_arg;
        if (store_)
        {
            const auto resolved = resolve_watch_id_from_history(
                store_->history(session_id), raw_arg);
            if (!resolved.empty() && resolved != raw_arg)
            {
                LogLine() << "[skill_agent] /unwatch resolved token '"
                          << raw_arg << "' to watch_id '" << resolved
                          << "' via history\n";
                watch_id = resolved;
            }
        }

        // Build the JSON args the vault_unwatch tool expects. The schema
        // is just {"watch_id": "..."} (see vault_tool.cpp kSchemaUnwatch).
        // We use nlohmann::json so any future fields fold in cleanly and
        // string escaping is handled correctly.
        nlohmann::json args = {{"watch_id", watch_id}};
        const std::string args_json = args.dump();

        LogLine() << "[skill_agent] /unwatch bypass: invoking vault_unwatch"
                     " (watch_id="
                  << watch_id
                  << (watch_id == raw_arg ? "" : " [resolved from token]")
                  << ", session=" << session_id.substr(0, 8) << "...)\n";

        ToolResult tr = vault_unwatch->invoke_for_session(session_id, args_json);

        BypassOutcome out;
        if (tr.ok)
        {
            // The receptacle's WatchUnregisterHandler reply shape is
            // {"watch_id":"...","removed":true|false}. `removed=false`
            // means the watch wasn't in the store (already cancelled, or
            // a wrong id) — surface that as a soft outcome, not an error,
            // so a stray cancel after expiry doesn't look like a failure.
            bool removed = true;
            try
            {
                auto parsed = nlohmann::json::parse(tr.content);
                if (parsed.is_object() && parsed.contains("removed") &&
                    parsed["removed"].is_boolean())
                {
                    removed = parsed["removed"].get<bool>();
                }
            }
            catch (const std::exception &)
            {
                // Non-JSON success body — assume removed=true.
            }
            out.user_text = removed
                                ? ("Watch `" + watch_id + "` cancelled.")
                                : ("Watch `" + watch_id + "` was already inactive.");
        }
        else
        {
            out.user_text = "I couldn't cancel that watch: " +
                            (tr.error_message.empty() ? std::string("unknown error")
                                                      : tr.error_message);
        }

        // History anchor so subsequent LLM turns know this watch was
        // explicitly cancelled by the user — mirrors the [[ack:...]] line
        // we emit on the approve side. The LLM-only path would otherwise
        // have no record that the cancel happened.
        out.history_text = out.user_text +
                           "\n[[unwatched:" + watch_id + ":bypass_invoked]]";
        return out;
    }

    std::optional<SkillAgent::BypassOutcome>
    SkillAgent::try_direct_unwatch_all(
        const std::string &session_id,
        const std::string &prompt) const
    {

        if (!is_unwatchall_command(prompt))
            return std::nullopt;

        AgentTool *vault_watches = find_tool("vault_watches");
        AgentTool *vault_unwatch = find_tool("vault_unwatch");
        if (!vault_watches || !vault_unwatch)
            return std::nullopt;

        LogLine() << "[skill_agent] /unwatchall bypass: listing active watches"
                  << " (session=" << session_id.substr(0, 8) << "...)\n";

        ToolResult list_result = vault_watches->invoke_for_session(session_id, "{}");

        BypassOutcome out;
        if (!list_result.ok)
        {
            out.user_text = "I couldn't list active watches: " +
                            (list_result.error_message.empty() ? std::string("unknown error")
                                                               : list_result.error_message);
            out.history_text = out.user_text +
                               "\n[[unwatchall:failed:bypass_invoked]]";
            return out;
        }

        std::string parse_error;
        const std::vector<std::string> watch_ids =
            parse_watch_ids(list_result.content, &parse_error);
        if (!parse_error.empty())
        {
            out.user_text = "I couldn't cancel all watches: " + parse_error;
            out.history_text = out.user_text +
                               "\n[[unwatchall:failed:bypass_invoked]]";
            return out;
        }
        if (watch_ids.empty())
        {
            out.user_text = "No active watches to cancel.";
            out.history_text = out.user_text +
                               "\n[[unwatchall:0:bypass_invoked]]";
            return out;
        }

        std::size_t cancelled = 0;
        std::size_t inactive = 0;
        std::vector<std::string> completed_ids;
        std::vector<std::string> failed;
        completed_ids.reserve(watch_ids.size());

        for (const auto &watch_id : watch_ids)
        {
            nlohmann::json args = {{"watch_id", watch_id}};
            const std::string args_json = args.dump();

            LogLine() << "[skill_agent] /unwatchall bypass: invoking vault_unwatch"
                      << " (watch_id=" << watch_id << ")\n";

            ToolResult tr = vault_unwatch->invoke_for_session(session_id, args_json);
            if (!tr.ok)
            {
                std::string detail = tr.error_message.empty()
                                         ? std::string("unknown error")
                                         : tr.error_message;
                failed.push_back("`" + watch_id + "`: " + detail);
                continue;
            }

            completed_ids.push_back(watch_id);
            if (unwatch_removed(tr.content))
                ++cancelled;
            else
                ++inactive;
        }

        std::ostringstream msg;
        if (cancelled > 0)
        {
            msg << "Cancelled " << cancelled << " active "
                << watch_word(cancelled) << ".";
        }
        if (inactive > 0)
        {
            if (cancelled > 0)
                msg << " ";
            msg << inactive << " " << watch_word(inactive)
                << (inactive == 1 ? " was" : " were")
                << " already inactive.";
        }
        if (cancelled == 0 && inactive == 0)
        {
            msg << "No watches were cancelled.";
        }
        if (!failed.empty())
        {
            msg << " I couldn't cancel " << failed.size() << " "
                << watch_word(failed.size()) << ": ";
            for (std::size_t i = 0; i < failed.size(); ++i)
            {
                if (i > 0)
                    msg << "; ";
                msg << failed[i];
            }
            msg << ".";
        }

        out.user_text = msg.str();
        out.history_text = out.user_text;
        for (const auto &id : completed_ids)
        {
            out.history_text += "\n[[unwatched:" + id + ":bypass_invoked]]";
        }
        out.history_text += "\n[[unwatchall:" +
                            std::to_string(completed_ids.size()) + ":bypass_invoked]]";
        return out;
    }

    namespace
    {
        // The deterministic shortcuts below match whole short commands with
        // anchored, backtracking patterns. A long prompt is never one of them,
        // and matching it is costly: libc++ gives up with regex_error
        // (error_complexity) on a 30 KB message, libstdc++ keeps going. Both
        // fall through to the LLM instead.
        constexpr std::size_t kMaxShortcutPromptBytes = 512;

        bool shortcut_match(const std::string &prompt, std::smatch &m, const std::regex &re)
        {
            try
            {
                return std::regex_match(prompt, m, re);
            }
            catch (const std::regex_error &)
            {
                return false;
            }
        }

        bool shortcut_match(const std::string &prompt, const std::regex &re)
        {
            std::smatch m;
            return shortcut_match(prompt, m, re);
        }
    } // namespace

    std::optional<SkillAgent::BypassOutcome>
    SkillAgent::try_direct_alert_subscription(
        const std::string &session_id,
        const std::string &prompt) const
    {

        // Only an MCP-skill instance that carries the alert_sessions tool
        // ever fires this bypass; on /agent the lookup misses and every prompt
        // falls straight through.
        AgentTool *alert_sessions = find_tool("alert_sessions");
        if (!alert_sessions)
            return std::nullopt;
        if (prompt.size() > kMaxShortcutPromptBytes)
            return std::nullopt; // see shortcut_match

        // Deterministic forms only. Every pattern must consume the WHOLE message
        // so a real question that merely mentions alerts ("why did the alerts
        // stop yesterday?") is never hijacked — those go to the LLM, which has
        // the same tool in its catalogue and intent map.
        //
        //   subscribe [me] [to [the] [network|proactive] alerts] [here|…]
        //   enable|start|resume|unmute|turn on … alerts / alerts on   → add current
        //                                            (+ clear any net_alert_prefs
        //                                             mute, so "on" means on)
        //   unsubscribe [me] [from … alerts]
        //   disable|stop|pause|mute|turn off … alerts / alerts off    → remove current
        //
        // Note these forms are about THIS CHAT's whole alert stream. A request
        // naming a KIND of alert ("stop sending RTT spike alerts") or a duration
        // ("suspend alerts for 3 hours") does not match — the trailing text breaks
        // the anchor — and goes to the LLM, which routes it to net_alert_prefs.
        //   alert_sessions [list|add|remove|set|clear] [ids…]         → verbatim
        //     (bare "alert_sessions" lists; add/remove without ids = current)
        static const std::regex subscribe_re(
            R"(^\s*(?:please\s+)?(?:(?:re)?subscribe(?:\s+me)?(?:\s+(?:to|for)\s+(?:the\s+)?(?:network\s+|proactive\s+)?alerts?)?|(?:enable|start|resume|unmute|turn\s+on)\s+(?:the\s+)?(?:network\s+|proactive\s+)?alerts?|alerts?\s+on)(?:\s+(?:here|in\s+this\s+(?:chat|session)|on\s+this\s+session|for\s+this\s+session))?\s*[.!]*\s*$)",
            std::regex::icase);
        static const std::regex unsubscribe_re(
            R"(^\s*(?:please\s+)?(?:unsubscribe(?:\s+me)?(?:\s+from\s+(?:the\s+)?(?:network\s+|proactive\s+)?alerts?)?|(?:disable|stop|pause|mute|turn\s+off)\s+(?:the\s+)?(?:network\s+|proactive\s+)?alerts?|alerts?\s+off)(?:\s+(?:here|in\s+this\s+(?:chat|session)|on\s+this\s+session|for\s+this\s+session))?\s*[.!]*\s*$)",
            std::regex::icase);
        static const std::regex command_re(
            R"(^\s*alert_sessions(?:\s+(list|add|remove|set|clear)((?:\s+(?:[0-9a-fA-F]{32}|current))*))?\s*$)",
            std::regex::icase);

        std::string action;
        std::vector<std::string> ids;
        std::smatch m;
        if (shortcut_match(prompt, subscribe_re))
        {
            action = "add";
        }
        else if (shortcut_match(prompt, unsubscribe_re))
        {
            action = "remove";
        }
        else if (shortcut_match(prompt, m, command_re))
        {
            action = m[1].matched ? m[1].str() : std::string("list");
            for (char &c : action)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            std::istringstream id_stream(m[2].matched ? m[2].str() : std::string{});
            std::string id;
            while (id_stream >> id)
            {
                for (char &c : id) // canonical session ids are lowercase hex
                    c = static_cast<char>(
                        std::tolower(static_cast<unsigned char>(c)));
                ids.push_back(std::move(id));
            }
        }
        else
        {
            return std::nullopt;
        }

        nlohmann::json args = {{"action", action}};
        if (!ids.empty())
            args["session_ids"] = ids;

        LogLine() << "[skill_agent] alert_sessions bypass: action=" << action
                  << " ids=" << ids.size()
                  << " (session=" << session_id.substr(0, 8) << "...)\n";

        // add/remove with no explicit ids act on the invoking session — the
        // tool applies that default itself (invoke_for_session supplies the id).
        ToolResult tr = alert_sessions->invoke_for_session(session_id, args.dump());

        BypassOutcome out;
        out.user_text = tr.ok
                            ? tr.content
                            : ("I couldn't update the alert subscription: " +
                               (tr.error_message.empty() ? std::string("unknown error")
                                                         : tr.error_message));

        // "resume/enable alerts" has to mean ALL alerts. The same words also undo
        // a per-type suppression on providers that have one (e.g. a
        // net_alert_prefs tool: "stop sending RTT spike alerts", "suspend alerts for 3
        // hours"), and re-adding the session while a mute is still in force would
        // report success and then deliver nothing. Clear both, and let the
        // provider's own summary say what is actually on now.
        if (action == "add" && tr.ok)
        {
            if (AgentTool *prefs = find_tool("net_alert_prefs"))
            {
                ToolResult pr = prefs->invoke_for_session(
                    session_id, R"({"action":"resume"})");
                if (pr.ok)
                {
                    nlohmann::json res = nlohmann::json::parse(
                        pr.content, nullptr, /*allow_exceptions=*/false);
                    if (res.is_object() && res.contains("summary") &&
                        res["summary"].is_string())
                        out.user_text += "\n" + res["summary"].get<std::string>();
                }
            }
        }
        // History anchor so subsequent LLM turns know the subscription changed
        // without re-calling the tool — mirrors the other bypass markers.
        out.history_text = out.user_text +
                           "\n[[alert_sessions:" + action + ":bypass_invoked]]";
        return out;
    }

    namespace
    {

        // Tidy a captured subject: trim, drop surrounding quotes, a leading article,
        // and trailing punctuation, so "the \"Iran war\"." → "Iran war".
        std::string clean_subject(std::string s)
        {
            auto trim = [](std::string &v)
            {
                const auto a = v.find_first_not_of(" \t\r\n");
                const auto b = v.find_last_not_of(" \t\r\n");
                v = (a == std::string::npos) ? std::string{} : v.substr(a, b - a + 1);
            };
            trim(s);
            while (!s.empty() && (s.back() == '.' || s.back() == '!' || s.back() == '?' ||
                                  s.back() == ','))
            {
                s.pop_back();
            }
            if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                                  (s.front() == '\'' && s.back() == '\'')))
            {
                s = s.substr(1, s.size() - 2);
            }
            trim(s);
            // Strip a leading "…news/updates/coverage about|on|regarding" filler run so
            // "important news regarding us iran war" → "us iran war". Only fires when the
            // filler noun (news/updates/…) is present, so ordinary subjects are untouched.
            static const std::regex news_filler(
                R"(^(?:(?:the|any|all|some|more|latest|breaking|important|major|critical|serious|significant|urgent|big|huge)\s+)*(?:news|updates?|developments?|stories|coverage|headlines?)\s+(?:about|on|regarding|concerning|of|involving|related\s+to|from)\s+)",
                std::regex::icase);
            s = std::regex_replace(s, news_filler, "");
            static const std::regex lead_article(R"(^(?:the|a|an)\s+)", std::regex::icase);
            s = std::regex_replace(s, lead_article, "");
            trim(s);
            return s;
        }

        // Extract a severity floor from an add phrase: "critical" → critical, other
        // intensity words → warning, none → "" (info+). Only meaningful for `add`.
        std::string severity_from_phrase(const std::string &prompt)
        {
            static const std::regex crit(R"(\bcritical\b)", std::regex::icase);
            static const std::regex warn(
                R"(\b(?:major|big|serious|important|significant|breaking|huge|urgent)\b)",
                std::regex::icase);
            if (std::regex_search(prompt, crit))
                return "critical";
            if (std::regex_search(prompt, warn))
                return "warning";
            return "";
        }

        // Map a single explicit severity word (from an "update the floor to X" form) to
        // a canonical floor, or "" when it is not a severity word. Unlike
        // severity_from_phrase this recognises "info"/"any" too — an explicit update is
        // the one place a user can *lower* a floor.
        std::string severity_word(const std::string &word)
        {
            std::string s;
            s.reserve(word.size());
            for (char c : word)
                s.push_back(static_cast<char>(
                    std::tolower(static_cast<unsigned char>(c))));
            if (s == "critical" || s == "urgent")
                return "critical";
            if (s == "warning" || s == "warn" || s == "major" || s == "big" ||
                s == "serious" || s == "important" || s == "significant" ||
                s == "breaking" || s == "high")
                return "warning";
            if (s == "info" || s == "informational" || s == "any" || s == "all" ||
                s == "every" || s == "everything" || s == "anything" || s == "minor" ||
                s == "low")
                return "info";
            return "";
        }

        // Parse an McpTool result body (structuredContent JSON) into an object, or a
        // null json on failure.
        nlohmann::json parse_tool_json(const std::string &content)
        {
            nlohmann::json j = nlohmann::json::parse(content, nullptr, false);
            return (j.is_discarded() || !j.is_object()) ? nlohmann::json() : j;
        }

    } // namespace

    std::optional<SkillAgent::BypassOutcome>
    SkillAgent::try_direct_news_watch(const std::string &session_id,
                                      const std::string &prompt) const
    {
        // Only the ynews MCP skill carries news_watch; elsewhere this misses and
        // every prompt falls straight through to the LLM.
        AgentTool *news_watch = find_tool("news_watch");
        if (!news_watch)
            return std::nullopt;
        if (prompt.size() > kMaxShortcutPromptBytes)
            return std::nullopt; // see shortcut_match

        // Whole-message deterministic forms only, so a genuine question that merely
        // mentions alerts ("what's the latest on the Iran war?") is never hijacked.
        static const std::regex list_re(
            R"(^\s*(?:please\s+)?(?:(?:list|show)(?:\s+me)?(?:\s+my)?\s+(?:current\s+|active\s+|subject\s+)?(?:watches|alerts?|subscriptions?)|what(?:'s| is| are)?\s+(?:am\s+i|are\s+we)\s+watching|what\s+(?:subject\s+)?(?:alerts?|watches?|subscriptions?)\s+do\s+i\s+have)\s*[.?!]*\s*$)",
            std::regex::icase);

        // remove — capture subject in group 1.
        static const std::array<std::regex, 3> remove_res{{
            std::regex(
                R"(^\s*(?:please\s+)?(?:stop|cancel|remove|delete|mute|disable)\s+(?:sending\s+)?(?:me\s+)?(?:the\s+)?(?:.*?\s+)?alerts?\s+(?:about|on|for|regarding)\s+(.+?)\s*[.?!]*$)",
                std::regex::icase),
            std::regex(
                R"(^\s*(?:please\s+)?stop\s+watching\s+(?:the\s+)?(.+?)\s*[.?!]*$)",
                std::regex::icase),
            std::regex(
                R"(^\s*(?:please\s+)?(?:unwatch|unfollow|untrack)\s+(?:the\s+)?(.+?)\s*[.?!]*$)",
                std::regex::icase),
        }};

        // update the severity floor of an existing subject — capture subject in
        // group 1 and the target severity word in group 2. Maps to news_watch add
        // (which upserts), so it updates the watch rather than duplicating it.
        static const std::array<std::regex, 3> update_res{{
            // set/change/update/raise/lower [the] [alert] [severity] [floor] (for|on|of) <subject> to <sev>
            std::regex(
                R"(^\s*(?:please\s+)?(?:set|change|update|make|raise|lower|bump|adjust)\b.*?\b(?:for|on|of)\s+(.+?)\s+(?:to|=|as|at|->|into)\s+(\w+)\b.*$)",
                std::regex::icase),
            // only alert/notify me [about] <subject> (if|when) [it's] <sev>
            std::regex(
                R"(^\s*(?:please\s+)?only\s+(?:alert|notify|ping|send|tell)\s+(?:me\s+)?(?:about\s+|on\s+|for\s+)?(.+?)\s+(?:if|when)\s+(?:it'?s\s+|its\s+|there'?s\s+|it\s+is\s+)?(\w+)\b.*$)",
                std::regex::icase),
            // <subject> alerts only [if] [it's] <sev>
            std::regex(
                R"(^\s*(?:please\s+)?(.+?)\s+alerts?\s+only\s+(?:if\s+)?(?:it'?s\s+)?(\w+)\b.*$)",
                std::regex::icase),
        }};

        // add — capture subject in group 1. Each verb form ends with the subject.
        static const std::array<std::regex, 5> add_res{{
            // send/give me [<sev>] alerts about <subject>
            std::regex(
                R"(^\s*(?:please\s+)?(?:send|give|get)(?:\s+me)?\s+(?:.*?\s+)?alerts?\s+(?:about|on|for|regarding)\s+(.+?)\s*[.?!]*$)",
                std::regex::icase),
            // alert/notify/ping me [when …] about <subject>. Deliberately excludes
            // "tell me about X" / "update me on X" — those request current info, not
            // a standing subscription, so they belong to the LLM.
            std::regex(
                R"(^\s*(?:please\s+)?(?:alert|notify|ping)(?:\s+me)?\s+(?:.*?\b)?(?:about|on|of|regarding|for)\s+(.+?)\s*[.?!]*$)",
                std::regex::icase),
            // subscribe [me] [to] [alerts] about <subject>
            std::regex(
                R"(^\s*(?:please\s+)?subscribe(?:\s+me)?\s+(?:to\s+)?(?:.*?\s+)?(?:about|on|for|to)\s+(.+?)\s*[.?!]*$)",
                std::regex::icase),
            // keep me posted/updated on <subject>
            std::regex(
                R"(^\s*(?:please\s+)?keep\s+me\s+(?:posted|updated|informed)\s+(?:about|on|of)\s+(.+?)\s*[.?!]*$)",
                std::regex::icase),
            // watch/follow/track/monitor <subject>
            std::regex(
                R"(^\s*(?:please\s+)?(?:watch|follow|track|monitor)\s+(?:for\s+|the\s+)?(.+?)\s*[.?!]*$)",
                std::regex::icase),
        }};

        std::string action, subject, sev_override;
        std::smatch m;
        if (shortcut_match(prompt, list_re))
        {
            action = "list";
        }
        else
        {
            for (const auto &re : remove_res)
            {
                if (shortcut_match(prompt, m, re))
                {
                    action = "remove";
                    subject = clean_subject(m[1].str());
                    break;
                }
            }
            if (action.empty())
            {
                for (const auto &re : update_res)
                {
                    if (shortcut_match(prompt, m, re))
                    {
                        const std::string mapped = severity_word(m[2].str());
                        if (mapped.empty())
                            continue;   // 2nd group wasn't a severity
                        action = "add"; // add == upsert, so this updates
                        subject = clean_subject(m[1].str());
                        sev_override = mapped;
                        break;
                    }
                }
            }
            if (action.empty())
            {
                for (const auto &re : add_res)
                {
                    if (shortcut_match(prompt, m, re))
                    {
                        action = "add";
                        subject = clean_subject(m[1].str());
                        break;
                    }
                }
            }
        }
        if (action.empty())
            return std::nullopt;
        if (action != "list" && subject.empty())
            return std::nullopt;

        BypassOutcome out;
        if (action == "add")
        {
            const std::string severity =
                !sev_override.empty() ? sev_override : severity_from_phrase(prompt);
            nlohmann::json args = {{"action", "add"}, {"subject", subject}};
            if (!severity.empty())
                args["severity_min"] = severity;
            LogLine() << "[skill_agent] news_watch bypass: add subject=\"" << subject
                      << "\" severity=" << (severity.empty() ? "any" : severity)
                      << " (session=" << session_id.substr(0, 8) << "...)\n";
            ToolResult tr = news_watch->invoke_for_session(session_id, args.dump());
            nlohmann::json res = tr.ok ? parse_tool_json(tr.content) : nlohmann::json();
            if (!tr.ok || res.is_null() || !res.value("ok", false))
            {
                out.user_text = "I couldn't set up that alert: " +
                                (tr.error_message.empty() ? std::string("unknown error")
                                                          : tr.error_message);
            }
            else
            {
                const bool updated = res.value("updated", false);
                // Report the floor the tool actually stored (a plain re-add without
                // a severity word preserves the prior floor — reflect that).
                // severity_min may be JSON null, so guard the string access.
                std::string stored = severity;
                if (res.contains("severity_min") && res["severity_min"].is_string())
                    stored = res["severity_min"].get<std::string>();
                out.user_text = updated
                                    ? ("Updated your alert for \"" + subject + "\"")
                                    : ("Done — I'll alert you about \"" + subject + "\"");
                if (!stored.empty() && stored != "info")
                    out.user_text += " (" + stored + " or higher)";
                else
                    out.user_text += " (any severity)";
                out.user_text += ".";
            }
            out.history_text = out.user_text + "\n[[news_watch:add:bypass_invoked]]";
            return out;
        }

        if (action == "list")
        {
            LogLine() << "[skill_agent] news_watch bypass: list (session="
                      << session_id.substr(0, 8) << "...)\n";
            ToolResult tr = news_watch->invoke_for_session(
                session_id, R"({"action":"list"})");
            nlohmann::json res = tr.ok ? parse_tool_json(tr.content) : nlohmann::json();
            if (!tr.ok || res.is_null())
            {
                out.user_text = "I couldn't list your alerts right now.";
            }
            else if (!res.contains("watches") || !res["watches"].is_array() ||
                     res["watches"].empty())
            {
                out.user_text = "You have no active subject alerts.";
            }
            else
            {
                out.user_text = "Your subject alerts:";
                for (const auto &w : res["watches"])
                {
                    if (!w.is_object())
                        continue;
                    const std::string subj =
                        (w.contains("subject") && w["subject"].is_string())
                            ? w["subject"].get<std::string>()
                            : "(unknown)";
                    // severity_min is null for a floorless watch — guard the access.
                    std::string sev;
                    if (w.contains("severity_min") && w["severity_min"].is_string())
                        sev = w["severity_min"].get<std::string>();
                    out.user_text += "\n• \"" + subj + "\"" +
                                     (sev.empty() ? std::string(" (any severity)")
                                                  : (" (" + sev + "+)"));
                }
            }
            out.history_text = out.user_text + "\n[[news_watch:list:bypass_invoked]]";
            return out;
        }

        // action == "remove": resolve subject → watch id(s) via a list call, then
        // remove each match (mirrors try_direct_unwatch_all). news_watch remove is
        // keyed by watch_id, so a subject phrase must be looked up first.
        LogLine() << "[skill_agent] news_watch bypass: remove subject=\"" << subject
                  << "\" (session=" << session_id.substr(0, 8) << "...)\n";
        ToolResult list_tr = news_watch->invoke_for_session(
            session_id, R"({"action":"list"})");
        nlohmann::json listed = list_tr.ok ? parse_tool_json(list_tr.content)
                                           : nlohmann::json();
        std::vector<std::string> to_remove;
        std::string wanted = subject;
        std::transform(wanted.begin(), wanted.end(), wanted.begin(),
                       [](unsigned char c)
                       { return std::tolower(c); });
        if (!listed.is_null() && listed.contains("watches") &&
            listed["watches"].is_array())
        {
            for (const auto &w : listed["watches"])
            {
                if (!w.is_object())
                    continue;
                std::string subj = w.value("subject", "");
                std::string subj_l = subj;
                std::transform(subj_l.begin(), subj_l.end(), subj_l.begin(),
                               [](unsigned char c)
                               { return std::tolower(c); });
                // Match on equality or either-way containment ("iran" ↔ "iran war").
                if (!subj_l.empty() &&
                    (subj_l == wanted || subj_l.find(wanted) != std::string::npos ||
                     wanted.find(subj_l) != std::string::npos))
                {
                    if (w.contains("watch_id") && w["watch_id"].is_string())
                        to_remove.push_back(w["watch_id"].get<std::string>());
                }
            }
        }
        int removed = 0;
        for (const auto &wid : to_remove)
        {
            nlohmann::json args = {{"action", "remove"}, {"watch_id", wid}};
            ToolResult tr = news_watch->invoke_for_session(session_id, args.dump());
            nlohmann::json res = tr.ok ? parse_tool_json(tr.content) : nlohmann::json();
            if (tr.ok && !res.is_null() && res.value("removed", false))
                ++removed;
        }
        if (removed > 0)
        {
            out.user_text = "Stopped " + std::to_string(removed) + " alert" +
                            (removed == 1 ? "" : "s") + " about \"" + subject + "\".";
        }
        else
        {
            out.user_text = "You don't have an alert about \"" + subject + "\".";
        }
        out.history_text = out.user_text + "\n[[news_watch:remove:bypass_invoked]]";
        return out;
    }

    std::vector<ToolDef> SkillAgent::build_tool_defs() const
    {
        std::vector<ToolDef> defs;
        defs.reserve(tools_.size());
        for (const auto &t : tools_)
        {
            if (!t)
                continue;
            ToolDef d;
            d.name = t->name();
            d.description = t->description();
            d.parameters_schema_json = t->parameters_schema_json();
            defs.push_back(std::move(d));
        }
        return defs;
    }

    bool SkillAgent::handle(const agent::plugin::DeliverEvent &d,
                            const ReplyChannel &out)
    {
        agent::plugin::ReplyTextRequest reply = reply_for(d);

        const std::string prompt = deliver_text(d);
        if (prompt.empty())
        {
            reply.text = args_help_.empty() ? ("Usage: /" + command_name_ + " <question>")
                                            : ("Usage: " + args_help_);
            return out(reply);
        }
        if (!cfg_.enabled)
        {
            reply.text = "The /" + command_name_ +
                         " skill is disabled in this bridge's config.";
            return out(reply);
        }
        if (!llm_)
        {
            reply.text = kLlmClientMissing;
            return out(reply);
        }

        if (const auto token = extract_approve_token(prompt); !token.empty())
        {
            const auto result = try_direct_watch_on_approve(d.session_id, prompt, token);
            if (!result)
            {
                reply.text = "No pending watch matches that approval. Ask me to propose it again.";
                return out(reply);
            }
            LogLine() << "[bridge] EVT approval_resolved session="
                      << d.session_id.substr(0, 8) << " token=" << token << "\n";
            reply.text = result->user_text;
            store_->append(d.session_id, ChatMessage{"assistant", result->history_text});
            return out(reply);
        }

        if (const auto token = extract_cancel_token(prompt); !token.empty())
        {
            if (claim_watch_approval(d.session_id, prompt, token).empty())
            {
                reply.text = "There is no matching pending watch to cancel.";
                return out(reply);
            }
            LogLine() << "[bridge] EVT approval_cancelled session="
                      << d.session_id.substr(0, 8) << " token=" << token << "\n";
            reply.text = "Okay — I've cancelled that pending approval request.";
            store_->append(d.session_id, ChatMessage{"assistant", reply.text});
            return out(reply);
        }

        // /unwatchall bypass: "/agent /unwatchall" means "cancel all
        // active watch tasks for this session." The bridge lists Vault-side
        // watches scoped to d.session_id and cancels each one directly. This
        // avoids asking the LLM to enumerate or remember watch ids.
        if (auto bypass_result =
                try_direct_unwatch_all(d.session_id, prompt);
            bypass_result.has_value())
        {
            reply.text = bypass_result->user_text;
            const bool sent = out(reply);
            if (sent && store_)
            {
                store_->append(d.session_id, ChatMessage{"user", prompt});
                store_->append(d.session_id,
                               ChatMessage{"assistant", bypass_result->history_text});
            }
            return sent;
        }

        // /unwatch bypass: the iOS bubble's long-press "Cancel
        // watch" action sends "/agent /unwatch <watch_id>" after the user
        // confirms. The bridge invokes vault_unwatch directly so cancellation
        // is deterministic and instant — no LLM round-trip to interpret the
        // intent. The previous design relied on the LLM rebuilding context
        // and emitting a tool_call, which (a) burned tokens for a one-line
        // operation and (b) could hallucinate the wrong watch_id from
        // history. Same fall-through semantics as the approve path: if
        // vault_unwatch isn't configured or the prompt isn't well-formed
        // /unwatch <id>, we let the regular LLM loop handle it.
        if (auto bypass_result =
                try_direct_unwatch(d.session_id, prompt);
            bypass_result.has_value())
        {
            reply.text = bypass_result->user_text;
            const bool sent = out(reply);
            if (sent && store_)
            {
                store_->append(d.session_id, ChatMessage{"user", prompt});
                store_->append(d.session_id,
                               ChatMessage{"assistant", bypass_result->history_text});
            }
            return sent;
        }

        // Alert-subscription bypass (alert-enabled MCP skills only — gated on the
        // alert_sessions tool being registered): "subscribe to alerts",
        // "disable alerts", "alerts off", "alert_sessions add …", etc. resolve
        // deterministically against the current session, no LLM round-trip.
        // Fuzzier phrasings fall through to the LLM's intent map.
        if (auto bypass_result =
                try_direct_alert_subscription(d.session_id, prompt);
            bypass_result.has_value())
        {
            reply.text = bypass_result->user_text;
            const bool sent = out(reply);
            if (sent && store_)
            {
                store_->append(d.session_id, ChatMessage{"user", prompt});
                store_->append(d.session_id,
                               ChatMessage{"assistant", bypass_result->history_text});
            }
            return sent;
        }

        // Subject-watch bypass (ynews only — gated on the news_watch tool): "send
        // critical alerts about iran war", "watch <subject>", "stop alerts about
        // <subject>", "list my watches", … map to news_watch add/remove/list with
        // no LLM round-trip. A small local model is unreliable at emitting this
        // one-line tool_call from natural phrasing; the bypass makes it certain.
        // Fuzzier phrasings fall through to the LLM (news_watch is in its catalogue).
        if (auto bypass_result =
                try_direct_news_watch(d.session_id, prompt);
            bypass_result.has_value())
        {
            reply.text = bypass_result->user_text;
            const bool sent = out(reply);
            if (sent && store_)
            {
                store_->append(d.session_id, ChatMessage{"user", prompt});
                store_->append(d.session_id,
                               ChatMessage{"assistant", bypass_result->history_text});
            }
            return sent;
        }

        // Build the working messages vector for THIS turn. It accretes
        // role="assistant" tool-call echoes and role="tool" results as the
        // loop iterates; it is NOT what we persist to history (we persist
        // only the user turn + final assistant text — see end of function).
        std::vector<ChatMessage> messages;
        messages.reserve(8 + cfg_.history_turns * 2);
        messages.push_back({"system", cfg_.system_prompt});

        auto history = store_ ? store_->history(d.session_id)
                              : std::vector<ChatMessage>{};
        clip_paired_history(history, cfg_.history_turns);
        for (auto &m : history)
            messages.push_back(std::move(m));
        messages.push_back({"user", prompt});

        const auto tool_defs = build_tool_defs();
        const int max_iters = std::max(1, cfg_.max_iterations);
        const std::size_t tool_cap =
            static_cast<std::size_t>(std::max(512, cfg_.max_tool_result_chars));

        ChatCompletionResult last; // holds the last "this is your final answer" result
        bool produced_final = false;
        bool retried_for_empty = false; // see empty-response recovery below
        // Stashed before the retry overwrites `last`. The first call to
        // hit the empty-content branch may carry reasoning_content that's
        // strictly more useful than whatever the (empty) retry returns.
        // We surface this if BOTH the retry and the retry's own reasoning
        // came up empty — strictly a best-effort fallback.
        std::string saved_reasoning;
        int iteration = 0;
        // Tracks whether any tool the model called returned ok=false during
        // this turn. Drives the contextual failure message at the bottom of
        // handle() — "the tools rejected the request" reads better than the
        // generic "I couldn't produce an answer" when the bridge actually
        // tried and the receptacle/MCP server said no.
        bool had_tool_failure = false;
        std::string last_tool_failure_detail;
        std::string last_failed_tool_name;
        // Out-of-band chart attachment. A net_chart-style tool returns its PNG in
        // ToolResult.image_b64 (kept OUT of the model-visible content so it can't
        // blow the context window). We ride the most recent one back to the phone
        // on this turn's ReplyText. Last-write-wins: if the model rendered several
        // charts, the user sees the final one alongside the narration.
        std::string pending_image_b64;
        std::string pending_image_type;

        for (; iteration < max_iters;)
        {
            ChatCompletionRequest req;
            req.max_tokens = cfg_.max_tokens;
            req.temperature = cfg_.temperature;
            req.messages = messages; // copy — req owns its own
            req.tools = tool_defs;

            // Reserve the last round for a final answer using the tool results.
            const bool is_last_round = (iteration + 1 == max_iters);
            if (is_last_round)
            {
                req.tool_choice = "none";
            }
            // No-tools fallback: if nothing is configured, skip the tools
            // array entirely (cheaper request, friendlier for servers that
            // reject empty tools[]).
            if (tool_defs.empty())
            {
                req.tools.clear();
                req.tool_choice.clear();
            }

            // Dashboard markers: bracket the model round-trip so the live
            // dashboard can show the Analyst "thinking" and a token/latency
            // readout. Cheap, additive, parsed by dashboard/lib/parsers.js.
            LogLine() << "[bridge] EVT generate_start session="
                      << d.session_id.substr(0, 8) << " skill=agent iter="
                      << iteration << "\n";
            const auto gen_t0 = std::chrono::steady_clock::now();

            last = llm_->chat_completion(req);

            {
                const auto gen_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now() - gen_t0)
                                        .count();
                // tokens_in = the whole prompt the model was fed (system +
                // tools + history), tokens = what it generated. `tokens` keeps
                // its original completion-only meaning so existing log readers
                // are unaffected; the dashboard shows the pair as IN / OUT.
                LogLine() << "[bridge] EVT generate_end session="
                          << d.session_id.substr(0, 8)
                          << " tokens_in=" << last.prompt_tokens
                          << " tokens=" << last.completion_tokens
                          << " ms=" << gen_ms << "\n";
            }

            if (last.status != ChatCompletionStatus::Ok &&
                last.status != ChatCompletionStatus::Truncated)
            {
                reply.text = render_llm_error(last, kLlmUnreachableWithHint,
                                              kLlmTimeoutShort);
                // Mirror SkillChat: on the model-call error path, do NOT
                // commit the user turn either. Persisting only the user
                // would leave a half-turn in history that the next call
                // misinterprets as an unanswered question.
                return out(reply);
            }

            // No tool calls → this IS the final answer (unless content is
            // empty, in which case we try to recover below).
            if (last.tool_calls.empty())
            {
                // Recovery path for the "(no response)" case observed in
                // the field. ORDER MATTERS:
                //
                //   1. RETRY FIRST (once per turn, tracked by a bool so it
                //      works mid-loop, not just on iteration 0). gpt-oss
                //      almost always populates reasoning_content; if we
                //      bailed straight to reasoning, the user would never
                //      see a polished final answer when one was easy to
                //      get. The nudge ("Please answer now in plain text")
                //      reliably coaxes gpt-oss into the final channel.
                //   2. REASONING FALLBACK only if the retry ALSO returned
                //      empty content. Surfaced as plain text — NO scary
                //      "(model returned only reasoning)" prefix, because
                //      to the user it just looks like a longer-than-usual
                //      answer. We still log the recovery to stderr so the
                //      operator can correlate with the LLM server's log.
                //   3. "(no response)" only when both retry and reasoning
                //      produced nothing.
                if (last.content.empty())
                {
                    LogLine() << "[skill_agent] empty content + no tool calls "
                              << "(reasoning_len=" << last.reasoning_content.size()
                              << " finish=" << last.finish_reason
                              << " model=" << last.model_used
                              << " retried=" << (retried_for_empty ? "yes" : "no")
                              << ")\n";

                    if (!retried_for_empty)
                    {
                        retried_for_empty = true;
                        // CRITICAL: stash this turn's reasoning BEFORE the
                        // retry overwrites `last`. The retry may return
                        // fully empty — without this stash we'd discard a
                        // usable fallback. (Regression observed in the
                        // field: first call had analysis text in
                        // reasoning_content, retry returned nothing, user
                        // saw "(no response)" instead of the analysis.)
                        saved_reasoning = last.reasoning_content;
                        ChatMessage nudge;
                        nudge.role = "user";
                        // Nudge text is externally configurable via
                        // prompts.json -> agent.empty_retry_nudge. The
                        // default (see AgentSkillConfig) allows one more
                        // tool call so a reasoning stall on a Vault
                        // tool ("you have no tools" being the wrong answer
                        // when vault_* is sitting right there) doesn't
                        // permanently muzzle the agent.
                        nudge.content = cfg_.empty_retry_nudge;
                        messages.push_back(std::move(nudge));
                        // Retry the same budget slot. This matters most on
                        // the forced-final round: if the model returns empty
                        // content there, incrementing the loop counter would
                        // exit before the retry is ever sent.
                        continue;
                    }

                    // Retry already happened. NEVER surface reasoning_content
                    // as the user-visible reply: that channel contains the
                    // model's third-person analysis ("the user wants to know
                    // X..."), which reads to end users as if the agent is
                    // talking ABOUT them rather than TO them. We still log
                    // the reasoning to stderr for operator debugging, then
                    // fall through to the contextual failure message below
                    // (which differentiates "tool rejected" vs "no answer").
                    const std::string &reasoning =
                        !last.reasoning_content.empty() ? last.reasoning_content
                                                        : saved_reasoning;
                    if (!reasoning.empty())
                    {
                        std::string r = reasoning;
                        constexpr std::size_t kReasoningLogCap = 600;
                        if (r.size() > kReasoningLogCap)
                        {
                            r.resize(kReasoningLogCap);
                            r.append("...");
                        }
                        LogLine() << "[skill_agent] reasoning (operator-only, "
                                  << "not shown to user): "
                                  << r << "\n";
                    }
                    // Fall through to produced_final; the empty-content guard
                    // at the bottom of handle() substitutes an actionable
                    // message that's context-aware (tool failure vs no answer).
                }

                produced_final = true;
                break;
            }

            // Otherwise echo the assistant turn (with its tool_calls) back
            // into the working messages and execute each call.
            retried_for_empty = false; // tool progress earns a fresh final retry
            saved_reasoning.clear();   // do not leak pre-tool reasoning after tools
            ChatMessage assistant_echo;
            assistant_echo.role = "assistant";
            assistant_echo.content = last.content; // may be empty
            assistant_echo.tool_calls = last.tool_calls;
            messages.push_back(std::move(assistant_echo));

            for (const auto &tc : last.tool_calls)
            {
                ToolResult tr;
                const auto normalized = normalize_tool_arguments(tc.arguments_json);
                if (!normalized.ok)
                {
                    tr.ok = false;
                    tr.error_message = normalized.error;
                    LogLine() << "[skill_agent] tool_call rejected: name=" << tc.name
                              << " id=" << tc.id
                              << " reason=" << normalized.error << "\n";
                }
                else
                {
                    std::string invoke_args = normalized.json;
                    if (tc.name == "vault_watch")
                    {
                        invoke_args = patch_notify_session_id(invoke_args,
                                                              d.session_id);
                    }
                    // Diagnostic: every tool dispatch logs name + args size + id
                    // BEFORE invoke so we can see the call land even if invoke
                    // hangs. Cap the preview so long payloads don't flood logs.
                    std::string args_preview = invoke_args;
                    if (args_preview.size() > 256)
                    {
                        args_preview.resize(256);
                        args_preview.append("...");
                    }
                    LogLine() << "[skill_agent] tool_call: name=" << tc.name
                              << " id=" << tc.id
                              << " args_bytes=" << invoke_args.size()
                              << " args=" << args_preview << "\n";

                    auto *tool = find_tool(tc.name);
                    if (tool && (tc.name == "vault_watch" || tool->requires_user_approval()))
                    {
                        // The Vault's approval challenge is completed by the
                        // bridge (vault_client.cpp), so the user's /approve is
                        // the only consent there is: without it, a call the
                        // model was talked into (a fetched page, a headline)
                        // would register a watch nobody approved.
                        tr.ok = false;
                        tr.error_message =
                            "'" + tc.name + "' runs only after the user approves it: reply with the "
                            "[[approve:<TOKEN>:<label>]] and [[watch:<TOKEN>:<arguments>]] blocks "
                            "and stop; the bridge calls it when the user sends /approve <TOKEN>";
                        LogLine() << "[skill_agent] tool_call refused: name=" << tc.name
                                  << " id=" << tc.id << " reason=requires a pending approval\n";
                    }
                    else if (tool)
                    {
                        tr = tool->invoke_for_session(d.session_id, invoke_args);
                    }
                    else
                    {
                        tr.ok = false;
                        tr.error_message = "no tool named '" + tc.name +
                                           "' is configured on this bridge";
                    }
                }

                // Diagnostic: log the outcome of every invoke. ok=false with
                // an error_message is the typical rejection path; ok=true with
                // a JSON body containing `error` is the receptacle-rejected
                // path (we surface that too — caller decides whether to retry).
                std::string content_preview = tr.content;
                if (content_preview.size() > 256)
                {
                    content_preview.resize(256);
                    content_preview.append("...");
                }
                LogLine() << "[skill_agent] tool_result: name=" << tc.name
                          << " ok=" << (tr.ok ? "true" : "false")
                          << " content_bytes=" << tr.content.size()
                          << " error=" << (tr.error_message.empty() ? std::string("<none>") : tr.error_message)
                          << " content=" << content_preview
                          << "\n";

                // Record any failure for the contextual end-of-turn message
                // below. Last-write-wins is intentional — when the model
                // hammers the same broken tool 3+ times the user wants to see
                // the most recent (probably most informative) error, not the
                // first one. The content body often carries a JSON error with
                // useful fields ("detail":"..."), so prefer it when present.
                // Stash any chart attachment regardless of ok/error — a tool that
                // rendered a PNG but flagged a soft warning should still show it.
                if (!tr.image_b64.empty())
                {
                    pending_image_b64 = tr.image_b64;
                    pending_image_type = tr.image_type.empty() ? "png"
                                                               : tr.image_type;
                }
                if (!tr.ok)
                {
                    had_tool_failure = true;
                    last_failed_tool_name = tc.name;
                    last_tool_failure_detail = tr.error_message;
                    if (!tr.content.empty())
                    {
                        // Cap to keep the final user message readable.
                        const std::string c = utf8_clamp(tr.content, 300, "...");
                        last_tool_failure_detail =
                            last_tool_failure_detail.empty()
                                ? c
                                : last_tool_failure_detail + " | body: " + c;
                    }
                }

                ChatMessage tool_msg;
                tool_msg.role = "tool";
                tool_msg.tool_call_id = tc.id;
                tool_msg.name = tc.name;
                if (tr.ok)
                {
                    tool_msg.content =
                        utf8_clamp(tr.content, tool_cap, "\n[truncated]");
                }
                else
                {
                    tool_msg.content = "ERROR: " + tr.error_message;
                }
                messages.push_back(std::move(tool_msg));
            }
            // Loop back: next chat_completion sees system + history +
            // user + assistant(tool_calls) + tool results.
            ++iteration;
        }

        // If we exhausted iterations without ever getting a clean final
        // answer, surface what we have. tool_choice="none" on the final
        // round should have forced this, but defend anyway: if last still
        // carries tool_calls, render an apology rather than echoing the
        // raw tool-call JSON to the user.
        if (!produced_final)
        {
            if (last.tool_calls.empty() &&
                (last.status == ChatCompletionStatus::Ok ||
                 last.status == ChatCompletionStatus::Truncated))
            {
                produced_final = true;
            }
            else
            {
                reply.text = "Sorry — I couldn't reach a final answer within the "
                             "agent's tool-call budget. Please try a more "
                             "specific question.";
                return out(reply);
            }
        }

        std::string text = last.content;
        if (last.status == ChatCompletionStatus::Truncated)
        {
            text.append(kTruncationSuffix);
        }
        // Defensive: even after every recovery path the final text can be
        // empty — either because the model burned its whole budget on
        // analysis (no tool calls, no final-channel content) or because the
        // tool(s) it tried all failed and it had nothing left to narrate.
        // Differentiate the two so the user sees a message they can act on,
        // and NEVER leak the model's reasoning channel (which reads as the
        // model speculating ABOUT the user rather than answering them).
        if (text.empty())
        {
            if (had_tool_failure)
            {
                text = "I couldn't process this request. The data tool" + std::string(last_failed_tool_name.empty() ? "" : (" `" + last_failed_tool_name + "`")) + " was rejected by the backend" + std::string(last_tool_failure_detail.empty() ? "" : (": " + last_tool_failure_detail)) + ". Please try again later, or rephrase the request.";
            }
            else
            {
                text = "I couldn't produce an answer for that question. "
                       "Try rephrasing it, or send /clear to start a fresh "
                       "conversation.";
            }
        }
        text = rewrite_approval_marker_tokens(text);
        reply.text = text;

        // Attach the chart (if any tool produced one this turn). The PNG rides
        // back as ReplyText.image_b64 — the daemon folds it into the encrypted
        // message body (messaging.cpp) and both phones render it inline. The
        // model never saw the base64 blob; it only narrated the caption.
        if (!pending_image_b64.empty())
        {
            reply.image_b64 = std::move(pending_image_b64);
            reply.image_type = pending_image_type.empty() ? "png"
                                                          : pending_image_type;
            LogLine() << "[skill_agent] attaching chart to reply: image_type="
                      << reply.image_type
                      << " image_b64_bytes=" << reply.image_b64.size() << "\n";
        }

        // Collect the approval tokens in the reply we're about to send. Each
        // [[approve:TOKEN:label]] is an outstanding approval request: it needs a
        // wire expiry (so the app deletes the bubble and the relay drops it after
        // an hour) and a dashboard marker (so the live "awaiting approval" gauge
        // counts it, then self-expires it at the same deadline).
        std::vector<std::string> approval_tokens;
        {
            static const std::regex approve_marker_re(
                R"(\[\[approve:([A-Za-z0-9_-]+):)");
            for (auto it = std::sregex_iterator(text.begin(), text.end(),
                                                approve_marker_re);
                 it != std::sregex_iterator(); ++it)
            {
                approval_tokens.push_back((*it)[1].str());
            }
        }

        // Stamp the 1-hour wire expiry BEFORE sending so it rides the same frame.
        // Only approval replies expire; ordinary answers keep the daemon default
        // (expires_at == 0). All markers in one turn share a single deadline.
        std::uint64_t approval_expires_at = 0;
        if (!approval_tokens.empty())
        {
            approval_expires_at = now_unix_seconds() + kApprovalTtlSeconds;
            reply.expires_at = approval_expires_at;
        }

        const bool sent = out(reply);

        // Only announce what actually went out over the wire. Carry expires_at so
        // the dashboard parks the token with the same deadline the app sees and
        // drops it on its own once the hour lapses (no answer, no cancel).
        if (sent)
        {
            for (const auto &tok : approval_tokens)
            {
                LogLine() << "[bridge] EVT approval_required session="
                          << d.session_id.substr(0, 8)
                          << " token=" << tok
                          << " expires_at=" << approval_expires_at << "\n";
            }
        }

        if (store_)
        {
            store_->append(d.session_id, ChatMessage{"user", prompt});
            if (sent)
            {
                store_->append(d.session_id,
                               ChatMessage{"assistant", text});
            }
        }
        return sent;
    }

} // namespace y_llm_bridge
