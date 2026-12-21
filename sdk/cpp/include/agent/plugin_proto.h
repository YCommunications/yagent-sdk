// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Plugin IPC framing + message vocabulary for yagentd ↔ external plugins.
//
// This is the wire contract for the Y Agent plugin protocol (v1). It is the
// source of truth for any future SDK (Rust/Python/Go) wishing to speak the
// protocol — treat the field names and tag values as STABLE.
//
// Wire format (identical to agent::ipc):
//     [u32 BE: payload_length] [payload: CBOR map]
//
// Every plugin frame is a CBOR map with these top-level keys:
//     "v"  : u8   plugin protocol version (must be kProtocolVersion)
//     "k"  : u8   Kind tag (see PluginKind below)
//     "id" : u64  correlation id; echoed in direct responses. Unsolicited
//                 frames such as Deliver use their payload ids for matching.
//     "p"  : map  kind-specific payload (omitted only for payload-less kinds:
//                 Heartbeat, UnregisterAck, HeartbeatAck).
//
// The CBOR codec is the same minimal subset used by agent::ipc (unsigned
// ints, byte strings, text strings, arrays, maps, bool, null). See
// plugin_proto.cpp for the exact reader/writer.
//
// Size discipline (PLUGIN_PROTOCOL.md §2 mandates 10 MiB per frame):
//   * `kMaxFrameBytes` is the hard ceiling on the encoded CBOR frame, set
//     to exactly the spec value of 10 485 760 bytes (10 MiB). The framing
//     reader rejects anything larger BEFORE allocating an output buffer
//     (kMaxMediaFrameBytes, 16 MiB, on a connection that negotiated media/1);
//     decode() itself refuses only what is over kMaxMediaFrameBytes.
//   * `kMaxMessageBytes` is the soft ceiling for the `text` field inside
//     `Deliver` / `ReplyText`. It's slightly under kMaxFrameBytes to leave
//     room for the CBOR envelope around it (key names + type bytes), so a
//     10-MiB-minus-envelope text never causes an oversize-frame rejection
//     downstream. Higher layers (PluginConnection, SessionManager) refuse
//     `text.size() > kMaxMessageBytes` with ErrorCode::PayloadTooLarge.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace agent::plugin
{
    // ---------------------------------------------------------------------------
    // Constants
    // ---------------------------------------------------------------------------

    inline constexpr std::uint8_t kProtocolVersion = 1;

    // The SDK release these sources belong to: what the SDK's plugins report
    // for --version and send as Register.sdk_version. Keep in step with the
    // package's VERSION file.
    inline constexpr const char *kSdkVersion = "1.0.10";

    // Hard ceiling enforced by the framing reader (unless media/1 raised the
    // connection's to kMaxMediaFrameBytes, which is decode()'s own limit).
    // Matches the 10 MiB-per-frame value in PLUGIN_PROTOCOL.md §2 exactly.
    // Frames larger than this are rejected BEFORE the body is allocated.
    inline constexpr std::size_t kMaxFrameBytes = 10u * 1024u * 1024u;

    // Soft ceiling for `Deliver.text` / `ReplyText.text`. Slightly below
    // kMaxFrameBytes so a max-sized text plus its CBOR envelope (key names,
    // type bytes — a few hundred bytes worst-case) still fits. Higher layers
    // reject bodies above this with ErrorCode::PayloadTooLarge.
    inline constexpr std::size_t kMaxMessageBytes = kMaxFrameBytes - 4u * 1024u;

    // Ceiling on the array elements plus map pairs one frame's payload may
    // declare, all collections together. The frame size alone does not bound
    // memory: an element of one byte on the wire can decode into a 128-byte
    // struct. decode() refuses a frame over this; no real frame comes near it.
    inline constexpr std::size_t kMaxFrameItems = 64u * 1024u;

    // ---------------------------------------------------------------------------
    // stream/1 — an opt-in profile of v1 (PLUGIN_PROTOCOL.md §12)
    // ---------------------------------------------------------------------------
    //
    // A plugin opts in by listing kFeatureStream1 in Register.capabilities.features
    // and the daemon confirms by listing it in RegisterAck.server_capabilities.
    // features. No new kinds: stream connections only see additional payload keys
    // (marked "stream/1" below), and every one of them is omitted from the wire
    // when unset, so a connection without the opt-in encodes byte-identically to
    // the frames v1 has always produced.
    inline constexpr const char *kFeatureStream1 = "stream/1";

    // Plugin ids of stream agents. The daemon mints them through the CLI's
    // PluginProvision request as "agent.<name>"; v1 ids never carry the prefix.
    inline constexpr const char *kStreamPluginIdPrefix = "agent.";

    // Upper bounds on stream/1 attachments, enforced by the daemon on SendText.
    inline constexpr std::size_t kMaxAttachmentsPerMessage = 8;
    inline constexpr std::size_t kMaxAttachmentBytes = 4u * 1024u * 1024u; // base64 text

    // media/1 — files and images on a stream/1 connection (PLUGIN_PROTOCOL.md
    // §12.7). Opted into like stream/1: listed in Register.capabilities.features
    // and confirmed in RegisterAck.server_capabilities.features. On such a
    // connection one attachment of a type the apps show natively (anything but
    // application/vnd.y.*) may carry up to kMaxMediaBytes, the apps' own
    // attachment cap, and frames may grow to kMaxMediaFrameBytes in both
    // directions so that file fits as base64. Every other connection keeps the
    // 10 MiB kMaxFrameBytes.
    inline constexpr const char *kFeatureMedia1 = "media/1";
    inline constexpr std::size_t kMaxMediaBytes = 10u * 1024u * 1024u;      // decoded bytes
    inline constexpr std::size_t kMaxMediaFrameBytes = 16u * 1024u * 1024u; // whole frame

    // delivery/1 — delivery notices (PLUGIN_PROTOCOL.md §13). Opted into like
    // media/1 (listed in Register.capabilities.features, confirmed in
    // RegisterAck.server_capabilities.features) but open to every plugin, v1 or
    // stream. On such a connection the daemon sends a DeliveryNotice when the
    // peer's device confirms (`D;`) a message one of the plugin's SendTexts put
    // on the wire. A plugin that did not opt in never sees the kind.
    inline constexpr const char *kFeatureDelivery1 = "delivery/1";

    // ---------------------------------------------------------------------------
    // Kind tags
    // ---------------------------------------------------------------------------
    //
    // Reserved-for-future ranges (NOT emitted by v1):
    //   0x11 / 0x12 / 0x13 → future ReplyStreamBegin / Chunk / End
    //   0x00            → reserved (must never appear on the wire)
    // Plugins on v1 MUST ignore any kind they do not recognise; the daemon will
    // not emit a kind a v1 plugin cannot handle. decode() returns such a frame
    // with its numeric kind and an empty payload, so a `default:` branch in
    // the receiver's switch is where it is ignored.
    enum class Kind : std::uint8_t
    {
        // ---- plugin → daemon ----
        Register = 0x01,
        Unregister = 0x02,
        Heartbeat = 0x03,
        ReplyText = 0x10,
        Event = 0x20,
        SkillUpdate = 0x21,
        // SendText (plugin-initiated outbound on a paired session). Unlike
        // ReplyText, this does NOT correlate with an inbound Deliver — the
        // plugin generates a fresh message_id and the daemon ships the text
        // to the peer if the plugin holds ANY binding (primary or
        // scoped) on the named session. Used by the Analyst (LLM bridge) to
        // issue y-agent/1 capability envelopes to the paired Vault without
        // waiting on a Deliver from it first.
        SendText = 0x22,
        // SendTextAck (daemon → plugin). Confirms upload (or reports failure)
        // for a SendText. Distinct from ReplyAck because SendText carries no
        // grant, so the failure cases differ (not_bound, send_failed) and the
        // ack fans out to a separate pending map on the plugin side.
        SendTextAck = 0x85,

        // ---- daemon → plugin ----
        RegisterAck = 0x81,
        UnregisterAck = 0x82,
        HeartbeatAck = 0x83,
        ReplyAck = 0x84,
        Deliver = 0x90,
        DeliverCancel = 0x91,
        BindNotice = 0x92,
        UnbindNotice = 0x93,
        // DeliveryNotice (delivery/1 only): the peer confirmed a SendText.
        DeliveryNotice = 0x94,
        Error = 0xFE,
    };

    // ---------------------------------------------------------------------------
    // Shared sub-structures
    // ---------------------------------------------------------------------------

    // Plugin-declared capabilities (Register.capabilities). All fields are
    // optional — 0 / empty means "unspecified" and the daemon falls back to
    // kMaxMessageBytes.
    struct PluginCapabilities
    {
        std::uint32_t max_inbound_bytes = 0; // 0 = use daemon default
        std::uint32_t max_in_flight = 0;     // 0 = daemon default
        std::vector<std::string> languages;  // IETF BCP 47 tags
        // Protocol features the plugin opts into, e.g. kFeatureStream1. Omitted
        // from the wire when empty.
        std::vector<std::string> features;
    };

    // Daemon-declared capabilities (RegisterAck.server_capabilities).
    struct ServerCapabilities
    {
        std::uint32_t max_message_bytes = 0; // 0 = daemon's compiled-in default
        // Features the daemon accepted for THIS connection. A plugin that asked
        // for kFeatureStream1 must find it here before sending stream data; an
        // older daemon simply omits the key. Omitted from the wire when empty.
        std::vector<std::string> features;
    };

    // stream/1: one attachment on an inbound Deliver or an outbound SendText.
    // `data` is base64 (no data: prefix). On the mobile body it becomes one
    // entry of the `attachments` key, which apps that predate it ignore.
    struct Attachment
    {
        std::string mime; // e.g. "application/vnd.y.ask+json", "image/png"
        std::string data; // base64 of the raw bytes
        std::string name; // optional file name; "" = none
    };

    // stream/1: one session the daemon accepted from Register.bind_sessions.
    struct StreamSessionInfo
    {
        std::string session_id;
        std::string peer_device_hash;
        // Delivery stream identity. A new epoch means the daemon lost the
        // previous stream's state (e.g. it restarted); `seq` restarts with it.
        std::uint64_t stream_epoch = 0;
        // Resume cursor: the `seq` the next new Deliver on this stream carries.
        std::uint64_t next_seq = 0;
        // True when this agent is the session's selected plain-text target.
        bool selected = false;
    };

    // stream/1: one requested session the daemon refused, and why
    // ("session_unknown" | "not_paired" | "expired" | "duplicate").
    struct StreamSessionRejection
    {
        std::string session_id;
        std::string reason;
    };

    // Skill descriptor. `capabilities` is a free-form key→string map; the daemon
    // does not inspect it. Stored as a vector<pair> so encode order is stable.
    struct Skill
    {
        std::string name;
        std::string description;
        std::string pattern;
        std::string args_help;
        bool needs_text = false;
        bool needs_session_history = false;
        std::vector<std::pair<std::string, std::string>> capabilities;
    };

    // Per-session info echoed back in RegisterAck.bound_sessions when the daemon
    // re-binds sessions to a reconnecting plugin.
    struct SessionInfo
    {
        std::string session_id;       // 32-hex
        std::string peer_device_hash; // 64-hex
        std::string bound_skill;      // "" if primary (any-message) binding
    };

    // ---------------------------------------------------------------------------
    // Per-kind payload structs
    // ---------------------------------------------------------------------------

    // Kind::Register  (plugin → daemon)
    struct RegisterRequest
    {
        std::string plugin_id;
        std::string plugin_token; // 32-byte secret in base64
        std::uint8_t protocol_v = kProtocolVersion;
        std::string sdk_name;
        std::string sdk_version;
        PluginCapabilities capabilities;
        std::vector<Skill> skills;
        // v1: optional re-bind list (decoded, unused). stream/1: the sessions
        // the agent asks to be granted — required and non-empty.
        std::vector<std::string> bind_sessions;
    };

    // Kind::Unregister (plugin → daemon)
    struct UnregisterRequest
    {
        std::string reason; // "shutting_down" | "config_changed" | "internal_error"
    };

    // Kind::Heartbeat (plugin → daemon) — empty payload.
    struct HeartbeatRequest
    {
    };

    // Kind::ReplyText (plugin → daemon)
    //
    // acknowledged semantics (PLUGIN_PROTOCOL.md §5):
    //   * false (default): daemon ships `text` to the peer over the encrypted
    //                      relay and releases the in-flight slot on accept.
    //   * true:            daemon does NOT ship anything; it only releases the
    //                      in-flight slot. `text` is ignored — set it to "".
    //                      Used by plugins that handled the inbound out-of-band
    //                      (e.g. the Analyst matching a Vault response
    //                      by envelope reply_to and having nothing to forward
    //                      to the peer).
    struct ReplyTextRequest
    {
        std::string message_id; // echoes Deliver.message_id
        std::string session_id; // echoes Deliver.session_id
        std::string text;       // ≤ kMaxMessageBytes; ignored if acknowledged=true
        std::uint64_t expires_at = 0;
        bool acknowledged = false;
        // Optional inline image attachment (additive, v1-compatible — the CBOR
        // decoder skips these keys on plugins/daemons that predate them). When
        // `image_b64` is non-empty the daemon folds it into the encrypted message
        // body alongside `text` (messaging.cpp), and both mobile clients render it
        // inline (see SecureMessenger's "image_b64"/"image_type" legacy path).
        // `image_type` is a short token like "png"; empty defaults to png.
        std::string image_b64;  // base64 PNG (no data: prefix); "" = none
        std::string image_type; // e.g. "png"
    };

    // Kind::Event (plugin → daemon) — structured log line / metric.
    struct PluginEvent
    {
        std::uint8_t level = 0; // 0 info, 1 warn, 2 error
        std::string message;
        std::vector<std::pair<std::string, std::string>> fields;
    };

    // Kind::SkillUpdate (plugin → daemon) — replaces the previously-published skill list.
    struct SkillUpdateRequest
    {
        std::vector<Skill> skills;
    };

    // Kind::RegisterAck (daemon → plugin)
    struct RegisterAck
    {
        std::string plugin_id;
        std::string agent_version;
        ServerCapabilities server_capabilities;
        std::vector<SessionInfo> bound_sessions;
        // stream/1 only (omitted when empty): the granted sessions, each with
        // its delivery epoch and resume cursor, and the refused ones.
        std::vector<StreamSessionInfo> stream_sessions;
        std::vector<StreamSessionRejection> stream_rejected;
    };

    // Kind::UnregisterAck (daemon → plugin) — empty payload.
    struct UnregisterAck
    {
    };

    // Kind::HeartbeatAck (daemon → plugin) — empty payload.
    struct HeartbeatAck
    {
    };

    // Kind::ReplyAck (daemon → plugin)
    struct ReplyAck
    {
        std::string message_id; // echoes ReplyText.message_id
        std::string session_id; // echoes ReplyText.session_id
    };

    // Kind::SendText (plugin → daemon) — plugin-initiated outbound text on a
    // paired session. The plugin generates `message_id` (any uniqueness scheme
    // works; suggested: a fresh ULID or message_id from the y-agent envelope
    // being shipped). Authorisation: the daemon enforces that the plugin holds
    // a binding on `session_id` (any binding — primary or scoped — counts).
    struct SendTextRequest
    {
        std::string message_id;       // plugin-generated; echoed in SendTextAck
        std::string session_id;       // target session (must be paired + bound)
        std::string text;             // body; ≤ kMaxMessageBytes
        std::uint64_t expires_at = 0; // 0 = use daemon default TTL
        // When true, the daemon uploads the message normally (peer's app will
        // poll and receive it) but does NOT fire a push notification for it.
        // Used when this SendText is the *second* delivery of an event the user
        // has already been pushed about — e.g. the Analyst forwarding
        // a rendered alert to the user session AFTER the Vault's own SendText
        // already triggered the transport-core push. CBOR-optional: absent on
        // the wire is read as `false` for back-compat with pre-flag plugins.
        bool suppress_push = false;
        // Optional inline image attachment — same semantics + wire encoding as
        // ReplyTextRequest.image_b64. Used by the Analyst to push
        // a rendered alert chart to the user session. Additive
        // and v1-compatible (unknown keys are skipped by the decoder).
        std::string image_b64;  // base64 PNG (no data: prefix); "" = none
        std::string image_type; // e.g. "png"
        // stream/1 only (omitted when empty). `message_id` doubles as an
        // idempotent operation id per (plugin, session): a retry with the same
        // content returns the first send's wire_id/rev, a conflicting reuse is
        // refused. `replace` names an earlier send's message_id by the same
        // plugin in the same session; the daemon re-sends under that send's
        // mobile id with a higher `rev`, which the apps render as an edit.
        std::string replace;
        std::vector<Attachment> attachments;
        // stream/1 only (omitted when false). Upload again, unchanged, what
        // the earlier send with this `message_id` put on the wire: the same
        // mobile id, timestamp, rev and signature, so a device that has it
        // already drops the copy. For a send the peer has not confirmed
        // (delivery/1). No push goes with it. The content must match that
        // send's, as for a retry; "resend_unavailable" when the daemon no
        // longer holds the message (a restart, or it is older than 15 min).
        bool resend = false;
        // Omitted when false: the ack waits for the upload, and
        // "send_failed" leaves it to the plugin to send again. True hands the
        // message to the daemon as a ReplyText does: it acks `delivered` at
        // once and keeps trying while no relay node can be reached. A
        // stream/1 send is always retried, and acked once a node has it.
        bool retry = false;
    };

    // Kind::SendTextAck (daemon → plugin) — upload outcome for a SendText.
    // `delivered` is how the upload ended (true: a relay node accepted
    // the message). `error` is "" on success; otherwise a short tag the
    // plugin can branch on:
    //   "not_bound"     — plugin has no binding on session_id
    //   "not_paired"    — session_id is not in the Paired phase
    //   "send_failed"   — no relay node accepted it
    //   "session_unknown" — session_id does not exist
    // The ack is emitted exactly once per SendText, regardless of outcome.
    //
    // stream/1 adds tags: "not_granted" (session not in the agent's grant set),
    // "message_id_conflict", "replace_unknown", "attachment_too_large".
    struct SendTextAck
    {
        std::string message_id;
        std::string session_id;
        bool delivered = false;
        std::string error; // "" on success; tag otherwise
        // stream/1 only (omitted when wire_id is empty): the mobile message id
        // the text went out under, and its revision (0 = original).
        std::string wire_id;
        std::uint64_t rev = 0;
    };

    // Kind::Deliver (daemon → plugin)
    struct DeliverEvent
    {
        std::string message_id;       // uuid v4 of the inbound mobile message
        std::string session_id;       // 32-hex
        std::string peer_device_hash; // 64-hex
        std::string text;             // full decrypted body; ≤ kMaxMessageBytes
        bool is_command = false;
        std::string command_name; // "" or the slash-command without leading "/"
        std::string command_args; // "" or arguments string
        std::uint64_t received_at = 0;
        std::uint64_t expires_at = 0;
        // stream/1 only — present on the wire iff stream_epoch != 0. `seq` is
        // per (plugin, session, stream_epoch), assigned after routing and kept
        // on replay. `late` marks a straggler whose sender timestamp precedes
        // one already delivered; it still takes the next seq. `sent_at` is the
        // phone's own clock (advisory). `reply_to` is the mobile id the phone
        // replied to, e.g. a card's SendTextAck.wire_id.
        std::uint64_t stream_epoch = 0;
        std::uint64_t seq = 0;
        std::uint64_t sent_at = 0;
        std::string reply_to;
        bool late = false;
        std::vector<Attachment> attachments;
    };

    // Kind::DeliverCancel (daemon → plugin)
    struct DeliverCancelEvent
    {
        std::string message_id;
        std::string session_id;
        std::string reason; // "session_closed" | "session_expired" | "message_expired"
    };

    // Kind::BindNotice (daemon → plugin)
    struct BindNoticeEvent
    {
        std::string session_id;
        std::string peer_device_hash;
        std::string bound_skill;
        std::string cause; // "user_request" | "session_new" | "config" | "reconnect"
    };

    // Kind::UnbindNotice (daemon → plugin) — same shape as BindNotice.
    struct UnbindNoticeEvent
    {
        std::string session_id;
        std::string peer_device_hash;
        std::string bound_skill;
        std::string cause;
    };

    // Kind::DeliveryNotice (daemon → plugin, delivery/1 only). The peer's device
    // confirmed the message one of this plugin's SendTexts put on the wire.
    // `message_id` is that SendText's own id (as echoed in its SendTextAck).
    // At most one notice per SendText; none if the plugin is offline when the
    // confirmation arrives, or if it arrives more than 4 h after the send.
    struct DeliveryNoticeEvent
    {
        std::string session_id;
        std::string message_id;
    };

    // The subset of the daemon's agent::ipc::ErrorCode table that the plugin
    // protocol ever surfaces in an ErrorResponse. Numeric values MUST stay
    // identical to agent/include/agent/ipc_proto.h; the daemon-only codes
    // (session lifecycle, pairing) are deliberately not mirrored here because a
    // plugin can never receive them.
    enum class ErrorCode : std::uint32_t
    {
        None = 0,
        BadFrame = 1,
        UnsupportedVersion = 2,
        UnknownKind = 3,
        MalformedPayload = 4,
        PayloadTooLarge = 20,   // text > kMaxMessageBytes, or frame > kMaxFrameBytes
        Unauthorized = 21,      // plugin token mismatch / unknown / disabled
        SkillNameConflict = 22, // another plugin already owns a published skill
        LeaseHeld = 23,         // stream/1: a live connection already holds this agent id
        Internal = 99,
    };

    // Kind::Error (daemon → plugin)
    struct ErrorResponse
    {
        std::uint32_t code = 0; // an ErrorCode value; kept numeric so an
                                // unrecognised future code round-trips intact
        std::string message;
    };

    // ---------------------------------------------------------------------------
    // Generic frame envelope
    // ---------------------------------------------------------------------------

    struct Frame
    {
        std::uint8_t version = kProtocolVersion;
        Kind kind = Kind::Heartbeat;
        std::uint64_t correlation_id = 0;
        std::variant<std::monostate,
                     RegisterRequest,
                     UnregisterRequest,
                     HeartbeatRequest,
                     ReplyTextRequest,
                     PluginEvent,
                     SkillUpdateRequest,
                     SendTextRequest,
                     RegisterAck,
                     UnregisterAck,
                     HeartbeatAck,
                     ReplyAck,
                     SendTextAck,
                     DeliverEvent,
                     DeliverCancelEvent,
                     BindNoticeEvent,
                     UnbindNoticeEvent,
                     DeliveryNoticeEvent,
                     ErrorResponse>
            payload;
    };

    // ---------------------------------------------------------------------------
    // Encode / decode
    // ---------------------------------------------------------------------------

    // Encode `f` into a CBOR map. Returns the raw payload bytes (no length
    // prefix). The returned vector is never larger than the cumulative
    // serialized size of `f`'s fields; callers that must respect the 10 MiB
    // frame ceiling should check `result.size()` against kMaxFrameBytes before
    // shipping to the wire.
    std::vector<std::uint8_t> encode(const Frame &f);

    // Encode + prepend the 4-byte big-endian length prefix used by the wire.
    std::vector<std::uint8_t> encode_framed(const Frame &f);

    // Decode a CBOR map payload (no length prefix) back into a Frame. Returns
    // std::nullopt on:
    //   * len > kMaxMediaFrameBytes (the reader enforces the connection's own
    //     ceiling — kMaxFrameBytes unless media/1 was negotiated — first)
    //   * malformed CBOR (truncated, type mismatch, etc.)
    //   * more than kMaxFrameItems array elements and map pairs
    //   * version mismatch (env.v != kProtocolVersion)
    //   * kind 0x00, the reserved value
    // A well-formed frame of a kind not in the Kind enum (a newer peer's)
    // decodes to that kind with an empty payload (std::monostate): switch on
    // `kind` and ignore what you do not recognise, as the protocol requires.
    // Unknown map keys inside known payload shapes are tolerated (skipped) so
    // future v1 additions remain backward-compatible.
    std::optional<Frame> decode(const std::uint8_t *data, std::size_t len);

} // namespace agent::plugin
