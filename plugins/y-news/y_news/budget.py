# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Context budget for tool results — what one ynews answer may cost the model.

Every tool result is pasted verbatim into the calling model's context window
(the llm_bridge feeds ``structuredContent`` straight into the next model
round). A 32k-token model shares that window between the served persona, the
tool schemas, the conversation history, every tool result of the turn and the
reply it is about to write. One unbounded result — ``news_digest`` returned
~210 KB (~52k tokens) on a single day of the archive, ``news_events`` ~140 KB —
overflows it by itself, and the bridge's own byte clamp then cuts the JSON
mid-object or the server rejects the request: the combined report is never
written.

So the budget is set here, once, from the model's context size:

* :func:`result_max_bytes` — one result may take :data:`RESULT_SHARE` (2/3)
  of the window: ~22k tokens, 64 KB, at 32k. A report combining several calls
  fits because most results are far smaller than the ceiling (the tools fetch
  compact shapes by default); only a digest or a long series fills it. Measured in UTF-8
  bytes of compact JSON at :data:`BYTES_PER_TOKEN`, which is conservative for
  JSON (ids, URLs, numbers) and holds for CJK/Cyrillic copy too.
* Tools **retrieve less** first — compact shapes, fewer rows, slots shared by
  coverage — sized against :func:`max_bytes`, so trimming is normally not
  needed.
* :func:`fit` is the safety net every tool result passes through
  (:func:`install` hooks it into the FastMCP server, so a tool added later is
  covered by construction). It never cuts JSON: it drops whole list items from
  the least important end, then shortens the longest strings, and says so in
  the result (``context_trimmed`` + ``note``) so the model can tell the user
  the answer is partial and ask a narrower question.
