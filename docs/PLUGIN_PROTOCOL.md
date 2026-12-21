# Y-Agent Plugin Protocol

Use this wire protocol to connect a plugin in any language to `yagentd`.
See the [authoring guide](PLUGIN_SDK.md) for the C++ SDK and editable samples.
Version 1 has stable field names and three optional extensions:

| Extension | Purpose |
|---|---|
| `stream/1` (§12) | Ordered delivery, replay identity and in-place updates for stream agents such as Y Remote. Adds fields, not frame kinds. |
| `media/1` (§12.7) | Native files and pictures for stream agents; raises the frame limit. |
| `delivery/1` (§13) | Peer delivery confirmation through `DeliveryNotice`. Available to all plugins. |

---

## 1. Transport

Connect to the daemon's local `AF_UNIX` stream socket. Override the path
with `YAGENTD_PLUGIN_SOCKET`.

| Platform | Default path | Access |
|---|---|---|
| macOS | `~/Library/Caches/com.ycomm.yagentd/yagentd-plugins.sock` | `0600`, the daemon's user |
| Linux | `$XDG_RUNTIME_DIR/yagentd-plugins.sock` (fallback `/tmp/yagentd-plugins-<uid>.sock`); system install: `/run/yagentd/yagentd-plugins.sock` | `0600`, the daemon's user |
| Windows | hand-run daemon: `%LOCALAPPDATA%\Y-agent\run\yagentd-plugins.sock`; service: `%ProgramData%\Y-agent\run\yagentd\plugins\yagentd-plugins.sock` | the directory's ACL |

For a regular plugin, the Console or `yagent plugin register ID` creates
a 32-byte secret in `plugins.json`. Send it in `Register`; a missing or
invalid token returns `Unauthorized`. Stream agents use §12.1 instead.

## 2. Framing

```mermaid
block
    columns 2
    length["Length: u32, big-endian"] frame["CBOR map: the frame"]
```

`length` counts CBOR bytes only, excluding the 4-byte prefix. The limit is
**10 MiB** (10 485 760 bytes), or **16 MiB** (16 777 216 bytes) both ways
from `RegisterAck` with `media/1` (§12.7). An oversized length closes the
socket before the daemon reads the body. Do not rely on an error frame.

Arrays and maps may declare **65 536 items** in total (`kMaxFrameItems`).
Each map pair counts once. Exceeding this limit is a `BadFrame`.

## 3. Frame envelope

Every frame is a CBOR map with at minimum:

| Key  | CBOR type | Notes                                                              |
|------|-----------|--------------------------------------------------------------------|
| `v`  | unsigned  | Protocol version: **`1`**.                                         |
| `k`  | unsigned  | `Kind` tag (see §4).                                               |
| `id` | unsigned  | Correlation id. Echoed in responses. `0` for unsolicited events.   |
| `p`  | map       | Kind-specific payload; may be absent for kinds that carry no data. |

`v`, `k` and `id` are required. Ignore unknown keys in the frame and `p`.

## 4. Kinds

```cpp
enum class Kind : std::uint8_t
{
    // ---- plugin → daemon ----
    Register      = 0x01,
    Unregister    = 0x02,
    Heartbeat     = 0x03,
    ReplyText     = 0x10,   // complete reply to one Deliver
    Event         = 0x20,   // out-of-band log / metric
    SkillUpdate   = 0x21,   // re-publish skills list
    SendText      = 0x22,   // plugin-initiated outbound text

    // ---- daemon → plugin ----
    RegisterAck   = 0x81,
    UnregisterAck = 0x82,
    HeartbeatAck  = 0x83,
    ReplyAck      = 0x84,   // daemon accepted one ReplyText
    SendTextAck   = 0x85,   // daemon accepted or rejected SendText
    Deliver       = 0x90,   // peer-sent inbound message
    DeliverCancel = 0x91,
    BindNotice    = 0x92,
    UnbindNotice  = 0x93,
    DeliveryNotice = 0x94,  // delivery/1 only (§13): peer confirmed a SendText
    Error         = 0xFE,
};
```

