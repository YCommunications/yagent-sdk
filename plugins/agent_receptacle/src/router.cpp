// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// CapabilityRouter — see include/y_agent_receptacle/router.h.
#include "y_agent_receptacle/router.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <sstream>
#include <utility>

namespace y_agent_receptacle
{
    namespace plug = agent::plugin;

    namespace
    {
        std::uint64_t now_ms()
        {
            return static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
        }

        // Build a small JSON object body. Used for the receptacle's own structured
        // reply payloads (errors, pending_approval). No nlohmann/json here — the
        // router file is hot-pathy and we'd rather keep its compile time tight.
        std::string build_json_object(
            std::initializer_list<std::pair<std::string_view, std::string>> kv)
        {
            std::string out = "{";
            bool first = true;
            auto escape = [&out](std::string_view s)
            {
                for (char c : s)
                {
                    switch (c)
                    {
                    case '"':
                        out += R"(\")";
                        break;
                    case '\\':
                        out += R"(\\)";
                        break;
                    case '\n':
                        out += R"(\n)";
                        break;
                    case '\r':
                        out += R"(\r)";
                        break;
                    case '\t':
                        out += R"(\t)";
                        break;
                    default:
                        if (static_cast<unsigned char>(c) < 0x20)
                        {
                            constexpr char hex[] = "0123456789abcdef";
                            out += "\\u00";
                            out += hex[(c >> 4) & 0xF];
                            out += hex[c & 0xF];
                        }
                        else
                        {
                            out += c;
                        }
                    }
                }
            };
            for (const auto &p : kv)
            {
                if (!first)
                    out += ',';
                first = false;
                out += '"';
                escape(p.first);
                out += R"(":")";
                escape(p.second);
                out += '"';
            }
            out += '}';
            return out;
        }

        std::vector<std::uint8_t> bytes_of(const std::string &s)
        {
            return std::vector<std::uint8_t>(
                reinterpret_cast<const std::uint8_t *>(s.data()),
                reinterpret_cast<const std::uint8_t *>(s.data()) + s.size());
        }

    } // namespace

    const char *status_label(DispatchStatus s)
    {
        switch (s)
        {
        case DispatchStatus::Ok:
            return "ok";
        case DispatchStatus::MalformedEnvelope:
            return "malformed_envelope";
        case DispatchStatus::UnknownCapability:
            return "unknown_capability";
        case DispatchStatus::Expired:
            return "expired";
        case DispatchStatus::PolicyDenied:
            return "policy_denied";
        case DispatchStatus::PendingApproval:
            return "pending_approval";
        case DispatchStatus::HandlerError:
            return "handler_error";
        case DispatchStatus::Cancelled:
            return "cancelled";
        }
        return "unknown";
    }

    // ---------------------------------------------------------------------------
    // CapabilityRouter
    // ---------------------------------------------------------------------------

    CapabilityRouter::CapabilityRouter() : CapabilityRouter(Config{}) {}

    CapabilityRouter::CapabilityRouter(Config cfg) : cfg_(std::move(cfg))
    {
        if (cfg_.reply_protocol.empty())
            cfg_.reply_protocol = std::string(kProtocol);
    }

    bool CapabilityRouter::register_handler(std::shared_ptr<CapabilityHandler> h)
    {
        if (!h)
            return false;
        const std::string label = h->capability();
        if (label.empty())
            return false;
        if (by_capability_.count(label))
            return false;
        by_capability_.emplace(label, h);
        handlers_.push_back(std::move(h));
        return true;
    }

    CapabilityHandler *CapabilityRouter::find(std::string_view capability) const
    {
        auto it = by_capability_.find(std::string(capability));
        return it == by_capability_.end() ? nullptr : it->second.get();
    }

    std::vector<std::string> CapabilityRouter::capabilities() const
    {
        std::vector<std::string> out;
        out.reserve(handlers_.size());
        for (const auto &h : handlers_)
            out.push_back(h->capability());
        std::sort(out.begin(), out.end());
        return out;
    }

