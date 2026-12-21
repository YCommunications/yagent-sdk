# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Subject profiles — what the user's watch phrase actually *means*.

A watch subject is three or four words the user typed once ("developments in US
Iran war"). Everything downstream then has to recognise a story about it from
copy that shares none of those words — "Tehran says it will resume enrichment",
"CENTCOM moves a carrier group to the Gulf" — and two successive designs failed
at it from opposite ends:

* the **keyword matcher** expanded the phrase into a flat token bag and matched
  lexically, so ``"united states"`` fired on "member states" and nothing without
  a literal word hit ever fired at all;
* the **summarizer relevance score** that replaced it judges by meaning, but it
  only ever sees the bare phrase, and only for stories that already survived a
  subject-blind significance pre-score and gate. A story directly about the
  subject that no other outlet ran in the last hour is dropped before any model
  reads it, and a small model handed "0: us Iran conflict" alongside a summary
  and an events array routinely omits the ``watches`` key entirely — which is
  read as "no subject alerts" and the watch goes permanently silent.

A **profile** is one cheap LLM paraphrase of the subject, computed once and
cached (persisted in ``subject_profile``, refreshed on a TTL), that fixes both
ends without adding a per-story call:

* ``paraphrase`` + ``aspects`` + ``exclusions`` are rendered into the numbered
  subject list the summarizer scores against, so the model judges against a
  described subject instead of a bare phrase;
* ``terms`` — the concrete proper nouns and vocabulary a story about the
  subject carries — give the LLM-free stages a subject-aware escape hatch:
  an article whose text hits them is kept even when the generic pre-score or
  the newsroom-significance gate would discard it, and is the trigger for the
  dedicated relevance call that backstops a summary reply with no ``watches``.

Terms are deliberately *not* a matcher. A hit never fires an alert by itself —
it only buys the story a look from the model, which still has to score it above
the watch's floor. That is why the generic severity vocabulary ("war", "strike",
"missile") is stripped from the bag: those words say how bad a story is, not
which subject it belongs to, and keeping them would rescue every crisis on
earth into the queue.
"""

from __future__ import annotations

import json
import logging
import time
from dataclasses import dataclass
from typing import Any, Callable, Iterable, Optional

from . import pipeline

log = logging.getLogger("y_news.subjects")

# Severity vocabulary carries no subject identity — see the module docstring.
_GENERIC_TERMS = frozenset().union(*pipeline.TIER_WORDS.values())

PROFILE_SYSTEM = (
    "You expand a news alert subject into a recognition profile. The user typed "
    "one short phrase; your job is to state what it MEANS, so a newsroom can "
    "recognise a story about it even when the story uses none of the user's "
    "words. Reply with ONLY a compact JSON object, no prose, no code fence, "
    "with keys: "
    "paraphrase (ONE English sentence restating what the user wants to be told "
    "about), "
    "aspects (3-6 short English phrases naming the kinds of development that "
    "count: moves by each party, negotiations, allies and proxies, economic or "
    "market consequences), "
    "terms (10-25 single English words or proper nouns that a story on this "
    "subject is likely to contain — the countries, leaders, cities, armed "
    "groups, agencies, installations and vocabulary specific to it; NOT generic "
    "news words like news, report, official, government), "
    "exclusions (0-4 short phrases naming things that share the subject's words "
    "but are NOT what the user means). "
    "For \"developments in US Iran war\": paraphrase \"Military, diplomatic and "
    "economic developments in the armed confrontation between the United States "
    "and Iran.\"; aspects [\"US or Israeli strikes on Iranian targets\", "
    "\"Iranian retaliation and missile or drone launches\", \"attacks by "
    "Iran-aligned groups in Iraq, Yemen or Lebanon\", \"nuclear talks, "
    "enrichment and IAEA findings\", \"sanctions and oil or shipping effects\", "
    "\"US force posture in the Gulf\"]; terms [\"iran\", \"iranian\", "
    "\"tehran\", \"washington\", \"pentagon\", \"centcom\", \"irgc\", "
    "\"khamenei\", \"hormuz\", \"isfahan\", \"natanz\", \"fordow\", "
    "\"houthi\", \"hezbollah\", \"enrichment\", \"iaea\", \"sanctions\", "
    "\"gulf\"]; exclusions [\"Iranian sport, cinema or cultural news\", "
    "\"routine US domestic politics unrelated to Iran\"]. "
    "Write everything in English whatever language the subject is in. Never "
    "invent a connection the subject does not imply."
)

# How much of a profile is rendered into the per-story subject list. The
# summary prompt already carries a dozen headlines, an events instruction and
# the scoring scale; an unbounded profile per subject pushes a small model's
# attention off the story it is supposed to be summarizing.
_MAX_PROMPT_ASPECTS = 5
_MAX_PROMPT_CHARS = 320


@dataclass(frozen=True)
class SubjectProfile:
    """One subject's cached expansion. ``terms`` is already tokenized."""

    subject: str
    paraphrase: str
    aspects: tuple[str, ...]
    exclusions: tuple[str, ...]
    terms: frozenset[str]
    updated_at: int

    @property
    def key(self) -> str:
        return subject_key(self.subject)

    def prompt_text(self) -> str:
        """The subject as the summarizer should see it: phrase, then meaning."""
        text = self.subject
        if self.paraphrase:
            text += f" — {self.paraphrase.rstrip('.')}."
        if self.aspects:
            text += (" Counts: "
                     + "; ".join(self.aspects[:_MAX_PROMPT_ASPECTS]) + ".")
        if self.exclusions:
            text += " Not: " + "; ".join(self.exclusions[:2]) + "."
        text = " ".join(text.split())
        return text if len(text) <= _MAX_PROMPT_CHARS else (
            text[:_MAX_PROMPT_CHARS - 1].rstrip() + "…")