`0x00`, `0x11`, `0x12` and `0x13` are reserved. Plugins MUST ignore unknown
kinds. C++ `decode()` preserves their numeric kind with an empty payload.
The daemon returns `Error{UnknownKind}` and keeps the socket open.

## 5. Payloads

CBOR types in brackets: `[X]` = array of X, `{...}` = map.

### `Register` (plugin → daemon)

| Field | Type | Notes |
|---|---|---|
| `plugin_id` | string | Must match a `plugins.json` entry on the daemon. |
| `plugin_token` | string | Base64 of the 32-byte secret. |
| `protocol_v` | unsigned | `1`. |
| `sdk_name` | string | e.g. `"y-llm-bridge"`. |
| `sdk_version` | string | Semver of the plugin binary. |
| `capabilities`  | {...} | `{ "max_inbound_bytes": unsigned, "max_in_flight": unsigned, "languages": [string], "features": [string] }`. `features` lists opt-ins (`"stream/1"` §12, `"media/1"` §12.7, `"delivery/1"` §13) and is omitted when empty. |
| `skills` | [Skill] | See §6. |
| `bind_sessions` | [string] | Required and non-empty for `stream/1` (§12.2); ignored otherwise. |

### `RegisterAck` (daemon → plugin)

| Field | Type | Notes |
|---|---|---|
| `plugin_id` | string | |
| `agent_version` | string | Daemon semver. |
| `server_capabilities` | {...} | `max_message_bytes` (unsigned) and `features` (array of strings; omitted when empty). See rules below. |
| `bound_sessions` | [SessionInfo] | Current bindings, including on reconnect. Each entry has string fields `session_id`, `peer_device_hash` and `bound_skill` (empty for a primary binding). |

`max_message_bytes` defaults to 10 481 664 (`kMaxMessageBytes`): the 10 MiB
frame ceiling minus 4 KiB for the envelope. `plugins.json`'s
`limits.max_message_bytes` may lower it, never raise it. Only features listed
in the ack are enabled, regardless of what the plugin requested.

### `Unregister` (plugin → daemon)

| Field | Type | Notes |
|---|---|---|
| `reason` | string | `"shutting_down"` / `"config_changed"` / `"internal_error"` |

### `Heartbeat` / `HeartbeatAck`

No payload. Send `Heartbeat` every **15 s** when idle. Any incoming frame
resets the daemon's **60 s** timer. It pauses while a `SendText` waits for
its ack (not with `retry`, nor on `stream/1`). On timeout the socket closes, but bindings, queued deliveries and
reply grants survive (§8).

### `Deliver` (daemon → plugin)

| Field | Type | Notes |
|---|---|---|
| `message_id` | string | UUID v4 of the inbound client message. |
| `session_id` | string | 32-hex session identifier. |
| `peer_device_hash` | string | 64-hex. |
| `text` | string | Full decrypted message body, UTF-8. The frame that carries it must fit the ceiling in §2. |
| `is_command` | bool | True when `command_name` is non-empty, including implicit skills. It does not test whether `text` starts with `/`. |
| `command_name` | string | Routed skill or agent name, without `/`. Can be implicit for plain text or empty for a catch-all route. |
| `command_args` | string | Arguments after the command, or the full text for an implicit skill or catch-all route. |
| `received_at` | unsigned | Unix seconds. |
| `expires_at` | unsigned | Unix seconds; `0` = none. |

### `ReplyText` (plugin → daemon)

| Field | Type | Notes |
|---|---|---|
| `message_id` | string | The `Deliver.message_id` this reply belongs to. |
| `session_id` | string | Echoed. |
| `text` | string | Full reply body, UTF-8, at most `kMaxMessageBytes` (10 481 664). A larger body is `PayloadTooLarge`. One `ReplyText` becomes one private relay message; there is no chunking. |
| `expires_at`   | unsigned | Optional. |
| `acknowledged` | bool | Default `false`: send `text` and release the in-flight slot. `true`: release the slot without sending a peer message; `text` MUST be empty and is discarded otherwise. Use for messages handled out-of-band, avoiding empty replies or plugin-to-plugin reply loops. |
| `image_b64`    | string | Optional inline image: base64 of raw bytes, without a `data:` prefix. Empty means text only. Client apps render the image alongside `text`. |
| `image_type`   | string | Short format token for `image_b64`, e.g. `"png"`. Empty defaults to png. |