    std::vector<plug::Skill> CapabilityRouter::skill_descriptors() const
    {
        std::vector<plug::Skill> out;
        out.reserve(handlers_.size());
        for (const auto &h : handlers_)
        {
            plug::Skill s;
            s.name = h->capability();
            s.description = h->description();
            // The daemon's router accepts free text under the bound skill, but
            // for y-agent/1 envelopes the peer's body is always required.
            s.needs_text = true;
            // Tag the skill so external tooling can tell it's a capability
            // surface rather than a slash-command for a human. Free-form pair
            // map — the daemon doesn't inspect it.
            s.capabilities.emplace_back("y_agent_capability", "1");
            out.push_back(std::move(s));
        }
        return out;
    }

    // ---------------------------------------------------------------------------
    // Reply-envelope builders (shared between accept and reject paths so every
    // outbound is shaped consistently)
    // ---------------------------------------------------------------------------

    Envelope CapabilityRouter::build_reply(const Envelope &request,
                                           std::string_view reply_capability_suffix,
                                           std::string_view content_type,
                                           std::vector<std::uint8_t> payload,
                                           std::string_view reply_protocol)
    {
        Envelope r;
        r.protocol = std::string(reply_protocol);
        r.message_id = request.message_id + ".r"; // simple correlation id
        r.reply_to = request.message_id;
        r.capability = reply_capability_suffix.empty()
                           ? request.capability
                           : std::string(request.capability) + "." + std::string(reply_capability_suffix);
        r.content_type = std::string(content_type);
        r.payload = std::move(payload);
        return r;
    }

    std::vector<std::uint8_t>
    CapabilityRouter::encode_reply(const Envelope &reply, WireFormat fmt)
    {
        if (fmt == WireFormat::Cbor)
        {
            return encode_cbor(reply);
        }
        // JSON is the default for Unknown — we can't echo unknown back to the
        // peer, so we fall through to the more debuggable format.
        auto s = encode_json(reply);
        return bytes_of(s);
    }

    // ---------------------------------------------------------------------------
    // Reject builders
    // ---------------------------------------------------------------------------

    DispatchOutcome CapabilityRouter::reject_malformed(const CallContext &ctx,
                                                       WireFormat fmt,
                                                       std::string detail,
                                                       std::size_t req_bytes) const
    {
        // We have no envelope to quote, so synthesize a minimal one keyed on
        // an empty capability. Peers learn the reason via the JSON body.
        Envelope r;
        r.protocol = cfg_.reply_protocol;
        r.message_id = "receptacle.error";
        r.capability = "receptacle.error";
        r.content_type = std::string(kContentTypeJson);
        const auto body = build_json_object({
            {"error", "malformed_envelope"},
            {"detail", detail},
        });
        r.payload = bytes_of(body);

        DispatchOutcome out;
        out.status = DispatchStatus::MalformedEnvelope;
        out.detail = std::move(detail);
        out.reply = std::move(r);
        out.request_bytes = req_bytes;
        out.reply_format = fmt == WireFormat::Unknown ? WireFormat::Json : fmt;
        out.reply_wire = encode_reply(out.reply, out.reply_format);

        AuditRecord rec;
        rec.session_id = ctx.session_id;
        rec.peer_device_hash = ctx.peer_device_hash;
        rec.request_bytes = req_bytes;
        rec.reply_bytes = out.reply_wire.size();
        rec.status = DispatchStatus::MalformedEnvelope;
        rec.detail = out.detail;
        emit_audit(std::move(rec));
        return out;
    }

    DispatchOutcome CapabilityRouter::reject_unknown(const CallContext &ctx,
                                                     WireFormat fmt,
                                                     const Envelope &env,
                                                     std::size_t req_bytes) const
    {
        const auto body = build_json_object({
            {"error", "unknown_capability"},
            {"details", env.capability},
        });
        auto reply = build_reply(env, "error", kContentTypeJson, bytes_of(body),
                                 cfg_.reply_protocol);

        DispatchOutcome out;
        out.status = DispatchStatus::UnknownCapability;
        out.detail = "no handler registered for '" + env.capability + "'";
        out.reply = std::move(reply);
        out.request_bytes = req_bytes;
        out.reply_format = fmt;
        out.reply_wire = encode_reply(out.reply, out.reply_format);

        AuditRecord rec;
        rec.session_id = ctx.session_id;
        rec.peer_device_hash = ctx.peer_device_hash;
        rec.capability = env.capability;
        rec.message_id = env.message_id;
        rec.request_bytes = req_bytes;
        rec.reply_bytes = out.reply_wire.size();
        rec.status = DispatchStatus::UnknownCapability;
        rec.detail = out.detail;
        emit_audit(std::move(rec));
        return out;
    }

