// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// PolicyEngine — see include/y_agent_receptacle/policy.h.
#include "y_agent_receptacle/policy.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <random>
#include <sstream>
#include <unordered_set>
#include <utility>
#include <vector>

#include "agent/plugin_util.h"

namespace y_agent_receptacle
{
    namespace
    {
        bool secure_random_bytes(unsigned char *out, std::size_t len)
        {
            if (len == 0)
                return true;
            // The system's cryptographic source (arc4random, /dev/urandom,
            // BCryptGenRandom) through the shared SDK.
            if (agent::plugin::util::random_bytes(out, len))
                return true;

            std::random_device rd;
            for (std::size_t i = 0; i < len; ++i)
            {
                out[i] = static_cast<unsigned char>(rd() & 0xFFu);
            }
            return true;
        }
    } // namespace

    const char *verdict_label(PolicyVerdict v)
    {
        switch (v)
        {
        case PolicyVerdict::Allow:
            return "allow";
        case PolicyVerdict::DenyExpired:
            return "expired";
        case PolicyVerdict::DenyToolsNarrowed:
            return "tools_denied";
        case PolicyVerdict::DenyApprovalNeeded:
            return "approval_needed";
        case PolicyVerdict::DenyApprovalRefused:
            return "approval_refused";
        case PolicyVerdict::DenyMalformedApproval:
            return "approval_malformed";
        }
        return "unknown";
    }

    PolicyEngine::PolicyEngine() : PolicyEngine(Config{}) {}

    PolicyEngine::PolicyEngine(Config cfg) : cfg_(std::move(cfg))
    {
        if (cfg_.always_require_approval.empty())
        {
            // Defaults: capabilities
            // that should always demand operator approval before execution.
            cfg_.always_require_approval = {
                "shell.request",
                "payment.intent",
            };
        }
        for (const auto &s : cfg_.always_require_approval)
            always_require_.insert(s);
    }

    EffectiveTools PolicyEngine::intersect_tools(
        const std::vector<std::string> &handler_ceiling,
        const std::vector<std::string> &envelope_tools,
        const std::vector<std::string> &global_ceiling)
    {
        EffectiveTools out;
        const bool has_handler = !handler_ceiling.empty();
        const bool has_global = !global_ceiling.empty();
        const bool has_env = !envelope_tools.empty();
        out.enforced = has_handler || has_global || has_env;

        // No ceiling and no envelope hint ⇒ nothing to enforce; effective list
        // stays empty and the router treats it as "no tool concept here".
        if (!out.enforced)
            return out;

        // Start from the broadest possible: the handler's ceiling if it has
        // one, otherwise the global ceiling. If both exist, take their
        // intersection — both are HOST policy and must both be honoured.
        std::unordered_set<std::string> host;
        if (has_handler)
        {
            host.insert(handler_ceiling.begin(), handler_ceiling.end());
            if (has_global)
            {
                // Intersect with global (keep only items in both).
                std::unordered_set<std::string> g(global_ceiling.begin(),
                                                  global_ceiling.end());
                for (auto it = host.begin(); it != host.end();)
                {
                    if (g.find(*it) == g.end())
                        it = host.erase(it);
                    else
                        ++it;
                }
            }
        }
        else if (has_global)
        {
            host.insert(global_ceiling.begin(), global_ceiling.end());
        }

        // If host has no ceiling but the envelope DID narrow, the envelope is
        // the entire effective list — peers can narrow even when host is open.
        if (host.empty() && !has_handler && !has_global)
        {
            if (has_env)
            {
                out.allowed = envelope_tools;
                // Dedup while preserving order.
                std::unordered_set<std::string> seen;
                out.allowed.erase(std::remove_if(out.allowed.begin(), out.allowed.end(),
                                                 [&seen](const std::string &s)
                                                 {
                                                     if (!seen.insert(s).second)
                                                         return true;
                                                     return false;
                                                 }),
                                  out.allowed.end());
                return out;
            }
            return out;
        }

        // If envelope didn't narrow, effective set IS the host ceiling.
        if (!has_env)
        {
            out.allowed.assign(host.begin(), host.end());
            std::sort(out.allowed.begin(), out.allowed.end());
            return out;
        }

        // Intersect envelope ∩ host. Preserve envelope's order so peer-facing
        // logs look like the request did.
        for (const auto &t : envelope_tools)
        {
            if (host.find(t) != host.end())
            {
                // Dedup against already-added items in `out.allowed`.
                if (std::find(out.allowed.begin(), out.allowed.end(), t) ==
                    out.allowed.end())
                {
                    out.allowed.push_back(t);
                }
            }
        }
        if (out.allowed.empty())
        {
            out.empty_after_narrow = true;
        }
        return out;
    }