def subject_key(subject: Any) -> str:
    return str(subject or "").strip().casefold()


def profile_input(subject: str) -> str:
    return f"alert subject: {subject}"


def normalize_terms(terms: Iterable[Any], *, max_terms: int) -> list[str]:
    """Tokenize the model's term list into identifying, non-generic tokens.

    Multi-word terms are split by the shared tokenizer (so "Strait of Hormuz"
    contributes ``hormuz``), the severity vocabulary is dropped, and the result
    is bounded so one verbose reply cannot widen a subject indefinitely."""
    out: list[str] = []
    seen: set[str] = set()
    for term in terms or ():
        for tok in sorted(pipeline.tokenize(str(term))):
            if tok in seen or tok in _GENERIC_TERMS:
                continue
            seen.add(tok)
            out.append(tok)
            if len(out) >= max_terms:
                return out
    return out


def parse_profile(subject: str, text: Optional[str], *,
                  max_terms: int = 24,
                  now: Optional[int] = None) -> Optional[SubjectProfile]:
    """Decode a profile reply, or None when nothing usable came back.

    A profile with no ``terms`` is still worth keeping — the paraphrase alone
    improves the relevance prompt — but an unreadable reply must yield None so
    the caller retries on the next maintenance pass rather than caching junk."""
    if not text:
        return None
    start, end = text.find("{"), text.rfind("}")
    if start == -1 or end <= start:
        return None
    try:
        data = json.loads(text[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return None
    if not isinstance(data, dict):
        return None

    def _strings(key: str, limit: int) -> tuple[str, ...]:
        raw = data.get(key)
        if isinstance(raw, str):
            raw = [raw]
        if not isinstance(raw, list):
            return ()
        vals = [" ".join(str(v).split()) for v in raw if str(v).strip()]
        return tuple(vals[:limit])

    paraphrase = data.get("paraphrase")
    paraphrase = " ".join(str(paraphrase).split()) if paraphrase else ""
    aspects = _strings("aspects", 8)
    exclusions = _strings("exclusions", 4)
    terms = normalize_terms(_strings("terms", 40), max_terms=max_terms)
    if not paraphrase and not aspects and not terms:
        return None
    return SubjectProfile(
        subject=subject, paraphrase=paraphrase, aspects=aspects,
        exclusions=exclusions, terms=frozenset(terms),
        updated_at=int(now if now is not None else time.time()))


class SubjectProfiles:
    """Cache of one :class:`SubjectProfile` per live watch subject.

    :meth:`maintain` is the only async entry point and the only thing that
    spends sampling calls — main drives it on the store-maintenance tick, so
    the pipeline's hot path (:meth:`hits`, :meth:`prompt_lines`) is a pure
    in-memory read with no loop or bridge dependency. A subject with no profile
    yet (bridge down, first minute after ``news_watch add``) degrades to the
    bare phrase, which is exactly the prior behaviour.
    """

    def __init__(self, store: Any, sampler: Optional[Any] = None, *,
                 ttl_secs: int = 7 * 86400, max_terms: int = 24,
                 max_tokens: int = 600,
                 clock: Callable[[], float] = time.time):
        self._store = store
        self._sampler = sampler
        self._ttl = max(0, int(ttl_secs))
        self._max_terms = max(1, int(max_terms))
        self._max_tokens = max(64, int(max_tokens))
        self._clock = clock
        self._by_key: dict[str, SubjectProfile] = {}
        self._loaded = False
        # Subjects whose last profile call came back unusable. Retried on the
        # next pass (the bridge may have been mid-restart) but counted, so a
        # subject the model simply cannot profile is visible in the log instead
        # of burning a call a minute forever.
        self._failures: dict[str, int] = {}

    # -- read path (synchronous; safe from the pipeline) ------------------
    def load(self) -> None:
        """Populate the cache from the store (idempotent)."""
        if self._loaded:
            return
        for row in self._store.list_subject_profiles():
            self._by_key[row["subject_key"]] = SubjectProfile(
                subject=row["subject"], paraphrase=row["paraphrase"],
                aspects=tuple(row["aspects"]),
                exclusions=tuple(row["exclusions"]),
                terms=frozenset(row["terms"]),
                updated_at=row["updated_at"])
        self._loaded = True

    def get(self, subject: str) -> Optional[SubjectProfile]:
        return self._by_key.get(subject_key(subject))

    def prompt_line(self, subject: str) -> str:
        """The rendered subject for the relevance prompt (bare when unprofiled)."""
        profile = self.get(subject)
        return profile.prompt_text() if profile is not None else subject

    def prompt_lines(self, subjects: Iterable[str]) -> list[str]:
        return [self.prompt_line(s) for s in subjects]

    def hits(self, *texts: Optional[str]) -> dict[str, int]:
        """``{subject_key: matched term count}`` for the given free text.

        The subject-aware escape hatch for the LLM-free stages. A hit is
        evidence the story may concern the subject — never a verdict — so one
        matched term is enough to buy it a look from the model."""
        if not self._by_key:
            return {}
        tokens: set[str] = set()
        for text in texts:
            if text:
                tokens |= pipeline.tokenize(text)
        if not tokens:
            return {}
        out: dict[str, int] = {}
        for key, profile in self._by_key.items():
            n = len(tokens & profile.terms)
            if n:
                out[key] = n
        return out

    # -- maintenance (async; the only sampling caller) --------------------
    async def maintain(self, *, now: Optional[int] = None) -> dict[str, int]:
        """Profile new subjects, refresh stale ones, forget removed ones."""
        self.load()
        ts = int(now if now is not None else self._clock())
        subjects: dict[str, str] = {}
        for watch in self._store.list_watches(now=ts):
            subject = str(watch.get("subject") or "").strip()
            if subject:
                subjects.setdefault(subject_key(subject), subject)

        stale = [k for k in self._by_key if k not in subjects]
        for key in stale:
            self._by_key.pop(key, None)
            self._failures.pop(key, None)
        if stale:
            self._store.delete_subject_profiles(stale)

        built = 0
        if self._sampler is not None and self._sampler.available():
            for key, subject in subjects.items():
                have = self._by_key.get(key)
                if have is not None and (
                        self._ttl <= 0 or ts - have.updated_at < self._ttl):
                    continue
                if await self._build(key, subject, ts):
                    built += 1
        return {"profiled": built, "dropped": len(stale),
                "known": len(self._by_key)}

    async def _build(self, key: str, subject: str, ts: int) -> bool:
        text = await self._sampler.sample(
            system=PROFILE_SYSTEM, user=profile_input(subject),
            max_tokens=self._max_tokens, temperature=0.1)
        if text is None:
            return False  # bridge unavailable — not a failure, just retry later
        profile = parse_profile(subject, text, max_terms=self._max_terms,
                               now=ts)
        if profile is None:
            self._failures[key] = self._failures.get(key, 0) + 1
            log.warning("subject profile for %r unparseable (attempt %d)",
                        subject, self._failures[key])
            return False
        self._failures.pop(key, None)
        self._by_key[key] = profile
        self._store.upsert_subject_profile(
            subject_key=key, subject=subject, paraphrase=profile.paraphrase,
            aspects=list(profile.aspects), exclusions=list(profile.exclusions),
            terms=sorted(profile.terms), updated_at=ts)
        log.info("subject profile %r: %s | terms=%s", subject,
                 profile.paraphrase or "(none)",
                 ",".join(sorted(profile.terms)) or "(none)")
        return True


__all__ = ["PROFILE_SYSTEM", "SubjectProfile", "SubjectProfiles",
           "normalize_terms", "parse_profile", "profile_input", "subject_key"]