    DispatchOutcome CapabilityRouter::reject_expired(const CallContext &ctx,
                                                     WireFormat fmt,
                                                     const Envelope &env,
                                                     std::string detail,
                                                     std::size_t req_bytes) const
    {
        // Diagnostic: log the rejection AND surface the detail string in the
        // response body. Previously the detail was dropped on the floor — the
        // bridge saw only "expired" and the LLM speculated about symbol
        // formats. Detail tells us whether the Y-layer expires_at fired
        // (message_expired) or the envelope ttl_seconds fired
        // (envelope_ttl_exceeded), with the numeric clock values.
        std::cerr << "[receptacle] reject_expired: capability=" << env.capability
                  << " session=" << ctx.session_id.substr(0, 8) << "..."
                  << " message_id=" << env.message_id
                  << " detail=" << (detail.empty() ? std::string("<none>") : detail)
                  << "\n";
        const auto body = build_json_object({
            {"error", "expired"},
            {"detail", detail.empty() ? std::string("no detail provided") : detail},
        });
        auto reply = build_reply(env, "error", kContentTypeJson, bytes_of(body),
                                 cfg_.reply_protocol);

        DispatchOutcome out;
        out.status = DispatchStatus::Expired;
        out.reply = std::move(reply);
        out.request_bytes = req_bytes;
        out.reply_format = fmt;
        out.reply_wire = encode_reply(out.reply, out.reply_format);

        AuditRecord rec;
        rec.session_id = ctx.session_id;
        rec.peer_device_hash = ctx.peer_device_hash;
        rec.capability = env.capability;
        rec.message_id = env.message_id;
        rec.request_bytes = req_bytes;
        rec.reply_bytes = out.reply_wire.size();
        rec.status = DispatchStatus::Expired;
        emit_audit(std::move(rec));
        return out;
    }

    DispatchOutcome CapabilityRouter::reject_policy(const CallContext &ctx,
                                                    WireFormat fmt,
                                                    const Envelope &env,
                                                    std::string detail,
                                                    std::size_t req_bytes) const
    {
        const auto body = build_json_object({
            {"error", "policy_denied"},
            {"detail", detail},
        });
        auto reply = build_reply(env, "error", kContentTypeJson, bytes_of(body),
                                 cfg_.reply_protocol);

        DispatchOutcome out;
        out.status = DispatchStatus::PolicyDenied;
        out.detail = std::move(detail);
        out.reply = std::move(reply);
        out.request_bytes = req_bytes;
        out.reply_format = fmt;
        out.reply_wire = encode_reply(out.reply, out.reply_format);

        AuditRecord rec;
        rec.session_id = ctx.session_id;
        rec.peer_device_hash = ctx.peer_device_hash;
        rec.capability = env.capability;
        rec.message_id = env.message_id;
        rec.request_bytes = req_bytes;
        rec.reply_bytes = out.reply_wire.size();
        rec.status = DispatchStatus::PolicyDenied;
        rec.detail = out.detail;
        emit_audit(std::move(rec));
        return out;
    }

    DispatchOutcome CapabilityRouter::reply_pending_approval(
        const CallContext &ctx,
        WireFormat fmt,
        const Envelope &env,
        const std::string &confirm_token,
        std::size_t req_bytes) const
    {
        const auto body = build_json_object({
            {"status", "pending_approval"},
            {"confirm_token", confirm_token},
            {"instructions", "resubmit the same envelope with reply_to set to "
                             "this confirm_token to execute the request"},
        });
        auto reply = build_reply(env, "approval", kContentTypeJson, bytes_of(body),
                                 cfg_.reply_protocol);

        DispatchOutcome out;
        out.status = DispatchStatus::PendingApproval;
        // Audit detail intentionally omits the confirm_token — see policy.cpp
        // commentary. The token is in the reply body to the peer; the local
        // audit log records only the fact that approval is pending. The
        // message_id on the AuditRecord is sufficient for correlation.
        out.detail = "approval_pending";
        out.reply = std::move(reply);
        out.request_bytes = req_bytes;
        out.reply_format = fmt;
        out.reply_wire = encode_reply(out.reply, out.reply_format);

        AuditRecord rec;
        rec.session_id = ctx.session_id;
        rec.peer_device_hash = ctx.peer_device_hash;
        rec.capability = env.capability;
        rec.message_id = env.message_id;
        rec.request_bytes = req_bytes;
        rec.reply_bytes = out.reply_wire.size();
        rec.status = DispatchStatus::PendingApproval;
        rec.detail = out.detail;
        emit_audit(std::move(rec));
        return out;
    }