    PolicyVerdict PolicyEngine::check_ttl(const Envelope &env,
                                          std::uint64_t received_at_ms,
                                          std::uint64_t expires_at_ms,
                                          std::uint64_t now_ms,
                                          std::string *detail) const
    {
        // Y session deadline takes precedence — if the Y layer says this
        // message is expired, no envelope-level extension can revive it.
        if (expires_at_ms > 0 && now_ms > expires_at_ms)
        {
            if (detail)
            {
                std::ostringstream os;
                os << "message_expired (now_ms=" << now_ms
                   << " > expires_at_ms=" << expires_at_ms << ")";
                *detail = os.str();
            }
            return PolicyVerdict::DenyExpired;
        }
        // Envelope-level TTL is advisory: if the sender said "valid for N
        // seconds", reject anything older. We anchor to received_at_ms because
        // the envelope itself has no timestamp field in v1 (a future revision
        // could add `issued_at`).
        if (env.ttl_seconds > 0 && received_at_ms > 0)
        {
            const std::uint64_t envelope_deadline_ms =
                received_at_ms + env.ttl_seconds * 1000ull;
            if (now_ms > envelope_deadline_ms)
            {
                if (detail)
                {
                    std::ostringstream os;
                    os << "envelope_ttl_exceeded (now_ms=" << now_ms
                       << " > envelope_deadline_ms=" << envelope_deadline_ms << ")";
                    *detail = os.str();
                }
                return PolicyVerdict::DenyExpired;
            }
        }
        return PolicyVerdict::Allow;
    }

    bool PolicyEngine::capability_requires_approval(const std::string &capability) const
    {
        return always_require_.find(capability) != always_require_.end();
    }

    namespace
    {

        // FNV-1a 64-bit over a byte range, hex-encoded.
        std::string fnv1a_hex(const void *data, std::size_t len)
        {
            const auto *p = static_cast<const unsigned char *>(data);
            std::uint64_t h = 14695981039346656037ull;
            for (std::size_t i = 0; i < len; ++i)
            {
                h ^= static_cast<std::uint64_t>(p[i]);
                h *= 1099511628211ull;
            }
            static constexpr char hex[] = "0123456789abcdef";
            std::string out(16, '0');
            for (int i = 15; i >= 0; --i)
            {
                out[static_cast<std::size_t>(i)] = hex[h & 0xF];
                h >>= 4;
            }
            return out;
        }

        // Stable non-cryptographic fingerprint of the envelope payload. Bound into
        // approval tokens so a peer cannot swap body fields between pending and
        // confirm.
        //
        // `confirm_token` is deliberately EXCLUDED from the hash, and a JSON body
        // is re-dumped canonically before hashing. Both are load-bearing: the
        // confirm token is minted on the FIRST pass, so the peer cannot possibly
        // have included it in the body it already sent, and the handler contract
        // (WatchRegisterHandler) then obliges it to resubmit with
        // payload.confirm_token == envelope.reply_to. Fingerprinting the raw bytes
        // made this gate and that handler check mutually exclusive — every
        // approval-gated call died with approval_token_payload_mismatch. Re-dumping
        // additionally absorbs key-order and whitespace differences introduced by
        // the peer re-serialising the body to patch that one field.
        //
        // The anti-swap property is unaffected: every field EXCEPT the token the
        // receptacle itself minted is still bound to the pending record.
        std::string payload_fingerprint(const std::vector<std::uint8_t> &payload)
        {
            auto body = nlohmann::json::parse(payload.begin(), payload.end(),
                                              nullptr, /*allow_exceptions=*/false);
            if (!body.is_discarded() && body.is_object())
            {
                body.erase("confirm_token");
                const std::string canonical = body.dump();
                return fnv1a_hex(canonical.data(), canonical.size());
            }
            // Non-JSON payload (CBOR / opaque binary): hash the bytes as-is.
            return fnv1a_hex(payload.data(), payload.size());
        }

    } // namespace

    std::string PolicyEngine::mint_token()
    {
        // Tokens are 32 bytes from the OS randomness source, lowercase hex. Do
        // not use counters or model-provided placeholders here: this token is the
        // one-shot capability the approval gate consumes on the second pass.
        std::array<unsigned char, 32> bytes{};
        secure_random_bytes(bytes.data(), bytes.size());

        std::ostringstream os;
        static constexpr char hex[] = "0123456789abcdef";
        for (unsigned char b : bytes)
        {
            os << hex[(b >> 4) & 0x0F] << hex[b & 0x0F];
        }
        return os.str();
    }

    void PolicyEngine::evict_expired_locked()
    {
        const auto now = std::chrono::steady_clock::now();
        for (auto it = pending_.begin(); it != pending_.end();)
        {
            if (it->second.expires_at <= now)
                it = pending_.erase(it);
            else
                ++it;
        }
        // Bound the map size too — even with valid TTLs an attacker could
        // generate confirm-token requests forever. Evict oldest-first if over
        // cap; this is O(n) but n is bounded by max_pending so we wear it.
        while (pending_.size() > cfg_.max_pending)
        {
            auto oldest = pending_.begin();
            for (auto it = pending_.begin(); it != pending_.end(); ++it)
            {
                if (it->second.expires_at < oldest->second.expires_at)
                    oldest = it;
            }
            pending_.erase(oldest);
        }
    }