Each `Deliver` grants one reply for its `(plugin_id, session_id, message_id)`.
Expect `ReplyAck` on acceptance or `Error` for an invalid, oversized,
stale or unauthorized reply. Once accepted, the reply is `yagentd`'s to
deliver: while no relay node can be reached it keeps the reply in memory and
tries again for up to 45 minutes.

### `ReplyAck` (daemon -> plugin)

| Field | Type | Notes |
|---|---|---|
| `message_id` | string | The `ReplyText.message_id` that was accepted. |
| `session_id` | string | Echoed. |

### `SendText` (plugin → daemon)

Use `SendText` without a `Deliver`. A regular plugin needs a primary or
skill-scoped binding; a stream agent needs a session grant (§12.2).

| Field | Type | Notes |
|---|---|---|
| `message_id` | string | Plugin-generated; echoed in `SendTextAck`. Recommended: the `y-agent/1` envelope `message_id` when shipping one. |
| `session_id` | string | Target session. Must exist, be paired, and be bound to this plugin. |
| `text`       | string | Full outbound body, UTF-8, at most `kMaxMessageBytes` (10 481 664). A larger body is `PayloadTooLarge`. |
| `expires_at` | unsigned | Optional Unix seconds. `0` = daemon default TTL. |
| `suppress_push` | bool | Default `false`. When `true`, upload normally but send no push notification; the client app receives the message on its next poll. Use to avoid duplicate notifications for an event already pushed. |
| `image_b64`  | string | Optional inline image attachment; same encoding and semantics as `ReplyText.image_b64`. |
| `image_type` | string | Short format token for `image_b64`, e.g. `"png"`. |
| `retry` | bool | Default `false`: the ack waits for the upload, and `send_failed` means no relay node has the message, so the plugin decides whether to send again. `true`: hand the message over like a `ReplyText`. The daemon acks `delivered=true` at once and keeps trying. Not needed on `stream/1`, where every send is retried (§12.5). Omitted when false. |

Missing IDs or oversized text return `Error` instead of `SendTextAck`.

### `SendTextAck` (daemon → plugin)

| Field | Type | Notes |
|---|---|---|
| `message_id` | string | Echoes `SendText.message_id`. |
| `session_id` | string | Echoes `SendText.session_id`. |
| `delivered`  | bool | True iff the daemon accepted the message for relay delivery. |
| `error`      | string | `""` on success; otherwise a short tag: `not_bound`, `not_paired`, `send_failed`, `session_unknown`. `stream/1` adds the tags in §12.5 and §12.7. |

Expect one ack per valid send, including failures. `delivered=true` means
the relay accepted it (with `retry`, that the daemon took it over), **not**
that the peer received it (§13). The ack can take a while: an upload that does
not move, or gets no answer, goes to another relay node after 10 to 30
seconds, up to five of them. Uploads run concurrently, so match acks by frame `id`, not
arrival order.

### `DeliverCancel` (daemon → plugin)

| Field | Type | Notes |
|---|---|---|
| `message_id` | string | The previously-delivered message that's no longer relevant. |
| `session_id` | string | |
| `reason`     | string | `"session_closed"` / `"session_expired"`. |

### `BindNotice` / `UnbindNotice` (daemon → plugin)

| Field | Type | Notes |
|---|---|---|
| `session_id` | string | |
| `peer_device_hash` | string | |
| `bound_skill` | string | `""` if no skill scope (primary binding). |
| `cause` | string | `"user_request"` (`yagent session bind`) / `"session_new"` (`yagent session new --bind`, when the phone pairs) / `"reconnect"` (`"config"` is reserved). Treat an unknown value like `"user_request"`. |

### `DeliveryNotice` (daemon → plugin, `delivery/1` only)

