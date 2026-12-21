# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Alerts — subject watches, gating, delivery.

Three deterministic pieces sit between a freshly-recorded English summary (the
summary pipeline's ``on_summary`` hook) and the ``news_wait_alert`` queue the bridge
alert pump long-polls:

* **subject matching** — a threshold check, not a text search. The summarizer
  has already read the whole story, so it scores it against every active watch
  subject in the call it was making anyway
  (``bridge_llm._RELEVANCE_PROMPT`` → ``watch_relevance``), and a watch fires
  when its own ``relevance_min`` (or ``AlertConfig.relevance_min``) is cleared.

  This replaced an LLM-expanded keyword set matched lexically, which failed in
  both directions. It was imprecise: a keyword list flattened into one token bag
  turns every multi-word term into an OR of its parts, so ``"united states"``
  fired on a UN story about "member states" — one live watch on "us Iran conflict
  and related events" matched 106 of 284 archived stories, only 32 of which
  mentioned Iran. And it was inexpressive: "anything that could move oil prices"
  has no keywords at all. Scoring costs nothing, because the matcher used to make
  its own relevance call for every watch the keyword pass missed — 178 of those
  284 summaries — so folding it into the summary call REMOVED calls on a bridge
  that caps sampling at 30/minute.

  A missing or unreadable score means **no subject alert**, never "everything
  matches". That is also what the model-less breaking fallback produces, so with
  no model at all a watcher still gets the deterministic breaking threshold and
  nothing more. Each finding carries the score it fired on, because a model
  verdict — unlike a keyword hit — cannot be reconstructed afterwards.
* **the gate** (:class:`AlertGate`) — one alert per story *development* per
  watch. A rising edge fires once; a re-summary that restates it is deduped; it
  re-fires when the story **escalated** (severity rose or source_count doubled)
  *and* ``cooldown_secs`` has elapsed, or when the matcher finds it now reports
  a **new development** its recipient has not been sent (clustering keeps a
  broad subject's reports in a few long-lived stories, so without this a war
  watch got one alert per story per day). News stories never "clear"
  (they just go quiet), so there is no recovery/hysteresis edge. State persists in ``alert_state`` so a restart doesn't re-page
  a story that already fired.
* **the matcher** (:class:`AlertMatcher`) — the ``on_summary`` callback: it runs
  every active watch (``subject_match``) plus the global breaking threshold
  (``breaking``) through the gate and pushes each surviving finding onto the
  service's alert queue. On top of the per-story gate it enforces two dedupe
  rules the gate structurally cannot: *cross-story* (the fingerprint comparison
  above, for one event that clustering split into several ``story_id``s) and
  *cross-level* — one story reaches one recipient **once**, whether it arrives
  as a breaking broadcast, through one of their watches, or through two of them.
  The gate is keyed on ``(story_id, watch_key)``, so without that second rule a
  watched story that also breaks pages its watcher twice in the same instant,
  and the cross-story pass cannot help because it skips same-``story_id`` rows
  by construction. A broadcast has no recipient list of its own, so the
  exclusion rides the finding as ``exclude_session_ids`` and
  :meth:`~y_news.store.Store.lease_alerts` applies it when the pump leases.

Everything here is a pure function of its inputs (plus the ``alert_state`` and
``alert_fingerprint`` tables) so it is exhaustively unit-testable without a
bridge, a model, or a socket. The only LLM touches are *inputs* to this module,
produced elsewhere: the relevance score the summarizer emits, and the optional
same-event dedupe judge whose prompt lives here but whose sampling call the
matcher makes.
"""

from __future__ import annotations

import json
import logging
from dataclasses import dataclass
from typing import Any, Callable, Optional

from . import pipeline
from .bridge_llm import REPLY_MAX_TOKENS
from .store import SEVERITY_ORDER, Store

log = logging.getLogger("y_news.alerts")

_RANK = {name: i for i, name in enumerate(SEVERITY_ORDER)}

# Generic significance words (the pre-score tier vocabulary) carry no *identity*:
# "war"/"strike" say how bad a story is, not which story it is. They are stripped
# from the dedupe fingerprint's headline bag so two unrelated crises do not read
# as the same event just because both headlines say "strike". A headline made of
# nothing but such words keeps them, since there would be nothing left to compare.
_GENERIC_WORDS = frozenset().union(*pipeline.TIER_WORDS.values())

def severity_rank(severity: Optional[str]) -> int:
    return _RANK.get(str(severity or "info").lower(), 0)


# -- subject matching ----------------------------------------------------

@dataclass(frozen=True)
class Fingerprint:
    """The identity signals two alerts are compared by for cross-story dedupe.

    Kept as three *separate* token bags so paraphrase noise in one cannot dilute
    the others (the flaw of the old single merged Jaccard):

    * ``entities`` — the story's normalized entity tokens (who / where). The
      strongest, most language-stable identity signal; the same set clustering
      keys on.
    * ``headline`` — the headline's *specific* (non-generic) tokens: what
      happened, minus the severity vocabulary ("war"/"strike"/"killed") that
      every crisis headline shares. Falls back to the raw headline tokens when a
      headline is nothing but generic words.
    * ``topics`` — the gate's topic labels, a coarse same-event corroborator.

    Deliberately excludes the free-text summary (the most paraphrase-heavy field)
    so the match is about *which event*, not how an outlet worded it."""

    entities: frozenset[str]
    headline: frozenset[str]
    topics: frozenset[str]

    def is_empty(self) -> bool:
        return not (self.entities or self.headline or self.topics)


def _token_bag(value: Any) -> set[str]:
    """Tokenize a str / JSON-string / iterable of terms into one token set."""
    tokens: set[str] = set()
    if isinstance(value, str):
        try:
            decoded = json.loads(value)
        except (json.JSONDecodeError, ValueError):
            decoded = None
        value = decoded if isinstance(decoded, list) else [value]
    for item in value or ():
        tokens |= pipeline.tokenize(str(item))
    return tokens


def alert_fingerprint(*, headline: Optional[str], entities: Any = None,
                      topics: Any = None) -> Fingerprint:
    """Build the three-part :class:`Fingerprint` for a story about to alert."""
    raw_headline = pipeline.tokenize(headline)
    specific = raw_headline - _GENERIC_WORDS
    return Fingerprint(
        entities=frozenset(_token_bag(entities)),
        headline=frozenset(specific or raw_headline),
        topics=frozenset(_token_bag(topics)))


def fingerprint_duplicate(a: Fingerprint, b: Fingerprint,
                          cfg: "AlertConfig") -> bool:
    """True if two stories are near-certainly the *same event*.

    Entity overlap is the necessary prior — two stories about different actors
    are never merged, however similarly worded — and is then confirmed by either
    specific-headline containment ("what happened") or topic overlap. When
    neither story carries entities (CJK headlines, or an item the gate left
    untagged) there is no prior to lean on, so a single stronger headline-only
    bar governs. Thresholds live in ``cfg``; the caller has already checked the
    master ``dedup_similarity > 0`` enable and the time window.

    The prior is measured two ways because entity bags are not comparable in
    size: clustering keeps merging items into a story, so one side's bag can be
    half again as large as the other's and symmetric Jaccard sinks below the bar
    on a pair that is plainly the same event. A containment (overlap-coefficient)
    prior catches exactly that asymmetry — but, being the weaker evidence, it may
    only be confirmed by the *stronger* headline bar, never by topic overlap.
    Two stories that merely share actors and a topic label therefore still fire
    separately, which is the behaviour the topic path is there to preserve."""
    hdr_c = pipeline.containment(set(a.headline), set(b.headline))
    if not a.entities and not b.entities:
        return hdr_c >= cfg.dedup_headline_fallback
    ent_j = pipeline.jaccard(set(a.entities), set(b.entities))
    if ent_j >= cfg.dedup_similarity:
        top_j = pipeline.jaccard(set(a.topics), set(b.topics))
        return (hdr_c >= cfg.dedup_headline_containment
                or top_j >= cfg.dedup_topic_similarity)
    ent_c = pipeline.containment(set(a.entities), set(b.entities))
    if ent_c >= cfg.dedup_entity_containment > 0:
        return hdr_c >= cfg.dedup_headline_fallback
    return False


# -- semantic same-event judge (the sampling call is in AlertMatcher) -----

SAME_EVENT_SYSTEM = (
    "You decide whether a NEW news story reports the SAME underlying event as "
    "any of several EARLIER stories, so a duplicate alert can be suppressed. The "
    "stories may use different wording, come from different outlets, or be "
    "translated out of different languages. Reply with ONLY a compact JSON "
    "object, no prose, no code fence: {\"same_as\": [...]} — the indices of the "
    "earlier stories that report the same specific event (same incident, same "
    "place, roughly the same time). Use [] when the new story is a distinct "
    "development, even if it shares the same people, places, or topic. When "
    "unsure, answer [] — letting a possible duplicate through is far better than "
    "hiding a genuinely new development."
)


def same_event_input(*, headline: Optional[str], summary: Optional[str],
                     candidates: list[str]) -> str:
    """The user-message body for the new-vs-earlier same-event judge call."""
    lines = [f"new story: {headline or ''}"]
    if summary and summary != headline:
        lines.append(f"new details: {str(summary)[:400]}")
    lines.append("earlier stories:")
    lines.extend(f"{i}: {c}" for i, c in enumerate(candidates))
    return "\n".join(lines)


def parse_same_event(text: Optional[str], n: int) -> list[int]:
    """Parse ``{"same_as": [...]}`` into valid candidate indices (deduped,
    order-stable, in ``[0, n)``). Accepts ints or numeric strings, mirroring
    :func:`parse_relevance`. Anything unparseable yields ``[]`` — an unreadable
    verdict must never suppress an alert."""
    if not text or n <= 0:
        return []
    start, end = text.find("{"), text.rfind("}")
    if start == -1 or end <= start:
        return []
    try:
        data = json.loads(text[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return []
    if not isinstance(data, dict):
        return []
    out: list[int] = []
    for item in data.get("same_as") or []:
        if isinstance(item, bool):
            continue
        idx: Optional[int] = None
        if isinstance(item, int):
            idx = item
        elif isinstance(item, str) and item.strip().isdigit():
            idx = int(item.strip())
        if idx is not None and 0 <= idx < n and idx not in out:
            out.append(idx)
    return out


# -- the gate ------------------------------------------------------------

@dataclass
class AlertConfig:
    """Gating + breaking-threshold knobs (mirrors config.json ``alerts``)."""

    cooldown_secs: int = 1800
    breaking_min_sources: int = 3
    breaking_min_severity: str = "warning"
    # when True, breaking + gate-escalation use ``source_group_count``
    # (distinct publishers) instead of raw feed ``source_count``. Default
    # False preserves the original behaviour until the operator flips it.
    use_source_groups: bool = False
    # Cross-story content dedupe: the same event is often re-released by many
    # outlets (or the same one) and clustering sometimes splits it into distinct
    # story_ids — each of which would page once. Before firing, a story whose
    # fingerprint is near-certainly the same event as an alert already fired for
    # the same watch within ``dedup_window_secs`` is suppressed.
    #
    # The match is two-signal (see :func:`fingerprint_duplicate`), NOT one merged
    # Jaccard: reworded headlines used to dilute the entity-identity signal below
    # a single combined threshold, so paraphrased duplicates slipped through.
    # Entity overlap (``dedup_similarity``, the who/where prior) is confirmed by
    # either specific-headline containment (``dedup_headline_containment``, the
    # what-happened signal, robust to terse-vs-verbose reprints) or topic overlap
    # (``dedup_topic_similarity``). Stories with no entities on either side fall
    # back to a stronger headline-only bar (``dedup_headline_fallback``).
    # ``dedup_similarity <= 0`` disables cross-story dedupe entirely.
    dedup_similarity: float = 0.5             # entity-Jaccard prior (0 disables)
    # Second, weaker entity prior for the asymmetric case Jaccard cannot see: a
    # cluster that has absorbed an unrelated item carries a much LARGER entity
    # bag than the reprint of the same event, so the union in the denominator
    # drags Jaccard under the bar even though one bag nearly contains the other
    # ("Trump signs sweeping Russia sanctions over Ukraine war" vs "Trump signs
    # sweeping US sanctions bill targeting Russia": entity-Jaccard 0.35, entity
    # containment 0.67). Overlap coefficient >= this admits the pair, but only
    # the *stronger* headline bar (``dedup_headline_fallback``) may then confirm
    # it — the coarse topic path is not allowed to merge on a weak prior.
    dedup_entity_containment: float = 0.6
    dedup_headline_containment: float = 0.4   # confirming headline overlap
    # OR confirming topic overlap — the coarsest signal; can fuse two distinct
    # same-actor/same-topic events. Set > 1.0 to disable the topic path (Jaccard
    # never exceeds 1.0) while keeping entity+headline dedupe.
    dedup_topic_similarity: float = 0.5
    dedup_headline_fallback: float = 0.6      # no-entity stories: headline-only
    # Tightened from 24 h: with entity-weighted matching a wide window would fuse
    # distinct same-actor events (a new Tehran strike a day after the last one).
    # Clustering-split reprints of one event land within a couple of hours.
    dedup_window_secs: int = 21600  # 6 h
    # Semantic backstop for the lexically-unreachable case: two headlines can
    # describe ONE event while sharing no specific noun — a full rewording, or
    # the same wire translated out of two different source languages (all
    # headlines are stored in English, but distinct English phrasings still miss
    # token-overlap). When ``dedup_judge`` is on AND a Sampler is available, a
    # candidate that shares an entity/headline token with a prior alert but
    # failed the lexical test above is put to ONE cheap "same event?" model call
    # before it fires. Conservative by construction: an unavailable, erroring, or
    # unsure judge lets the alert through — a duplicate is cheaper than a missed
    # development. ``dedup_judge_max_candidates`` caps how many recent alerts a
    # single judge call weighs (bounds the prompt + keeps the call cheap).
    dedup_judge: bool = False
    dedup_judge_max_candidates: int = 6
    # Default relevance floor a story must clear to alert a watch, on the
    # summarizer's 0-1 scale (``bridge_llm._RELEVANCE_PROMPT``): 1.0 directly
    # about the subject, 0.7 a development in it, 0.5 a knock-on effect worth
    # knowing about, 0.2 a passing mention or the same country on an unrelated
    # matter.
    #
    # It sat at 0.6 first and was measurably too tight: 5 alerts out of 106
    # summaries in a day, against 37% under the keyword matcher it replaced.
    # 0.45 — the line the 0.2 band draws — was still too tight in the wild,
    # because a model that is unsure answers in the undefined 0.3-0.4 gap
    # rather than committing to 0.5. 0.35 admits that gap deliberately: a
    # missed development cannot be recovered, an extra alert can be ignored.
    # A watch may override it with its own ``relevance_min``, which is the
    # single dial for "too chatty" / "too quiet" — no prompt edit, no redeploy.
    relevance_min: float = 0.35
    # A watched story that already alerted re-fires for a NEW DEVELOPMENT, not
    # only on escalation. Clustering keys on shared entities over 48 h, so for
    # a broad subject ("Ukraine Russia war") most of a day's reports land in a
    # handful of long-lived stories — and one alert per story per watch then
    # meant one alert per story for the whole day, whatever else happened in
    # it. A re-summary counts as new when its headline is mostly words the
    # recipient has not yet been sent for this story (specific-token overlap
    # with everything already delivered below ``dedup_headline_containment``)
    # and, when the judge is on, the model does not call it the same event as
    # one of those earlier headlines. ``development_min_secs`` spaces re-fires
    # of one story so a busy thread cannot page more than once per interval.
    development_refire: bool = True
    development_min_secs: int = 900
    # Whether the global breaking threshold produces broadcast findings at all.
    # main.py sets it from ``alerts.breaking_scope`` ("off" → False), so a
    # service where nobody subscribed to broadcasts does not queue them — and a
    # broadcast nobody received cannot suppress a watcher's own match through
    # the cross-level rule.
    breaking: bool = True


class AlertGate:
    """One alert per story per watch — see the module docstring.

    Keyed by ``(story_id, watch_key)`` where ``watch_key`` is ``"w:<watch_id>"``
    for a subject match or ``"global"`` for a breaking alert. Persists every
    decision to ``alert_state`` (the store is the single source of truth, so the
    gate is restart-safe and has no in-memory state of its own)."""

    def __init__(self, store: Store, cfg: Optional[AlertConfig] = None):
        self.store = store
        self.cfg = cfg or AlertConfig()

    def should_fire(self, story_id: str, watch_key: str, *, severity: str,
                    source_count: int, now: int) -> bool:
        """Decide + persist whether this story fires for this key right now."""
        state = self._next_fire_state(
            story_id, watch_key, severity=severity,
            source_count=source_count, now=now)
        if state is None:
            return False
        self.store.upsert_alert_state(**state)
        return True

    def fire(self, story_id: str, watch_key: str, *, severity: str,
             source_count: int, now: int, finding: Finding,
             push: PushFn, new_development: bool = False) -> bool:
        """Persist the finding before committing its gate high-water mark.

        This ordering makes the delivery boundary at-least-once and loss-safe:
        if outbox persistence fails, the gate remains eligible; if the process
        dies after the outbox write, the stable alert id makes the retry an
        idempotent insert. ``new_development`` (the matcher's verdict that the
        story now reports something its recipient has not been sent) opens a
        re-fire that does not need an escalation.
        """
        state = self._next_fire_state(
            story_id, watch_key, severity=severity,
            source_count=source_count, now=now,
            new_development=new_development)
        if state is None:
            return False
        finding["id"] = f"{story_id}:{watch_key}:{state['fire_count']}"
        push(finding)
        self.store.upsert_alert_state(**state)
        return True

    def _next_fire_state(self, story_id: str, watch_key: str, *,
                         severity: str, source_count: int, now: int,
                         new_development: bool = False
                         ) -> Optional[dict[str, Any]]:
        """Return the next persisted gate row, or None for a deduped episode."""
        st = self.store.get_alert_state(story_id, watch_key)
        if st is None:
            # Rising edge: fire once and record the episode baseline.
            return {
                "story_id": story_id, "watch_key": watch_key,
                "first_fired_ts": now, "last_fired_ts": now,
                "last_severity": severity,
                "last_source_count": int(source_count), "fire_count": 1,
            }

        last_fired = st["last_fired_ts"] or now
        prev_sev = st["last_severity"] or "info"
        prev_sc = st["last_source_count"] or 0
        escalated = (severity_rank(severity) > severity_rank(prev_sev)
                     or (prev_sc > 0 and source_count >= 2 * prev_sc))
        refire = (escalated and now - last_fired >= self.cfg.cooldown_secs) or (
            new_development
            and now - last_fired >= self.cfg.development_min_secs)
        if refire:
            # A materially worse or genuinely new, spaced-out development
            # re-pages once and resets the baseline to the new high-water mark.
            return {
                "story_id": story_id, "watch_key": watch_key,
                "first_fired_ts": st["first_fired_ts"],
                "last_fired_ts": now, "last_severity": severity,
                "last_source_count": int(source_count),
                "fire_count": (st["fire_count"] or 0) + 1,
            }
        # Dedupe: leave the fire baseline intact so escalation is always measured
        # against the last *fire*, not the last time we merely saw the story.
        return None


# -- the matcher: the on_summary hook -----------------------------------

# A pushed alert (see mcp_server.NewsAlert). One narratable English `summary`
# line plus provenance so the pump/Analyst can cite it.
Finding = dict[str, Any]

PushFn = Callable[[Finding], None]


class AlertMatcher:
    """Turn each recorded summary into gated alert findings (the ``on_summary``
    callback wired into the :class:`~y_news.bridge_llm.SamplingDispatcher`).

    Runs on the shared event loop (the dispatcher awaits the hook), so ``push``
    — the service's ``push_alert`` — is called with correct loop affinity and
    the store reads use the loop-thread connection. ``sampler`` (the shared
    :class:`~y_news.bridge_llm.Sampler`, optional) powers the contextual
    relevance backstop; without one matching is deterministic-only."""

    def __init__(self, store: Store, gate: AlertGate, cfg: AlertConfig,
                 push: PushFn, *, clock: Callable[[], float],
                 sampler: Optional[Any] = None):
        self._store = store
        self._gate = gate
        self._cfg = cfg
        self._push = push
        self._clock = clock
        self._sampler = sampler

    async def on_summary(self, summary: dict[str, Any]) -> list[Finding]:
        """Match a freshly-written summary against every watch + the breaking
        threshold; push (and return) the findings that survive the gate."""
        now = int(self._clock())
        story_id = str(summary.get("story_id") or "")
        if not story_id:
            return []
        severity = str(summary.get("severity") or "info").lower()
        feed_count = int(summary.get("source_count") or 0)
        group_count = int(summary.get("source_group_count") or 0)
        # optional publisher-group corroboration for breaking/escalation.
        # Fall back to feed_count when group_count is absent (older payloads /
        # tests) so enabling the flag without a catalog is a no-op, not a mute.
        corr_count = (group_count if (self._cfg.use_source_groups
                                      and group_count > 0)
                      else feed_count)
        # Identity fingerprint for cross-story dedupe (computed once per summary).
        fingerprint = alert_fingerprint(
            headline=summary.get("headline"), entities=summary.get("entities"),
            topics=summary.get("topics"))

        # subject_match — the summarizer already scored this story against every
        # active subject (bridge_llm._RELEVANCE_PROMPT), so matching is a
        # threshold check. A watch fires when its own `relevance_min` (or the
        # config default) is cleared.
        #
        # An absent/empty map means the model said nothing usable — no subject
        # alerts this pass, not "everything matches". That is also what the
        # model-less breaking fallback produces, so with no model at all a
        # watcher still gets the deterministic breaking threshold and nothing
        # more. The score rides the finding for the audit trail, since a model
        # verdict is not reconstructible after the fact the way a keyword hit
        # was.
        relevance = summary.get("watch_relevance") or {}
        matched: list[tuple[dict[str, Any], float]] = []
        # One INFO line per summary recording what every eligible watch scored.
        # Tuning the floor is otherwise blind guesswork: a watch that never
        # alerts looks identical whether the model scored it 0.4 every time (so
        # the floor is too high) or never scored it at all (so the prompt is
        # not eliciting a verdict), and those need opposite fixes.
        verdicts: list[str] = []
        for watch in self._store.list_watches(now=now):
            if severity_rank(severity) < severity_rank(
                    watch.get("severity_min")):
                continue
            subject = str(watch.get("subject") or "")
            floor = watch.get("relevance_min")
            floor = self._cfg.relevance_min if floor is None else float(floor)
            score = relevance.get(subject.casefold())
            if score is None:
                verdicts.append(f"{subject!r} not scored")
                continue
            if float(score) < floor:
                verdicts.append(f"{subject!r} {float(score):.2f} < {floor:.2f}")
                continue
            verdicts.append(f"{subject!r} {float(score):.2f} FIRED")
            matched.append((watch, float(score)))
        if verdicts:
            log.info("relevance %s: %s", story_id, "; ".join(verdicts))

        headline_en = summary.get("headline")
        summary_text = summary.get("summary")

        # Cross-LEVEL state for this story: which alert keys already fired for
        # it, and who received them. The per-story gate is keyed on
        # (story_id, watch_key), so it happily fires the same story once per
        # watch AND once globally; cross-story dedupe can't see it either
        # because it skips same-id rows by construction. Without this, a watched
        # story that also crosses the breaking threshold pages its watcher twice
        # in the same instant — the commonest duplicate of all.
        prior_keys: set[str] = set()
        reached: set[str] = set()      # sessions that already have this story
        broadcast_ts = 0               # when a breaking copy last went out
        for key, sid, fired in self._store.story_alert_scopes(
                story_id, since_ts=now - self._cfg.dedup_window_secs):
            prior_keys.add(key)
            if sid:
                reached.add(sid)
            else:
                broadcast_ts = max(broadcast_ts, fired)

        findings: list[Finding] = []
        for watch, score in matched:
            watch_key = f"w:{watch['watch_id']}"
            session_id = watch.get("session_id")
            # Already delivered to this recipient — by this watch's own earlier
            # fire, by the breaking broadcast, or by another of their watches.
            # A broadcast that went out BEFORE this watch existed never reached
            # its owner (a broadcast's audience is resolved at lease time and,
            # by default, only covers sessions that already held a watch), so
            # it must not suppress their first match.
            created = watch.get("created_at")
            had_broadcast = broadcast_ts > 0 and (
                created is None or broadcast_ts >= int(created))
            own_episode = (watch_key in prior_keys or self._store.get_alert_state(
                story_id, watch_key) is not None)
            delivered, delivered_heads = self._store.story_delivered_headlines(
                story_id, session_id=session_id, since_ts=0,
                broadcast_since_ts=int(created or 0))
            already = (own_episode or had_broadcast or bool(delivered)
                       or bool(session_id and session_id in reached))
            # A story that already reached this recipient pages again only for
            # a development they have not been sent. Its own episode still goes
            # to the gate either way, which owns escalation re-fires; any other
            # key has nothing new to say and is the cross-level duplicate.
            new_development = already and await self._new_development(
                story_id, watch_key, fingerprint, delivered, delivered_heads,
                headline=headline_en, summary=summary_text)
            if already and not new_development and not own_episode:
                log.info("alert deduped across levels: %s already reached %s "
                         "(key=%s, via=%s)", story_id,
                         session_id or "?", watch_key,
                         "broadcast" if had_broadcast else "another watch")
                continue
            if self._content_dup(session_id, watch_key, story_id,
                                  fingerprint, now):
                continue
            if await self._semantic_dup(
                    session_id, watch_key, story_id, fingerprint, now,
                    headline=headline_en, summary=summary_text):
                continue
            finding = self._finding(
                summary, now, kind="subject_match", watch=watch,
                relevance=score)
            if self._gate.fire(
                    story_id, watch_key, severity=severity,
                    source_count=corr_count, now=now, finding=finding,
                    push=self._push, new_development=new_development):
                self._store.record_alert_fingerprint(
                    watch_key, story_id, fingerprint, now,
                    headline_en=headline_en, session_id=session_id)
                findings.append(finding)
                prior_keys.add(watch_key)
                if session_id:
                    reached.add(session_id)

        # breaking — global threshold, once per story. A breaking alert is a
        # broadcast (session_id None): it may only dedupe against other
        # broadcasts, since it reaches users who never saw another session's
        # watch match.
        if (self._cfg.breaking
                and severity_rank(severity)
                >= severity_rank(self._cfg.breaking_min_severity)
                and corr_count >= self._cfg.breaking_min_sources
                and not self._content_dup(None, "global", story_id,
                                          fingerprint, now)
                and not await self._semantic_dup(
                    None, "global", story_id, fingerprint, now,
                    headline=headline_en, summary=summary_text)):
            finding = self._finding(summary, now, kind="breaking")
            # The other half of the cross-level rule: whoever just got this
            # story as a subject match must not also get the broadcast copy.
            # A broadcast has no recipient list of its own — the pump resolves
            # one at lease time — so the exclusion rides the finding and
            # ``Store.lease_alerts`` subtracts it there.
            if reached:
                finding["exclude_session_ids"] = sorted(reached)
            if self._gate.fire(
                    story_id, "global", severity=severity,
                    source_count=corr_count, now=now, finding=finding,
                    push=self._push):
                self._store.record_alert_fingerprint(
                    "global", story_id, fingerprint, now,
                    headline_en=headline_en, session_id=None)
                findings.append(finding)
        return findings

    def _recent_fingerprints(self, session_id: Optional[str], story_id: str,
                             now: int
                             ) -> list[tuple[str, Fingerprint, Optional[str]]]:
        """The other stories' fingerprints (+ English headline) that reached this
        *recipient* inside the dedupe window — a session's own alerts plus every
        broadcast it receives (``session_id`` None → broadcasts only). Scoping by
        recipient rather than by watch key is what makes dedupe level-agnostic:
        the same news is caught whether the earlier alert was a breaking
        broadcast or a subject match. Shared by the lexical and semantic
        dedupers so the store is read once per firing."""
        since = now - self._cfg.dedup_window_secs
        out: list[tuple[str, Fingerprint, Optional[str]]] = []
        for other_id, bags, other_headline in \
                self._store.recent_alert_fingerprints(
                    session_id=session_id, since_ts=since):
            if other_id == story_id:
                continue
            out.append((other_id, Fingerprint(
                entities=frozenset(bags["entities"]),
                headline=frozenset(bags["headline"]),
                topics=frozenset(bags["topics"])), other_headline))
        return out

    def _content_dup(self, session_id: Optional[str], watch_key: str,
                     story_id: str, fingerprint: Fingerprint, now: int) -> bool:
        """True if a *different* story that is near-certainly the same event
        already reached this recipient inside the dedupe window — the cross-story
        suppressor the per-story gate can't provide. Disabled by
        ``dedup_similarity <= 0`` or an empty fingerprint (nothing to compare)."""
        if self._cfg.dedup_similarity <= 0 or fingerprint.is_empty():
            return False
        for other_id, other_fp, _ in self._recent_fingerprints(
                session_id, story_id, now):
            if fingerprint_duplicate(fingerprint, other_fp, self._cfg):
                log.info("alert deduped: %s ~ %s (key=%s)",
                         story_id, other_id, watch_key)
                return True
        return False

    async def _semantic_dup(self, session_id: Optional[str], watch_key: str,
                            story_id: str, fingerprint: Fingerprint, now: int, *,
                            headline: Optional[str],
                            summary: Optional[str]) -> bool:
        """The same-event judge: the lexically-unreachable backstop.

        Only reached when :meth:`_content_dup` already said 'not a duplicate'.
        Gathers the recent alerts this recipient received that share an
        entity/headline token with the new story (a weak identity prior — never
        the whole feed) yet failed the lexical test, and asks the model ONE
        'same event?' question. A hit suppresses the alert. Disabled without
        ``dedup_judge``, a sampler, a usable headline, or a non-empty
        fingerprint; any failure or unsure verdict returns False so the alert
        fires (duplicate > miss)."""
        if (not self._cfg.dedup_judge or self._sampler is None
                or not headline or fingerprint.is_empty()):
            return False
        try:
            if not self._sampler.available():
                return False
            # Weak prior: only stories that plausibly overlap (share a who/where
            # or specific-event token) are worth a model call — and only rows
            # that carry a readable English headline (legacy rows can't be
            # judged). Newest first, capped, so the prompt stays cheap.
            candidates: list[tuple[str, str]] = []
            for other_id, other_fp, other_headline in reversed(
                    self._recent_fingerprints(session_id, story_id, now)):
                if not other_headline:
                    continue
                if not ((fingerprint.entities & other_fp.entities)
                        or (fingerprint.headline & other_fp.headline)):
                    continue
                candidates.append((other_id, other_headline))
                if len(candidates) >= self._cfg.dedup_judge_max_candidates:
                    break
            if not candidates:
                return False
            text = await self._sampler.sample(
                system=SAME_EVENT_SYSTEM,
                user=same_event_input(
                    headline=headline, summary=summary,
                    candidates=[c[1] for c in candidates]),
                max_tokens=REPLY_MAX_TOKENS, temperature=0.0)
            dup = parse_same_event(text, len(candidates))
            if dup:
                log.info("alert deduped by judge: %s ~ %s (key=%s)",
                         story_id, candidates[dup[0]][0], watch_key)
                return True
            return False
        except Exception:  # a bad judge call must never break alerting
            log.exception("same-event judge failed")
            return False

    async def _new_development(self, story_id: str, watch_key: str,
                               fingerprint: Fingerprint, delivered: set[str],
                               delivered_heads: list[str], *,
                               headline: Optional[str],
                               summary: Optional[str]) -> bool:
        """True if a re-summarized story now reports something its recipient
        has not been sent (see ``AlertConfig.development_refire``).

        Lexical first: a headline whose specific tokens are mostly already in
        what was delivered for this story is the same development reworded.
        Only a headline that clears that goes to the same-event judge, against
        the earlier headlines of this one story. Unlike the cross-story judge
        this fails CLOSED — nothing to compare, an unreadable headline, or a
        judge call that errors all mean "not new": the story already reached
        this recipient, so the cost of a wrong guess here is a duplicate, not a
        missed story."""
        if not self._cfg.development_refire or not fingerprint.headline:
            return False
        if not delivered:
            return False
        overlap = pipeline.containment(set(fingerprint.headline), delivered)
        if overlap >= self._cfg.dedup_headline_containment:
            log.info("same development: %s overlap %.2f (key=%s)",
                     story_id, overlap, watch_key)
            return False
        if (self._cfg.dedup_judge and self._sampler is not None and headline
                and delivered_heads):
            try:
                if self._sampler.available():
                    heads = delivered_heads[:self._cfg.dedup_judge_max_candidates]
                    text = await self._sampler.sample(
                        system=SAME_EVENT_SYSTEM,
                        user=same_event_input(headline=headline,
                                              summary=summary,
                                              candidates=heads),
                        max_tokens=REPLY_MAX_TOKENS, temperature=0.0)
                    if parse_same_event(text, len(heads)):
                        log.info("same development by judge: %s %r (key=%s)",
                                 story_id, headline, watch_key)
                        return False
            except Exception:
                log.exception("development judge failed")
                return False
        log.info("new development: %s overlap %.2f %r (key=%s)",
                 story_id, overlap, headline, watch_key)
        return True

    def _finding(self, summary: dict[str, Any], now: int, *, kind: str,
                 watch: Optional[dict[str, Any]] = None,
                 relevance: Optional[float] = None) -> Finding:
        story_id = summary["story_id"]
        watch_key = f"w:{watch['watch_id']}" if watch else "global"
        return {
            "id": f"{story_id}:{watch_key}:{now}",
            "severity": summary.get("severity") or "info",
            # The one line the Analyst narrates from (falls back to the headline).
            "summary": summary.get("summary") or summary.get("headline") or "",
            "headline": summary.get("headline"),
            "story_id": story_id,
            "kind": kind,                                     # subject_match|breaking
            "matched_subject": watch.get("subject") if watch else None,
            # The model's 0-1 relevance verdict for that subject — the audit
            # trail for why this watch fired (a keyword hit used to be
            # self-evident; a model judgement is not). None for `breaking`.
            "relevance": relevance,
            # The watch owner's Y session (informational; the pump decides
            # which subscribed sessions receive the alert).
            "session_id": watch.get("session_id") if watch else None,
            "sources": summary.get("sources") or [],
            "source_count": int(summary.get("source_count") or 0),
            "source_group_count": int(summary.get("source_group_count") or 0),
            # The citable article ({title, source, url}) + its bare url; the
            # pump appends these to the narrated alert verbatim.
            "article": summary.get("article"),
            "url": summary.get("url"),
            "ts": now,
        }


__all__ = [
    "AlertConfig", "AlertGate", "AlertMatcher", "Fingerprint",
    "SAME_EVENT_SYSTEM", "alert_fingerprint", "fingerprint_duplicate",
    "parse_same_event", "same_event_input", "severity_rank",
]
