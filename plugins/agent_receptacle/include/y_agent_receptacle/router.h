// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// CapabilityRouter — the plugin's dispatch core.
//
// Lifecycle inside the receptacle (PluginClient hooks into this):
//
//   Deliver(text=<envelope-bytes>)
//        │
//        ▼
//   CapabilityRouter::dispatch(text, ctx)
//        │ 1. decode envelope (JSON or CBOR autodetect)
//        │ 2. policy: ttl check, allowlist intersection,
//        │    optional approval round-trip (PolicyEngine)
//        │ 3. lookup handler by env.capability
//        │ 4. handler->handle(env, ctx)
//        ▼
//   build_reply_envelope(...)
//        │
//        ▼
//   ReplyText(text=<reply-envelope-bytes>)
//
// The router is thread-safe for reads (find / dispatch). Registration is
// expected to happen at startup (before PluginClient::start()) so we don't
// pay synchronization cost on the hot dispatch path.
//
// Audit logging: every dispatch produces one structured AuditRecord (handed
// to the configured AuditSink) regardless of outcome — accepted, rejected,
// or expired. The sink wires through to plugin Event frames so the daemon
// records audit lines in its per-session event log.
#pragma once

#include "agent/plugin_proto.h"
#include "y_agent_receptacle/capability_handler.h"
#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/policy.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace y_agent_receptacle
{
    // Reason the router rejected a Deliver before reaching a handler. Carried
    // in DispatchOutcome and in AuditRecord so callers can branch on the cause
    // without parsing a free-text message.
    enum class DispatchStatus : std::uint8_t
    {
        Ok = 0,
        MalformedEnvelope = 1,
        UnknownCapability = 2,
        Expired = 3,
        PolicyDenied = 4,
        PendingApproval = 5,
        HandlerError = 6,
        Cancelled = 7,
    };

    const char *status_label(DispatchStatus s);

    struct AuditRecord
    {
        std::string session_id;
        std::string peer_device_hash;
        std::string capability;        // "" if envelope failed to decode
        std::string message_id;        // envelope's own message_id
        std::string daemon_message_id; // the Deliver.message_id
        std::size_t request_bytes = 0;
        std::size_t reply_bytes = 0;
        DispatchStatus status = DispatchStatus::Ok;
        std::string detail; // free-text expansion of status
    };

    // AuditSink fires once per dispatch — including rejections. The default
    // sink (used when none is wired) is a no-op so the router can be exercised
    // in unit tests without an external pipeline.
    using AuditSink = std::function<void(const AuditRecord &)>;

    // Outcome of dispatch(). The reply envelope is always populated EXCEPT for
    // fire-and-forget acknowledgement flows that the caller wants to suppress
    // (currently unused). On any error/rejection path the reply still contains
    // a structured y-agent/1 error envelope so the peer's request correlates.
    struct DispatchOutcome
    {
        DispatchStatus status = DispatchStatus::Ok;
        Envelope reply;
        std::string detail;
        std::size_t request_bytes = 0;
        // Reply already encoded once for the wire; cached here so the caller
        // doesn't have to choose a format (we always reply in the same wire
        // format the request used; see CapabilityRouter::request_format()).
        std::vector<std::uint8_t> reply_wire;
        WireFormat reply_format = WireFormat::Json;
    };

    class CapabilityRouter
    {
    public:
        struct Config
        {
            // Receptacle-wide ceiling, applied when no per-capability override
            // is set on the handler. Empty here means "no allowlist enforced
            // by the router" — handlers are still free to enforce their own.
            std::vector<std::string> global_tool_ceiling;

            // PolicyEngine to consult for approval gating. May be null in
            // tests; the router treats requires_user_approval as "deny" if no
            // engine is wired.
            std::shared_ptr<PolicyEngine> policy_engine;

            // Audit sink. May be empty.
            AuditSink audit;

            // What the receptacle calls itself when emitting reply envelopes.
            // Mostly for the reply's `protocol` field — left at the default
            // "y-agent/1" unless we deliberately bump the protocol version.
            std::string reply_protocol = std::string(kProtocol);
        };

        CapabilityRouter();
        explicit CapabilityRouter(Config cfg);

        // Adds a handler. Returns false if a handler is already registered for
        // the same capability(). Not thread-safe — call at startup only.
        bool register_handler(std::shared_ptr<CapabilityHandler> handler);

        // Lookup. nullptr if unregistered.
        CapabilityHandler *find(std::string_view capability) const;

        // Snapshot of registered capability labels. Sorted by label.
        std::vector<std::string> capabilities() const;

        // The plugin-protocol skill descriptors corresponding to the registered
        // handlers. The receptacle's PluginClient ships these in Register so
        // the daemon's router can map `/<cap>` to this plugin.
        std::vector<agent::plugin::Skill> skill_descriptors() const;

        // The router's payload-size cap (defence-in-depth above the daemon's
        // 10 MiB Deliver cap — we refuse to dispatch enormous envelopes through
        // handlers that probably can't cope). Bytes; default 8 MiB.
        void set_max_request_bytes(std::size_t n) { max_request_bytes_ = n; }
        std::size_t max_request_bytes() const { return max_request_bytes_; }

        // The Config the router was constructed with. Tests and audit logs
        // read it to know which sink was wired.
        const Config &config() const { return cfg_; }

        // Wire the audit sink AFTER construction. Useful when the sink needs
        // to reach an object that doesn't exist yet at router-build time
        // (PluginClient holds the live connection — we build the router first
        // so handlers can register, then PluginClient, then call this).
        // Thread-safety: takes audit_mu_ so it's safe to call once the router
        // is already dispatching (a dispatch in flight will either see the
        // old sink or the new one — never a half-installed function).
        void set_audit(AuditSink sink);

        // Top-level dispatch. `wire_bytes` is the raw Deliver body — the router
        // autodetects JSON vs CBOR. `ctx` carries everything from Deliver that
        // isn't in the envelope itself. The returned outcome always has
        // reply_wire populated.
        DispatchOutcome dispatch(const std::uint8_t *wire_bytes,
                                 std::size_t wire_len,
                                 const CallContext &ctx);

        DispatchOutcome dispatch(std::string_view wire, const CallContext &ctx)
        {
            return dispatch(reinterpret_cast<const std::uint8_t *>(wire.data()),
                            wire.size(), ctx);
        }

        // Helper: build a reply envelope that quotes the request's message_id
        // in `reply_to` and uses the same wire format. Exposed for tests; the
        // dispatch path uses it internally.
        static Envelope build_reply(const Envelope &request,
                                    std::string_view reply_capability_suffix,
                                    std::string_view content_type,
                                    std::vector<std::uint8_t> payload,
                                    std::string_view reply_protocol = kProtocol);

        // Helper: encode a reply envelope in the requested format (CBOR when
        // asked for, JSON otherwise — including for WireFormat::Unknown, which
        // we cannot echo back). No size clamp is applied here; max_request_bytes
        // gates the REQUEST, and handlers cap their own result bodies. Used by
        // handlers that need to ship a reply on a side channel; the dispatch
        // path uses it directly.
        static std::vector<std::uint8_t>
        encode_reply(const Envelope &reply, WireFormat fmt);

    private:
        Config cfg_;
        std::vector<std::shared_ptr<CapabilityHandler>> handlers_;
        std::unordered_map<std::string,
                           std::shared_ptr<CapabilityHandler>>
            by_capability_;
        std::size_t max_request_bytes_ =
            8u * 1024u * 1024u;
        // Guards audit emission so concurrent dispatches don't interleave
        // log lines into the daemon-side event sink.
        mutable std::mutex audit_mu_;

        // Internal helpers for the dispatch path. Each returns DispatchOutcome
        // with reply already built so the caller path stays linear.
        DispatchOutcome reject_malformed(const CallContext &ctx,
                                         WireFormat fmt,
                                         std::string detail,
                                         std::size_t req_bytes) const;
        DispatchOutcome reject_unknown(const CallContext &ctx,
                                       WireFormat fmt,
                                       const Envelope &env,
                                       std::size_t req_bytes) const;
        DispatchOutcome reject_expired(const CallContext &ctx,
                                       WireFormat fmt,
                                       const Envelope &env,
                                       std::string detail,
                                       std::size_t req_bytes) const;
        DispatchOutcome reject_policy(const CallContext &ctx,
                                      WireFormat fmt,
                                      const Envelope &env,
                                      std::string detail,
                                      std::size_t req_bytes) const;
        DispatchOutcome reply_pending_approval(const CallContext &ctx,
                                               WireFormat fmt,
                                               const Envelope &env,
                                               const std::string &confirm_token,
                                               std::size_t req_bytes) const;
        DispatchOutcome handler_outcome(const CallContext &ctx,
                                        WireFormat fmt,
                                        const Envelope &env,
                                        CapabilityResult result,
                                        std::size_t req_bytes) const;

        void emit_audit(AuditRecord rec) const;
    };
} // namespace y_agent_receptacle