    DispatchOutcome CapabilityRouter::handler_outcome(const CallContext &ctx,
                                                      WireFormat fmt,
                                                      const Envelope &env,
                                                      CapabilityResult result,
                                                      std::size_t req_bytes) const
    {
        Envelope reply;
        reply.protocol = cfg_.reply_protocol;
        reply.message_id = env.message_id + ".r";
        reply.reply_to = env.message_id;
        reply.capability = result.is_error
                               ? std::string(env.capability) + ".error"
                               : env.capability;
        reply.content_type = result.content_type.empty()
                                 ? std::string(kContentTypeJson)
                                 : result.content_type;
        reply.payload = std::move(result.payload);

        DispatchOutcome out;
        out.status = result.is_error ? DispatchStatus::HandlerError
                                     : DispatchStatus::Ok;
        out.reply = std::move(reply);
        out.request_bytes = req_bytes;
        out.reply_format = fmt;
        out.reply_wire = encode_reply(out.reply, out.reply_format);

        AuditRecord rec;
        rec.session_id = ctx.session_id;
        rec.peer_device_hash = ctx.peer_device_hash;
        rec.capability = env.capability;
        rec.message_id = env.message_id;
        rec.request_bytes = req_bytes;
        rec.reply_bytes = out.reply_wire.size();
        rec.status = out.status;
        emit_audit(std::move(rec));
        return out;
    }

    void CapabilityRouter::emit_audit(AuditRecord rec) const
    {
        AuditSink sink;
        {
            std::lock_guard<std::mutex> lk(audit_mu_);
            sink = cfg_.audit;
        }
        if (sink)
            sink(rec);
    }

    void CapabilityRouter::set_audit(AuditSink sink)
    {
        std::lock_guard<std::mutex> lk(audit_mu_);
        cfg_.audit = std::move(sink);
    }

    // ---------------------------------------------------------------------------
    // Top-level dispatch
    // ---------------------------------------------------------------------------