| Field | Type | Notes |
|---|---|---|
| `session_id` | string | The session the `SendText` went out on. |
| `message_id` | string | The `SendText`'s own `message_id` (as in its `SendTextAck`), not the wire id. |

Sent at most once per `SendText`, when the peer's device confirms it. See §13.

### `SkillUpdate` (plugin → daemon)

| Field    | Type    | Notes |
|---|---|---|
| `skills` | [Skill] | Replaces the plugin's previously published list. |

Updates are atomic, with no success ack or interruption to deliveries.
On conflict the daemon keeps the old list and returns `Error{SkillNameConflict}`
with the update's `id`.

### `Event` (plugin → daemon)

| Field     | Type   | Notes |
|---|---|---|
| `level`   | unsigned | `0` = info, `1` = warn, `2` = error. |
| `message` | string | |
| `fields`  | {string: string} | Free-form structured-log key/value map. |

Events are fire-and-forget; v1 has no event ack. The C++ payload struct is
named `PluginEvent`, but the wire kind is `Kind::Event` (`0x20`).

### `Error` (daemon → plugin)

| Field     | Type | Notes |
|---|---|---|
| `code`    | unsigned | `agent::plugin::ErrorCode` (see `plugin_proto.h`).|
| `message` | string | Human-readable diagnostic. |

## 6. Skill descriptor

| Field | Type | Notes |
|---|---|---|
| `name` | string | e.g. `"chat"`. The slash-command without the leading `/`. |
| `description` | string | One-line description shown by `yagent skills`. |
| `pattern` | string | Reserved; daemon does not interpret beyond `name`. |
| `args_help` | string | One-line usage hint. |
| `needs_text` | bool | True if free text after the slash is required. |
| `needs_session_history` | bool | True if the plugin uses session history. |
| `capabilities` | {string: string} | Free-form per-skill capabilities (e.g. `{"model": "gpt-oss-120b"}`). |

Only one plugin may publish a given `name`. On `SkillNameConflict`,
rename the skill or unregister its existing owner.

## 7. Versioning

Set `v` to `1` on every frame. The decoder rejects other versions as
`BadFrame` and the daemon closes the socket. New kinds and fields may
appear within v1; plugins MUST ignore unknown ones.

## 8. Lifecycle

```mermaid
sequenceDiagram
    participant P as plugin
    participant D as daemon

    P->>D: connect
    P->>D: Register {plugin_id, plugin_token, …}
    Note right of D: Validate against plugins.json<br/>Close any pre-existing connection for plugin_id<br/>(last-writer-wins, logged)<br/>Restore bindings
    D-->>P: RegisterAck {bound_sessions: […]}

    loop Every 15 seconds
        P->>D: Heartbeat
        D-->>P: HeartbeatAck
    end
    Note over D: Silence ≥ 60 seconds → soft drop

    D->>P: Deliver {…}
    P->>D: ReplyText {message_id, text}
    D-->>P: ReplyAck {…}

    opt Plugin-initiated send
        P->>D: SendText {message_id, session_id, text}
        D-->>P: SendTextAck {…}
    end

    P->>D: Unregister {reason: "shutting_down"}
    D-->>P: UnregisterAck
    P->>D: close
```

**Reconnect.** A successful `Register` replaces the previous socket for a
regular plugin. Stream agents instead hold an exclusive lease (§12.1).
Bindings survive. The daemon replays queued and in-flight `Deliver` frames
with `id=0`, except while a reply upload is pending. Deduplicate by
`(session_id, message_id)`.

**Unregister.** `Unregister` unpublishes skills and fails outstanding grants
back to peers. Regular bindings persist until you unbind, close the session
or remove the plugin. Stream grants end immediately.

**Queue and confirmation.**

- Enabled plugins can queue messages before their first connection or while
  disconnected. `capabilities.max_in_flight` limits concurrent deliveries
  (`0` means 8; otherwise clamped to 1–64). `ReplyText` frees a slot.
- The daemon confirms delivery (`D;`) after writing `Deliver` to the socket,
  not on queueing or again on replay. It confirms its own commands immediately.
- An unavailable plugin returns "not currently running"; a full queue returns
  "temporarily overloaded". Neither confirms delivery. Daemons do not reply
  to each other's routing failures.