"""

from __future__ import annotations

import copy
import functools
import json
import logging
from typing import Any, Callable, Iterable, Optional

log = logging.getLogger("y_news.budget")

#: Context window assumed when the config does not name one (tokens).
DEFAULT_CONTEXT_TOKENS = 32768
#: Share of the window one tool result may take: 2/3 of 32k tokens is ~22k
#: tokens, 64 KB of JSON, leaving ~11k for the persona, tool schemas, history
#: and the reply.
RESULT_SHARE = 2 / 3
#: UTF-8 bytes of compact JSON per token, rounded down (conservative).
BYTES_PER_TOKEN = 3
#: Floor for a configured budget — below this no tool can say anything useful.
MIN_RESULT_BYTES = 4096

# Room kept free for the ``context_trimmed`` marker and note fit() adds.
_META_RESERVE = 600
# Strings are never shortened below this many characters.
_MIN_STR_CHARS = 160
_ELLIPSIS = "…"

# Drop policies for fit(keep=...): which end of a list survives.
HEAD = "head"   # list is most-important-first: drop from the end (default)
TAIL = "tail"   # chronological, newest last: drop from the start
ENDS = "ends"   # a timeline: keep the first and the latest, drop the middle


def result_max_bytes(context_tokens: Optional[int] = None,
                     result_tokens: Optional[int] = None) -> int:
    """Byte budget of one tool result for a model with ``context_tokens``.

    ``result_tokens`` overrides the :data:`RESULT_SHARE` share outright."""
    ctx = int(context_tokens or DEFAULT_CONTEXT_TOKENS)
    tokens = int(result_tokens) if result_tokens else int(ctx * RESULT_SHARE)
    return max(MIN_RESULT_BYTES, tokens * BYTES_PER_TOKEN)


_max_bytes = result_max_bytes()


def configure(context_tokens: Optional[int] = None,
              result_tokens: Optional[int] = None) -> int:
    """Set the process-wide budget (``main`` calls this from the ``mcp``
    config block). Returns the resulting byte budget."""
    global _max_bytes
    _max_bytes = result_max_bytes(context_tokens, result_tokens)
    return _max_bytes


def max_bytes() -> int:
    """The configured byte budget of one tool result."""
    return _max_bytes


def size(obj: Any) -> int:
    """Bytes ``obj`` costs on the wire, serialized the way the bridge does
    (compact, UTF-8, non-ASCII unescaped)."""
    return len(json.dumps(obj, ensure_ascii=False, separators=(",", ":"),
                          default=str).encode("utf-8"))


def _lists(obj: Any, key: str = "", path: tuple = ()) -> Iterable[
        tuple[str, tuple, list]]:
    """Every list inside ``obj`` as (owning key, path, list)."""
    if isinstance(obj, dict):
        for k, v in obj.items():
            yield from _lists(v, str(k), path + (k,))
    elif isinstance(obj, list):
        yield key, path, obj
        for i, v in enumerate(obj):
            yield from _lists(v, key, path + (i,))


def _drop(items: list, need: int, policy: str) -> int:
    """Remove items per ``policy`` until ``need`` bytes are gone or one item
    is left. Returns how many were removed."""
    removed = 0
    freed = 0
    while len(items) > 1 and freed < need:
        if policy == TAIL:
            idx = 0
        elif policy == ENDS:
            # The middle while there is one; of the last two keep the latest.
            idx = len(items) // 2 if len(items) > 2 else 0
        else:
            idx = len(items) - 1
        freed += size(items.pop(idx)) + 1
        removed += 1
    return removed


def _strings(obj: Any) -> Iterable[tuple[Any, Any, str]]:
    """Every string value inside ``obj`` as (container, key/index, value)."""
    if isinstance(obj, dict):
        for k, v in obj.items():
            if isinstance(v, str):
                yield obj, k, v
            else:
                yield from _strings(v)
    elif isinstance(obj, list):
        for i, v in enumerate(obj):
            if isinstance(v, str):
                yield obj, i, v
            else:
                yield from _strings(v)


def _clamp_strings(obj: Any, need: int) -> int:
    """Shorten the longest strings (never below :data:`_MIN_STR_CHARS`) until
    ``need`` bytes are freed. Returns how many strings were shortened."""
    longest = sorted((s for s in _strings(obj) if len(s[2]) > _MIN_STR_CHARS),
                     key=lambda s: len(s[2].encode("utf-8")), reverse=True)
    shortened = 0
    for container, key, value in longest:
        if need <= 0:
            break
        raw = len(value.encode("utf-8"))
        keep = max(_MIN_STR_CHARS, len(value) - need)
        new = value[:keep].rstrip() + _ELLIPSIS
        container[key] = new
        need -= raw - len(new.encode("utf-8"))
        shortened += 1
    return shortened


def trim_note(omitted: dict[str, int], shortened: int = 0) -> str:
    """The sentence the model reads when a result was cut to fit."""
    parts = [f"{n} {key or 'items'}" for key, n in omitted.items() if n]
    if shortened:
        parts.append(f"the end of {shortened} long text field(s)")
    left_out = ", ".join(parts) if parts else "part of the data"
    return ("Trimmed to fit the model's context window: left out "
            f"{left_out}. Say the answer covers only what is shown, and ask a "
            "narrower question (a shorter period, one topic or story, a "
            "smaller limit) for the rest.")


def mark_trimmed(out: dict[str, Any], limit: int,
                 omitted: dict[str, int], shortened: int = 0) -> dict[str, Any]:
    """Add the ``context_trimmed`` marker and append the trim note to any
    ``note`` the tool already set (those notes are load-bearing hints)."""
    out["context_trimmed"] = {"limit_bytes": int(limit),
                              "omitted": {k: n for k, n in omitted.items() if n}}
    if shortened:
        out["context_trimmed"]["shortened_strings"] = shortened
    note = trim_note(omitted, shortened)
    prior = out.get("note")
    out["note"] = f"{prior} {note}" if isinstance(prior, str) and prior else note
    return out


def fit(payload: Any, limit: Optional[int] = None, *,
        keep: Optional[dict[str, str]] = None) -> Any:
    """Return ``payload`` unchanged when it fits ``limit`` bytes, else a trimmed
    copy that does.

    Trimming never cuts JSON. It water-fills: the biggest list sheds whole
    items (from the end its ``keep`` policy marks least important — :data:`HEAD`
    by default, i.e. the list is ranked/newest-first) down toward the next
    biggest, until the payload fits; lists keep at least one item. If that is
    not enough the longest strings are shortened. Chart payloads
    (``image_b64``) are passed through — the bridge lifts the image out of the
    model's context before it is seen.
    """
    limit = max_bytes() if limit is None else int(limit)
    if not isinstance(payload, dict) or "image_b64" in payload:
        return payload
    total = original = size(payload)
    if total <= limit:
        return payload

    out = copy.deepcopy(payload)
    target = max(1, limit - _META_RESERVE)
    keep = keep or {}
    omitted: dict[str, int] = {}
    while total > target:
        found = [(size(lst), key, path, lst)
                 for key, path, lst in _lists(out) if len(lst) > 1]
        if not found:
            break
        found.sort(key=lambda e: e[0], reverse=True)
        big_bytes, key, path, lst = found[0]
        # Runner-up among lists NOT inside the chosen one: a nested list is
        # always smaller than its parent and would stop the fill at once.
        runner = next((b for b, _, p, _l in found[1:]
                       if p[:len(path)] != path), 0)
        need = min(total - target, max(big_bytes - runner, 1))
        removed = _drop(lst, need, keep.get(key, HEAD))
        omitted[key] = omitted.get(key, 0) + removed
        total = size(out)
    shortened = 0
    if total > target:
        shortened = _clamp_strings(out, total - target)
    log.info("result trimmed to %d bytes (from %d): omitted=%s shortened=%d",
             limit, original, omitted, shortened)
    return mark_trimmed(out, limit, omitted, shortened)


def fit_count(build: Callable[[int], dict[str, Any]], count: int,
               limit: Optional[int] = None) -> tuple[int, dict[str, Any]]:
    """Largest ``k <= count`` whose ``build(k)`` fits ``limit`` bytes.

    For results whose rows carry derived fields (counts, notes) or are linked
    (events ↔ relations ↔ episodes): the caller rebuilds a consistent payload
    from ``k`` rows — which ``k`` (newest, best-ranked) is its choice — instead
    of letting :func:`fit` drop rows from each list independently. Binary
    search, so ``build`` runs O(log count) times. Returns ``(k, build(k))``;
    ``k`` is at least 1 when ``count`` is.
    """
    limit = max_bytes() if limit is None else int(limit)
    target = max(1, limit - _META_RESERVE)
    best = build(count)
    if count <= 1 or size(best) <= target:
        return count, best
    lo, hi = 1, count - 1          # build(count) is known not to fit
    best_k, best = 1, build(1)
    while lo <= hi:
        mid = (lo + hi) // 2
        cand = build(mid)
        if size(cand) <= target:
            best_k, best = mid, cand
            lo = mid + 1
        else:
            hi = mid - 1
    return best_k, best


# Tools whose result is consumed by the bridge's alert pump, not pasted into a
# model turn: their rows are LEASED, so dropping one would lose an alert.
_EXEMPT_TOOLS = frozenset({"news_wait_alert", "news_ack_alert"})


def install(mcp: Any, *, exempt: Iterable[str] = _EXEMPT_TOOLS) -> None:
    """Route every tool registered on ``mcp`` from now on through :func:`fit`.

    Wraps the server's ``tool`` decorator, so the query/events/forecast
    modules (registered later, onto the same server) are covered without each
    wrapper remembering to call ``fit``. ``functools.wraps`` keeps the original
    signature and return annotation, which FastMCP reads for the input schema
    and structured output.
    """
    skip = frozenset(exempt)
    original = mcp.tool

    def tool(*args: Any, **kwargs: Any) -> Callable[[Callable], Callable]:
        register = original(*args, **kwargs)

        def decorate(fn: Callable) -> Callable:
            name = kwargs.get("name") or getattr(fn, "__name__", "")
            if name in skip:
                return register(fn)

            @functools.wraps(fn)
            async def budgeted(*a: Any, **kw: Any) -> Any:
                return fit(await fn(*a, **kw))

            return register(budgeted)

        return decorate

    mcp.tool = tool


__all__ = ["BYTES_PER_TOKEN", "DEFAULT_CONTEXT_TOKENS", "ENDS", "HEAD",
           "RESULT_SHARE", "TAIL", "configure", "fit", "fit_count",
           "install", "mark_trimmed", "max_bytes", "result_max_bytes", "size",
           "trim_note"]