    DispatchOutcome CapabilityRouter::dispatch(const std::uint8_t *wire_bytes,
                                               std::size_t wire_len,
                                               const CallContext &ctx)
    {
        const WireFormat fmt = detect_wire_format(wire_bytes, wire_len);

        // Defence-in-depth: refuse to even decode envelopes above our cap. The
        // daemon enforces 10 MiB upstream; this is the router's own ceiling.
        if (wire_len > max_request_bytes_)
        {
            return reject_malformed(ctx, fmt == WireFormat::Unknown ? WireFormat::Json : fmt,
                                    "envelope too large", wire_len);
        }

        if (fmt == WireFormat::Unknown)
        {
            return reject_malformed(ctx, WireFormat::Json,
                                    "envelope wire format not recognized "
                                    "(expected JSON object or CBOR map)",
                                    wire_len);
        }

        auto env_opt = decode(wire_bytes, wire_len);
        if (!env_opt)
        {
            return reject_malformed(ctx, fmt,
                                    "envelope decode failed (bad protocol, "
                                    "missing capability, or malformed body)",
                                    wire_len);
        }
        Envelope env = std::move(*env_opt);

        // Cancellation cuts in front of everything else — there's no point
        // running policy or a handler for a Deliver the daemon already
        // abandoned.
        if (ctx.cancel && ctx.cancel->load())
        {
            DispatchOutcome out;
            out.status = DispatchStatus::Cancelled;
            out.detail = "request cancelled before dispatch";
            out.reply = build_reply(env, "error", kContentTypeJson,
                                    bytes_of(build_json_object({
                                        {"error", "cancelled"},
                                    })),
                                    cfg_.reply_protocol);
            out.request_bytes = wire_len;
            out.reply_format = fmt;
            out.reply_wire = encode_reply(out.reply, out.reply_format);
            AuditRecord rec;
            rec.session_id = ctx.session_id;
            rec.peer_device_hash = ctx.peer_device_hash;
            rec.capability = env.capability;
            rec.message_id = env.message_id;
            rec.request_bytes = wire_len;
            rec.reply_bytes = out.reply_wire.size();
            rec.status = DispatchStatus::Cancelled;
            emit_audit(std::move(rec));
            return out;
        }

        auto *handler = find(env.capability);
        if (!handler)
        {
            return reject_unknown(ctx, fmt, env, wire_len);
        }

        // TTL check. We use the dispatch-time clock; if the policy engine is
        // wired we delegate, otherwise inline a simple check so the router can
        // be exercised without a PolicyEngine.
        {
            std::string detail;
            PolicyVerdict v;
            if (cfg_.policy_engine)
            {
                v = cfg_.policy_engine->check_ttl(env, ctx.received_at_ms,
                                                  ctx.expires_at_ms, now_ms(),
                                                  &detail);
            }
            else if (ctx.expires_at_ms > 0 && now_ms() > ctx.expires_at_ms)
            {
                v = PolicyVerdict::DenyExpired;
                detail = "message_expired";
            }
            else
            {
                v = PolicyVerdict::Allow;
            }
            if (v == PolicyVerdict::DenyExpired)
            {
                return reject_expired(ctx, fmt, env, std::move(detail), wire_len);
            }
        }

        // Tool allowlist intersection. Always apply the host global ceiling;
        // handlers that "own" policy (mcp.call) still cannot widen past it.
        // Per-handler ceilings are skipped for owns_policy handlers (they use
        // per-server allowlists inside tool_permitted instead).
        {
            const auto effective = PolicyEngine::intersect_tools(
                handler->owns_policy() ? std::vector<std::string>{}
                                       : handler->allowed_tools_ceiling(),
                env.policy.allowed_tools,
                cfg_.global_tool_ceiling);
            if (effective.enforced && effective.empty_after_narrow)
            {
                return reject_policy(ctx, fmt, env,
                                     "envelope.policy.allowed_tools was narrowed to {} by host "
                                     "allowlist intersection — no permitted tools remain",
                                     wire_len);
            }
            // Apply the effective set so handlers see the host-narrowed list
            // (previously intersect was computed and then discarded).
            if (effective.enforced)
            {
                env.policy.present = true;
                env.policy.allowed_tools = effective.allowed;
            }
        }

        // Before anything re-dumps the payload (the approval fingerprint, the
        // handlers): see kMaxPayloadJsonDepth.
        if (json_nesting_exceeds(env.payload.data(), env.payload.size()))
        {
            return reject_policy(ctx, fmt, env,
                                 "payload JSON nests deeper than " +
                                     std::to_string(kMaxPayloadJsonDepth) + " levels",
                                 wire_len);
        }

        // Approval gate. The PolicyEngine handles both first-pass (mint token,
        // tell peer "pending_approval") and second-pass (consume token, allow).
        if (cfg_.policy_engine)
        {
            std::string confirm_token;
            std::string detail;
            const auto v = cfg_.policy_engine->check_approval(
                env, env.capability, ctx.session_id, confirm_token, &detail);
            switch (v)
            {
            case PolicyVerdict::Allow:
                break;
            case PolicyVerdict::DenyApprovalNeeded:
                return reply_pending_approval(ctx, fmt, env, confirm_token,
                                              wire_len);
            case PolicyVerdict::DenyMalformedApproval:
            case PolicyVerdict::DenyApprovalRefused:
                return reject_policy(ctx, fmt, env, detail, wire_len);
            default:
                return reject_policy(ctx, fmt, env,
                                     "policy engine returned unexpected verdict",
                                     wire_len);
            }
        }
        else if (env.policy.requires_user_approval)
        {
            // No engine wired but envelope asked for approval → refuse rather
            // than silently downgrade. Safer default.
            return reject_policy(ctx, fmt, env,
                                 "envelope requires_user_approval=true but receptacle has no "
                                 "approval engine configured",
                                 wire_len);
        }

        auto result = handler->handle(env, ctx);

        // Handlers ARE allowed to set is_error=true to surface a structured
        // capability-specific error; we still emit a normal ReplyText with a
        // ".error" capability suffix so peers can branch on the label.
        return handler_outcome(ctx, fmt, env, std::move(result), wire_len);
    }
} // namespace y_agent_receptacle