**Independent sends.** `SendText` uses no delivery slot and is not replayed.
Persist work that must survive disconnects. If no successful `SendTextAck`
arrives, retry after reconnect; a timeout alone does not prove failure.

## 9. Message-size discipline

`ReplyText.text` and `SendText.text` over `kMaxMessageBytes` are rejected
with `ErrorCode::PayloadTooLarge` (§5). Truncate before sending. The
template and the LLM bridge append `"\n\n[output truncated]"`.

## 10. Reference implementations

Modify the C++ template or Python echo sample to try the protocol. The
[authoring guide](PLUGIN_SDK.md) also covers the LLM bridge and Vault
plugins, and y-news, an MCP service called through the bridge.

## 11. Capability envelopes (`y-agent/1`)

Capability envelopes let agents call each other's capabilities without new
frame kinds. A capability name (`echo`, `mcp.call`, `shell.request`, …) is a
registered skill; `/<capability> <envelope>` uses the existing router.

| Operation | Mapping |
|---|---|
| Receive a request | Read the envelope from `Deliver.text` for an unscoped binding, or `Deliver.command_args` for a slash-command. The daemon does not parse the envelope. |
| Reply | Put the envelope in `ReplyText.text`, set its `reply_to` to the request's `message_id`, and use the request's JSON or CBOR format. |
| Send unsolicited work | Use `SendText.text` on a bound, paired session; the peer routes it as an ordinary private message. |
| Push an alert | Send a `custom.alert` envelope without `reply_to`; the receiving side treats it as a push rather than a reply. |
| Call remote MCP | Carry JSON-RPC in `mcp.call`; use `mcp.server_request` for reverse requests such as sampling. |
| Audit a dispatch | Send an `Event` (`0x20`, `PluginEvent`) for the outcome. |

Audit outcomes: `ok`, `expired`, `policy_denied`, `pending_approval`,
`handler_error`, `cancelled`, `unknown_capability`, `malformed_envelope`.
Reference implementation: `plugins/agent_receptacle/`.

## 12. `stream/1` — the opt-in stream profile (Y Remote)

Wrappers such as `y-run` use `stream/1` for ordering, replay identity and
in-place updates. It adds optional payload keys, not frame kinds.

### 12.1 Provisioning and the opt-in

`yagent run --name NAME` provisions `agent.NAME` and passes its stable token
privately to the wrapper. Do not use `yagent plugin register`. Names are
1–32 characters from `[a-z0-9_-]`, starting with a letter or digit. Reserved:
`help`, `skills`, `whoami`, `bind`, `unbind`, `agents`.

The wrapper then sends `Register` with `capabilities.features: ["stream/1"]`
and a non-empty `bind_sessions`, and must find `"stream/1"` in
`RegisterAck.server_capabilities.features` before sending anything else.

| Rule | Behaviour |
|---|---|
| a stream id registers **without** the opt-in | `Error{Unauthorized}` |
| a regular plugin id asks for the opt-in | registered as a regular plugin; the ack omits `stream/1` (but may include `delivery/1`) |
| a second connection while one is live | `Error{LeaseHeld = 23}` — the **exclusive lease**; a new connection does not replace it |
| lease release | socket EOF, heartbeat expiry (60 s), or `Unregister` |
| `bind_sessions` empty | `Error{MalformedPayload}` — never a broadcast |
| no requested session grantable | `Error{Unauthorized}` listing each refusal; the registration is removed |
| skills in a stream Register | not published globally; `/help` uses the matching skill's description for `/<name>` on granted sessions |

### 12.2 Grants (`bind_sessions`)

`bind_sessions` requests temporary grants for both sending and receiving.
Each registration replaces the set and drops queued work for revoked sessions.
Grants survive disconnects but end on `Unregister`, `yagent plugin unregister`
or session close. `yagent session bind` refuses stream IDs.

`RegisterAck` (stream connections only):