    PolicyVerdict PolicyEngine::check_approval(const Envelope &env,
                                               const std::string &capability,
                                               const std::string &session_id,
                                               std::string &confirm_token_out,
                                               std::string *detail)
    {
        const bool explicit_request =
            env.policy.requires_user_approval ||
            capability_requires_approval(capability);
        const std::string fp = payload_fingerprint(env.payload);

        // If the envelope quotes a reply_to and we have a pending token for it,
        // this IS the resubmission — consume the token and allow.
        if (!env.reply_to.empty())
        {
            std::lock_guard<std::mutex> lk(mu_);
            evict_expired_locked();
            auto it = pending_.find(env.reply_to);
            if (it != pending_.end())
            {
                // Defence-in-depth: a pending record with an empty bound
                // capability is treated as malformed and refused outright.
                // Such a record can only arise from a test affordance misuse
                // — production paths always bind a non-empty capability when
                // they mint a token. Refusing here means that even if a
                // wildcard pending entry somehow lands in the map, it cannot
                // satisfy a real check_approval call.
                if (it->second.capability.empty())
                {
                    if (detail)
                    {
                        *detail = "approval_token_wildcard_refused (stored "
                                  "record has no bound capability)";
                    }
                    pending_.erase(it);
                    return PolicyVerdict::DenyMalformedApproval;
                }
                if (it->second.capability != capability)
                {
                    if (detail)
                    {
                        *detail = "approval_token_capability_mismatch (token was "
                                  "issued for '" +
                                  it->second.capability + "', "
                                                          "request is for '" +
                                  capability + "')";
                    }
                    pending_.erase(it);
                    return PolicyVerdict::DenyMalformedApproval;
                }
                if (it->second.session_id != session_id)
                {
                    if (detail)
                    {
                        *detail = "approval_token_session_mismatch";
                    }
                    pending_.erase(it);
                    return PolicyVerdict::DenyMalformedApproval;
                }
                if (it->second.payload_fp != fp)
                {
                    if (detail)
                    {
                        *detail = "approval_token_payload_mismatch (request body "
                                  "changed between pending and confirm)";
                    }
                    pending_.erase(it);
                    return PolicyVerdict::DenyMalformedApproval;
                }
                pending_.erase(it); // single-use
                return PolicyVerdict::Allow;
            }
            // A reply_to that's NOT in pending_ + the envelope demands
            // approval ⇒ token forgotten / replayed. Reject.
            if (explicit_request)
            {
                if (detail)
                    *detail = "approval_token_unknown_or_expired";
                return PolicyVerdict::DenyMalformedApproval;
            }
            // Otherwise the reply_to is just a regular correlation handle for
            // some other purpose; fall through.
        }

        if (!explicit_request)
            return PolicyVerdict::Allow;

        std::lock_guard<std::mutex> lk(mu_);
        evict_expired_locked();
        Pending p;
        p.capability = capability;
        p.session_id = session_id;
        p.payload_fp = fp;
        p.expires_at = std::chrono::steady_clock::now() + cfg_.approval_ttl;
        bool inserted_token = false;
        for (int attempt = 0; attempt < 16; ++attempt)
        {
            confirm_token_out = mint_token();
            auto inserted = pending_.emplace(confirm_token_out, p);
            if (inserted.second)
            {
                inserted_token = true;
                break;
            }
        }
        if (!inserted_token)
        {
            if (detail)
                *detail = "approval_token_generation_failed";
            confirm_token_out.clear();
            return PolicyVerdict::DenyApprovalRefused;
        }
        // Detail string is destined for the AuditRecord that flows into the
        // daemon's per-session event log. The token itself is intentionally
        // omitted: it already round-trips back to the peer in the pending-
        // approval response body and persisting it in a log file would convert
        // a one-shot peer-held value into a log-retrievable secret for the
        // entire TTL window. The capability label is enough for operator
        // correlation; the message_id (already on the AuditRecord) ties the
        // log line to a specific Deliver.
        if (detail)
            *detail = "approval_pending (capability=" + capability + ")";
        return PolicyVerdict::DenyApprovalNeeded;
    }

    std::size_t PolicyEngine::pending_count() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        return pending_.size();
    }

    void PolicyEngine::inject_pending(std::string token,
                                      std::string bound_capability,
                                      std::chrono::seconds ttl_override,
                                      std::string session_id,
                                      std::string payload_fp)
    {
        // A pending record without a bound capability would be a wildcard
        // approval — refuse outright. (check_approval will ALSO reject empty
        // capabilities on the consume side, so this is belt + braces.)
        if (bound_capability.empty())
            return;
        std::lock_guard<std::mutex> lk(mu_);
        Pending p;
        p.capability = std::move(bound_capability);
        p.session_id = std::move(session_id);
        p.payload_fp = std::move(payload_fp);
        const auto ttl = ttl_override == std::chrono::seconds::zero()
                             ? cfg_.approval_ttl
                             : ttl_override;
        p.expires_at = std::chrono::steady_clock::now() + ttl;
        pending_.emplace(std::move(token), std::move(p));
    }
} // namespace y_agent_receptacle