| Key | Type | Notes |
|---|---|---|
| `server_capabilities.features` | [string] | Includes `stream/1` and any other negotiated features, such as `media/1` or `delivery/1`. |
| `stream_sessions` | [{`session_id`, `peer_device_hash`, `stream_epoch` unsigned, `next_seq` unsigned, `selected` bool}] | granted sessions with their resume cursor; `selected` = this agent receives the session's plain text and unowned `/commands` |
| `stream_rejected` | [{`session_id`, `reason` string}] | `session_unknown` · `not_paired` · `expired` · `duplicate` |

### 12.3 Routing

The daemon handles `/bind` and `/unbind` directly. Other slash commands
match names without regard to ASCII case, in this order:

1. scoped binding → owned-and-bound skill → built-ins (`/help`, `/skills`, `/whoami`)
2. **`/<agent> …`** → that agent (`command_name` = the agent name, `command_args` = the rest)
3. **the selected agent** for an otherwise-unhandled `/command` (verbatim)
4. the most recent primary binding
5. the session's agent list, or internal help if there are no agents

**Plain text** goes to the selected agent, then falls back to the most
recent binding (a scoped binding implies its skill). A sole agent with no
plugin bindings is selected automatically.

`/bind NAME` prefers a registered skill over an agent with the same name.
For example, after `/bind echo`, sending `hello` can produce
`is_command=true`, `command_name="echo"` and `command_args="hello"`.
The newest `/bind` decides where plain text goes: binding a skill clears
the agent selection, and `/bind <agent>` selects the agent again.
`/unbind` clears the explicit selection and peer-created bindings, not
bindings set by the host. `/agents` lists the agents and marks the selected
one, unless a plugin owns an `/agents` skill on the session (a primary
binding that receives unowned commands does not count).

### 12.4 `Deliver` (stream only)

Present iff `stream_epoch != 0`:

| Key | Type | Notes |
|---|---|---|
| `stream_epoch` | unsigned | identity of the delivery stream for (agent, session). A new epoch means the daemon lost the previous one (e.g. it restarted). |
| `seq` | unsigned | per (agent, session, epoch), assigned after routing, **kept on replay**. A delivered `seq` never changes and never resets silently. |
| `sent_at` | unsigned | Sender's timestamp; advisory. |
| `late` | bool | sender time older than one already delivered — a straggler; it still takes the next `seq`. Each relay fetch is sorted by timestamp first, so only a message from a later fetch can be late |
| `reply_to` | string | Wire message id being replied to (e.g. a card's `wire_id`); omitted when absent. |
| `attachments` | [Attachment] | Images, files or audio from the client app; limits below. |

Each attachment has `mime` (string), `data` (base64 string) and optional `name`
(string). The daemon keeps at most 8. It drops further attachments once the
text plus attachment data would pass 6 MiB, or 16 MiB minus 64 KiB after
`media/1`. The text still arrives. Native files use §12.7.

Receivers deduplicate by `(session_id, message_id)` — reconnect replay re-sends.
Each `Deliver` also grants one reply (§5): acknowledge consumption (not execution) with
`ReplyText{acknowledged: true}` to free the in-flight slot.

### 12.5 `SendText` / `SendTextAck` (stream only)

| `SendText` key | Type | Notes |
|---|---|---|
| `message_id` | string | Idempotent operation id per (agent, session); retry rules below. |
| `replace` | string | Earlier `message_id` from this agent and session. Reuses its wire id with `rev` + 1 to replace the displayed message. Unknown target → `replace_unknown`. |
| `resend` | bool | Upload again, unchanged, what the earlier send with this `message_id` put on the wire: the same wire id, timestamp, `rev` and signature, so a device that already has it drops the copy. No push goes with it. For a send the peer has not confirmed (§13). The daemon keeps sent messages of up to 1 MiB in memory for 15 minutes (at most 512 of them, 8 MiB in all); otherwise → `resend_unavailable`. Omitted when false. |
| `attachments` | [Attachment] | Same shape as §12.4. Limits below; native media uses §12.7. |
| `suppress_push`, `expires_at`, `image_b64` | bool, unsigned, string | As in §5. |

**Retries.** `SendTextAck` adds `wire_id` (string) and `rev` (unsigned).
For 24 h, retrying identical content under the same `message_id` returns
the original result without another upload, unless `resend` is set.
Concurrent duplicates share the result. Different content returns
`message_id_conflict`. A missing session grant returns `not_granted`.

While no relay node can be reached, the daemon keeps the send in memory,
tries again and acks it once a node has it; of several edits to one message
only the newest is then uploaded. `send_failed` means it gave up: after 45
minutes, at 512 waiting messages or 32 MiB, when a node refused the message,
or at once for a message over 1 MiB. Failed sends can be retried.

**Ordering.** Uploads run concurrently. Match acks by frame `id` (C++
`correlation_id`), not arrival order. `replace` can target a pending upload.
Apps sort by whole-second timestamps. The daemon spaces them one second
apart in submission order, up to 30 seconds ahead of the clock.

**Attachments.** Up to 8 per message. For non-native attachments, each
`data` field is at most 4 MiB of base64. The sum of `text`, `image_b64`
and all non-native `data`, `mime` and `name` fields must fit
`kMaxMessageBytes`. Exceeding a limit returns `attachment_too_large`;
an empty MIME type returns `attachment_invalid`. See §12.7 for native media.

### 12.6 Client app attachment types

Structured JSON attachments let client apps render cards, status and screens.
Each message also includes fallback text, readable and answerable without
the attachment.

| MIME type | Display |
|---|---|
| `application/vnd.y.ask+json` | Question or approval card. |
| `application/vnd.y.status+json` | Run status and available controls. |
| `application/vnd.y.screen+json` | Terminal screen snapshot. |
| `application/vnd.y.commands+json` | Per-agent command palette. |

**Ask card (schema v1)**

| Fields | Meaning |
|---|---|
| `ask_id`, `agent`, `run` | Question, agent and run identifiers. |
| `origin` | `api` for an exact ask; `heuristic` for a prompt inferred from the screen. |
| `kind` | `approval`, `choice`, `text` or `form`. |
| `question`, `options` | Prompt and options. Each option has `key`, `label` and an optional `description`, displayed below the label. |
| `multi`, `other` | Multiple-selection and custom-answer controls. |
| `secret` | `true` when the answer is a password or other hidden input. Mask it while it is typed and where it is shown. `answer_text` holds a placeholder after resolution. |
| `expires_at`, `state`, `reply` | Expiry, card state and reply templates. |
| `deny`, `detail`, `subject`, `fields` | Optional denial option, prompt context, subject identifier and typed inputs. |
| `selected`, `answer_text`, `values`, `note` | Results included after resolution. |

- `subject` is 1–64 bytes. A newer card with the same `agent` and `subject`
  replaces the older open card.
- Each entry in `fields` describes a typed input: `key`, `label`, `type`,
  `required`, `default`, `choices`, `min`, `max`, `pattern`, `max_length`.
  Types are `string`, `integer`, `number`, `boolean` and `enum`.
- `reply.field` supplies the `--field {key}={value}` template.

**Run status**

| Fields | Meaning |
|---|---|
| `agent`, `run`, `state` | Run identity and state; `exited` when the program exits or the wrapper stops. |
| `mode`, `command`, `profile` | Control mode, launched command and active profile. |
| `stop_allowed`, `kill_allowed` | Whether the corresponding controls are available. |
| `input.mode` | `line`: Return sends one line. `prompt`: send a multiline prompt as one message. |
| `input.attachments` | When `true`, offer the attachment menu even if the invitation advertised text only. Incoming attachments become `/put` requests (§12.7). |
| `waiting` | `card` while an ask is open; `input` when input appears needed without a card. |
| `card_origin` | For `waiting: "card"`: `api` if any open card is exact, otherwise `heuristic`. |
| `prompt` | Last idle shell prompt, trimmed and redacted; supplied when `line_output.prompt_in_status` is enabled. |

`y-run` updates the run's start message using `replace` when `waiting`,
`card_origin` or `prompt` changes, and sends `state: "exited"` at shutdown.

**Screen snapshot**

Fields: `v`, `agent`, `run`, `cols`, `rows`, `live`. Dimensions describe the
terminal. The final update sets `live: false` when the program exits or
snapshots stop. Use the attachment to identify a screen; do not parse the
fallback text body.

Reference implementation: `plugins/remote/` (`y-run`).

### 12.7 Files and pictures (`media/1`)

Request `"media/1"` alongside `"stream/1"` in `Register.capabilities.features`.
Send files only if `RegisterAck.server_capabilities.features` confirms it.
This extension is available only to stream agents.

| Limit | Value |
|---|---|
| Frame size, both directions | 16 MiB from `RegisterAck` onward. Be ready for a large `Deliver` immediately after the ack. |
| Decoded file, picture or voice note | 10 MiB (`kMaxMediaBytes`). |
| Outbound native media | One attachment whose MIME type is not `application/vnd.y.*`. Other attachments retain the §12.5 limits. |

Outbound validation:

- Over 10 MiB decoded → `attachment_too_large`.
- Multiple native attachments, native media combined with `image_b64`, or
  empty or invalid base64 → `attachment_invalid`.
- `image/*`, except SVG, displays inline. Other types, including audio, are
  files named by `name` (default `"file"`).

Native media uses the client apps' v2 body:

```mermaid
block
    columns 4
    tag["0x02"] len["JSON length: u32, big-endian"] meta["JSON metadata"] raw["Raw attachment bytes"]
```

Metadata includes `att` (`image` or `file`) and either `image_type` or
`file_name` plus `file_type`. This keeps a 10 MiB file within the relay's
15 MiB message cap.

Without `media/1`, non-`vnd.y` attachments remain in the body's `attachments`
key and are ignored by client apps. Related constants: `kFeatureMedia1`,
`kMaxMediaBytes`, `kMaxMediaFrameBytes`.

## 13. `delivery/1` — delivery notices

Use `delivery/1` for peer confirmation beyond relay acceptance.

### 13.1 Opt-in

Any plugin can request `"delivery/1"` (`kFeatureDelivery1`) in
`Register.capabilities.features`. Expect `DeliveryNotice` (`0x94`) only
if `RegisterAck.server_capabilities.features` includes it.

### 13.2 What a notice means

The daemon maps a peer confirmation (`D;<device hash>;<wire id>;<padding>`)
to `DeliveryNotice {session_id, message_id}` using the original `SendText`
ID, not the wire ID.

| Peer | Confirmation means |
|---|---|
| Another daemon | Written to the receiving plugin's socket (§8), not necessarily committed or executed. |
| Client app | Received and decrypted by the app. |

- **At most once per `SendText`.** Duplicate confirmations are ignored.
  After a stream `replace`, the newest send for that wire id gets the notice.
- **Best effort; no replay or failure notices.** Confirmations while the
  plugin is disconnected are dropped. Tracking lasts 4 h, with at most
  10 000 entries; oldest entries are discarded first.
- **Retries are the sender's responsibility.** On timeout, use a fresh
  `SendText` with the same application-level id. Receivers should deduplicate
  on that id and persist requests before acting when durability is required.
  A stream agent can instead upload the very message again with `resend`
  (§12.5); `y-run` does that once for a question card the phone has not
  confirmed within 30 seconds while the question is still open.

### 13.3 Example

```mermaid
sequenceDiagram
    participant PA as plugin A (delivery/1)
    participant DA as daemon A
    participant R as relay
    participant DB as daemon B
    participant PB as plugin B

    PA->>DA: SendText {message_id: "r1"}
    DA->>R: Upload (wire id w)
    DA-->>PA: SendTextAck {delivered: true}
    R->>DB: Message (wire id w)
    DB->>PB: Deliver
    Note over DB,PB: Socket write succeeded
    DB->>R: Confirm delivery (w)
    R->>DA: Confirm delivery (w)
    DA->>PA: DeliveryNotice {message_id: "r1"}
```

If plugin B is softly offline, the message queues while plugin A waits for
confirmation. If plugin B is unavailable, daemon B answers "not currently
running" without confirming delivery. Plugin A uses its retry timer to decide
when to resend.

## Support

Feedback and issues: support@y-communications.com.
