# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Deterministic news-pipeline logic — no LLM.

Everything here is a pure function of its inputs so it is exhaustively
unit-testable without a model or a store: the significance **pre-score**, the multilingual tokenizer that feeds both corroboration and
clustering, and the **cluster match** (the content-level dedupe that
makes one event across many feeds a single story).

The one LLM stage that sits between these — the significance/translation gate — lives in :mod:`y_news.bridge_llm`; this module only shapes its
prompt input and parses its JSON output.
"""

from __future__ import annotations

import json
import re
import unicodedata
from dataclasses import dataclass, field
from typing import Any, Iterable, Optional

# Severity tiers → trigger words. Matched case-folded against
# tokenized title+summary in ANY language's transliteration is out of scope for
# the deterministic pass; these are the English/loanword hits that reliably
# survive in international wire copy. The gate (step 2) reads the source
# language directly and is authoritative — this is only the cheap floor.
TIER_WORDS: dict[str, frozenset[str]] = {
    "critical": frozenset({
        "war", "invasion", "invade", "nuclear", "strike", "strikes",
        "airstrike", "missile", "coup", "assassination", "assassinated",
        "massacre", "genocide", "earthquake", "quake", "tsunami", "explosion",
        "bombing", "bombs", "attack", "killed", "dead", "catastrophe",
    }),
    "warning": frozenset({
        "clash", "clashes", "protest", "protests", "sanction", "sanctions",
        "ceasefire", "offensive", "shelling", "casualties", "wounded",
        "evacuate", "evacuation", "outbreak", "crash", "collapse", "flood",
        "wildfire", "hostage", "unrest", "crisis", "resign", "resigns",
    }),
    "info": frozenset({
        "election", "vote", "summit", "talks", "deal", "agreement", "treaty",
        "verdict", "ruling", "inflation", "recession", "default",
    }),
}

_TIER_SCORE = {"critical": 1.0, "warning": 0.6, "info": 0.35}

# Tokens too common to carry clustering signal (kept tiny + multilingual-light;
# the tokenizer already drops sub-3-char tokens, which removes most stopwords).
_STOP = frozenset({
    "the", "and", "for", "with", "from", "that", "this", "after", "over",
    "says", "said", "will", "amid", "into", "новости", "news",
})

_WORD_RE = re.compile(r"[^\W\d_]+", re.UNICODE)


def tokenize(text: Optional[str]) -> set[str]:
    """Lowercased, accent-folded word tokens ≥ 3 chars, minus tiny stopwords.

    Unicode-aware (feeds are de/fr/es/ru/ar/zh/ja/en): ``\\w+`` word runs, NFKD
    accent folding so ``Élection`` and ``eleccion`` share tokens. CJK has no
    spaces, so for those scripts token overlap is weak — clustering leans on the
    gate's entity set there, which is the design intent."""
    if not text:
        return set()
    # Strip combining marks BEFORE tokenizing: a decomposed accent (U+0301 …)
    # is a non-word char to the regex, so folding after the split would shatter
    # "présidentielle" into "pre"/"sidentielle". Decompose, drop the marks, then
    # match whole words.
    decomposed = unicodedata.normalize("NFKD", str(text))
    stripped = "".join(c for c in decomposed if not unicodedata.combining(c))
    folded = stripped.casefold()
    return {tok for tok in _WORD_RE.findall(folded)
            if len(tok) >= 3 and tok not in _STOP}


def jaccard(a: set[str], b: set[str]) -> float:
    if not a or not b:
        return 0.0
    inter = len(a & b)
    return inter / len(a | b) if inter else 0.0


def containment(a: set[str], b: set[str]) -> float:
    """Overlap coefficient ``|A∩B| / min(|A|, |B|)``.

    Unlike symmetric :func:`jaccard`, this does not punish length asymmetry: a
    terse wire headline that is a *subset* of a verbose paraphrase of the same
    event still scores ~1.0, where Jaccard would be dragged down by the longer
    side's extra tokens. Used for the cross-story dedupe's "what happened"
    signal, where one outlet's four-word headline and another's twelve-word one
    describe the same story."""
    if not a or not b:
        return 0.0
    inter = len(a & b)
    return inter / min(len(a), len(b)) if inter else 0.0


def _norm_entities(entities: Any) -> set[str]:
    """Fold an entity list (any case, any language) to a comparable token set."""
    out: set[str] = set()
    if isinstance(entities, str):
        try:
            entities = json.loads(entities)
        except (json.JSONDecodeError, ValueError):
            entities = [entities]
    for ent in entities or []:
        toks = tokenize(str(ent))
        if toks:
            out |= toks
    return out


@dataclass
class PreScore:
    """Outcome of the deterministic pre-score."""

    score: float
    tier: Optional[str]              # highest tier word matched, or None
    corroboration: int              # distinct OTHER sources on a similar title
    passed: bool                    # score >= floor
    matched: tuple[str, ...] = field(default_factory=tuple)

    @property
    def is_breaking_tier1(self) -> bool:
        """A critical-tier hit that may alert on pre-score alone if the gate is
        unavailable (the fallback)."""
        return self.tier == "critical"


def _tier_for(tokens: set[str]) -> tuple[Optional[str], tuple[str, ...]]:
    for tier in ("critical", "warning", "info"):
        hits = tuple(sorted(tokens & TIER_WORDS[tier]))
        if hits:
            return tier, hits
    return None, ()


def corroboration_count(title: str, recent: Iterable[dict[str, Any]], *,
                        this_source: Optional[str] = None,
                        threshold: float = 0.5) -> int:
    """Distinct OTHER sources whose recent title overlaps this one.

    Strongest significance signal: many independent outlets running the same
    story in the last hour. Token Jaccard ≥ ``threshold`` counts a match; the
    article's own source (and repeats from it) never self-corroborate."""
    mine = tokenize(title)
    if not mine:
        return 0
    sources: set[str] = set()
    for row in recent:
        src = row.get("source")
        if not src or src == this_source:
            continue
        if jaccard(mine, tokenize(row.get("title"))) >= threshold:
            sources.add(src)
    return len(sources)


def pre_score(*, title: str, summary: Optional[str] = None,
              source_weight: float = 1.0, corroboration: int = 0,
              floor: float = 0.35) -> PreScore:
    """Cheap, LLM-free significance estimate in [0, 1].

    Combines the highest matched tier word, the source's configured weight, and
    — weighted most — corroboration velocity. Tuned so a lone low-weight feed's
    routine item lands below a default 0.35 floor while a corroborated or
    tier-word story clears it. Below the floor the caller marks the article
    ``ignored`` and never spends a sampling call on it."""
    tokens = tokenize(title) | tokenize(summary)
    tier, matched = _tier_for(tokens)
    score = _TIER_SCORE.get(tier or "", 0.0)

    # Corroboration dominates: 2 independent sources already clears the floor,
    # 4+ saturates. Diminishing returns so a mega-story doesn't overflow [0,1].
    if corroboration > 0:
        score = max(score, min(1.0, 0.25 + 0.2 * corroboration))

    # Source weight nudges within a tier without letting a heavy feed alone
    # manufacture significance from nothing.
    if score > 0:
        score = min(1.0, score * (0.6 + 0.4 * max(0.0, source_weight)))

    return PreScore(score=round(score, 4), tier=tier,
                    corroboration=corroboration, passed=score >= floor,
                    matched=matched)


# -- English-output guard  -------------------------------
#
# ``summary_en`` is the one field every consumer treats as English by contract:
# the alert pump narrates from it, news_search/news_digest serve it, and the
# FTS5 index tokenizes it for English queries. A small local model handed a
# dozen German or French inputs regularly mirrors the source language straight
# back into it — the prompt says "English", the reply is not, and nothing
# downstream noticed, so an untranslated summary reached the user.
#
# :func:`looks_english` is the cheap deterministic check that catches that
# before the summary is written; the caller then spends ONE translate call (see
# ``bridge_llm.SamplingDispatcher._english_summary``). It is deliberately biased
# toward "English": a false "foreign" costs one wasted sampling call, a false
# "English" is the bug.

# Scripts that are never English: Greek, Cyrillic, Hebrew, Arabic, Devanagari,
# Thai, Hiragana/Katakana, CJK ideographs, Hangul.
_NON_LATIN_RE = re.compile(
    "[\u0370-\u03ff\u0400-\u04ff\u0590-\u05ff\u0600-\u06ff"
    "\u0900-\u097f\u0e00-\u0e7f\u3040-\u30ff\u4e00-\u9fff"
    "\uac00-\ud7af]")

# Any run of letters, INCLUDING the 1-2 char function words :func:`tokenize`
# deliberately drops — those short words are the whole language signal here.
_LANG_WORD_RE = re.compile(r"[^\W\d_]+", re.UNICODE)

# High-frequency English function words. Generous on purpose: the wider this
# set, the larger the margin an English summary carrying foreign name particles
# ("Ursula von der Leyen", "Rio de Janeiro") keeps over the foreign set.
_EN_MARKERS = frozenset({
    "the", "and", "for", "with", "from", "that", "this", "these", "those",
    "after", "over", "said", "says", "will", "into", "has", "have", "had",
    "was", "were", "been", "being", "are", "is", "of", "to", "in", "on", "at",
    "by", "as", "an", "a", "it", "its", "their", "his", "her", "they", "he",
    "she", "we", "you", "not", "but", "or", "than", "then", "when", "where",
    "which", "who", "whose", "more", "most", "also", "about", "against",
    "between", "during", "before", "until", "since", "under", "through",
    "while", "would", "could", "should", "may", "might", "must", "can",
    "according", "amid", "among", "per", "out", "up", "down", "off", "if",
    "no", "all", "some", "any", "other", "new", "one", "two", "three",
    "first", "second", "last", "least", "several", "both", "each", "there",
    "here", "how", "why", "what", "such", "many", "much",
})

# High-frequency function words of the Latin-script feed languages y-news
# carries (de/fr/es/it/pt/nl). Every token that is also a plausible English
# word is deliberately EXCLUDED — "in", "an", "am", "so", "no", "as", "is",
# "man", "come", "met", "door", "over", and above all German "war" (English
# "war" is a critical TIER_WORD) — so English prose can never accumulate
# foreign hits from ordinary vocabulary.
_FOREIGN_MARKERS = frozenset({
    # German
    "und", "der", "die", "das", "den", "dem", "des", "ein", "eine", "einen",
    "einem", "eines", "einer", "nicht", "auch", "sich", "wird", "werden",
    "wurde", "wurden", "ist", "sind", "hat", "haben", "hatte", "waren", "fur",
    "mit", "von", "vom", "zum", "zur", "auf", "aus", "bei", "beim", "nach",
    "uber", "gegen", "vor", "seit", "wegen", "sowie", "dass", "aber", "oder",
    "noch", "mehr", "als", "bis", "durch", "sie", "ihr", "ihre", "wir",
    "kann", "soll", "muss", "laut", "bereits", "wieder", "schon", "sein",
    "seine", "zwei", "jahr", "jahre", "diese", "dieser",
    # French
    "le", "la", "les", "un", "une", "des", "du", "de", "et", "est", "sont",
    "ont", "dans", "pour", "sur", "par", "avec", "que", "qui", "aux", "au",
    "ne", "pas", "ses", "leur", "leurs", "cette", "ces", "il", "elle", "ils",
    "elles", "apres", "contre", "entre", "selon", "vers", "sans", "depuis",
    "ete", "etre", "avoir", "fait", "ainsi", "alors", "dont", "mais", "tres",
    "tout", "tous", "toute", "nous", "vous", "son", "sa", "ce", "cet",
    "lors", "deux", "notamment", "meme", "encore", "cela",
    # Spanish
    "el", "los", "las", "unos", "unas", "del", "ya", "han", "en", "con",
    "por", "para", "se", "su", "sus", "tras", "desde", "sobre", "hasta",
    "segun", "tambien", "pero", "este", "esta", "estos", "estas", "ese",
    "esa", "al", "lo", "muy", "donde", "cuando", "ante", "ser", "fue",
    "fueron", "habia", "sido", "dijo", "tiene", "anos", "pais", "mas",
    # Italian
    "gli", "di", "della", "dei", "delle", "che", "non", "si", "hanno", "da",
    "dal", "dalla", "nel", "nella", "alla", "allo", "agli", "dopo", "tra",
    "anche", "piu", "sua", "suo", "loro", "questo", "questa", "essere",
    "stato", "stata", "ancora", "oggi", "perche",
    # Portuguese
    "os", "uma", "do", "da", "dos", "das", "em", "na", "nas", "nao", "foi",
    "sao", "tem", "seu", "pelo", "pela", "ao", "aos", "ainda", "apos",
    # Dutch
    "het", "een", "van", "op", "voor", "zijn", "niet", "naar", "bij", "aan",
    "werd", "ook", "maar", "tot", "heeft", "hebben", "wordt", "zal", "nog",
    "uit", "hun", "deze", "dit", "wel", "worden",
})

# A foreign verdict needs at least this many foreign function-word hits, so an
# English sentence carrying two or three foreign name particles ("von der",
# "de la", "El Salvador") is never mistaken for foreign prose.
_FOREIGN_MIN_HITS = 3

# Fraction of letters in a non-Latin script above which the text is foreign
# outright — no function-word vote can rescue Cyrillic/Arabic/CJK copy.
_NON_LATIN_RATIO = 0.2


def looks_english(text: Optional[str]) -> bool:
    """True when ``text`` reads as English, or carries no language signal.

    Two votes, cheapest first: any substantial run of non-Latin script is
    foreign outright; otherwise the high-frequency function words of the feed
    languages are counted against English's. Text with no marker either way (a
    bare four-word headline, a proper-noun list) reads as English — this guard
    exists to catch mirrored *prose*, and guessing on a signal-free fragment
    would burn sampling calls "translating" text that is already fine.
    """
    if not text:
        return True
    raw = str(text)
    letters = non_latin = 0
    for ch in raw:
        if ch.isalpha():
            letters += 1
            if _NON_LATIN_RE.match(ch):
                non_latin += 1
    if letters and non_latin / letters >= _NON_LATIN_RATIO:
        return False

    decomposed = unicodedata.normalize("NFKD", raw)
    stripped = "".join(c for c in decomposed if not unicodedata.combining(c))
    words = _LANG_WORD_RE.findall(stripped.casefold())
    english = sum(1 for w in words if w in _EN_MARKERS)
    foreign = sum(1 for w in words if w in _FOREIGN_MARKERS)
    if foreign < _FOREIGN_MIN_HITS:
        return True
    return english >= foreign

# -- significance gate I/O (the call itself is in bridge_llm) -----

def gate_input(title: str, summary: Optional[str], language: str) -> str:
    """The user-message body handed to the significance/translation gate."""
    parts = [f"language: {language or 'und'}", f"title: {title}"]
    if summary:
        parts.append(f"summary: {summary[:1200]}")
    return "\n".join(parts)


def parse_gate_json(text: Optional[str]) -> Optional[dict[str, Any]]:
    """Parse the gate's JSON verdict, tolerating code fences / surrounding prose.

    Returns a normalized dict ``{significant, severity, topics, entities,
    headline_en}`` or None when nothing parseable came back (caller then treats
    the item as un-scored and requeues it — never as 'insignificant')."""
    if not text:
        return None
    raw = text.strip()
    if raw.startswith("```"):
        raw = raw.strip("`")
        nl = raw.find("\n")
        if nl != -1 and raw[:nl].strip().lower() in ("json", ""):
            raw = raw[nl + 1:]
    start, end = raw.find("{"), raw.rfind("}")
    if start == -1 or end <= start:
        return None
    try:
        data = json.loads(raw[start:end + 1])
    except (json.JSONDecodeError, ValueError):
        return None
    if not isinstance(data, dict):
        return None
    severity = str(data.get("severity") or "info").strip().lower()
    if severity not in ("info", "warning", "critical"):
        severity = "info"
    return {
        "significant": bool(data.get("significant", False)),
        "severity": severity,
        "topics": _as_str_list(data.get("topics")),
        "entities": _as_str_list(data.get("entities")),
        "headline_en": (str(data.get("headline_en")).strip()
                        if data.get("headline_en") else None),
    }


def _as_str_list(value: Any, *, cap: int = 12) -> list[str]:
    if value is None:
        return []
    if isinstance(value, str):
        value = [value]
    out: list[str] = []
    for item in value:
        s = str(item).strip()
        if s and s not in out:
            out.append(s)
        if len(out) >= cap:
            break
    return out


# -- cluster assignment (content-level dedupe) --------------------

def merge_entities(existing: Any, new: Iterable[str], *, cap: int = 16
                   ) -> list[str]:
    """Union a story's entity list with a new article's, preserving order, cap."""
    out: list[str] = []
    seen: set[str] = set()
    for src in (existing, new):
        if isinstance(src, str):
            try:
                src = json.loads(src)
            except (json.JSONDecodeError, ValueError):
                src = [src]
        for ent in src or []:
            s = str(ent).strip()
            key = s.casefold()
            if s and key not in seen:
                seen.add(key)
                out.append(s)
            if len(out) >= cap:
                return out
    return out


def cluster_match(*, entities: Iterable[str], title_tokens: set[str],
                  stories: Iterable[dict[str, Any]],
                  entity_threshold: float = 0.34,
                  title_threshold: float = 0.5) -> Optional[str]:
    """Pick the recent story this article belongs to, or None to open a new one.

    An article joins the best-scoring candidate whose entity-set Jaccard clears
    ``entity_threshold`` OR whose title-token Jaccard clears ``title_threshold``
    (entities carry cross-language matches; title tokens catch same-language
    echoes the gate under-tagged). Ties break toward the higher combined score.
    ``stories`` items are ``{story_id, top_entities, title_tokens?}``."""
    my_ents = _norm_entities(entities)
    best_id: Optional[str] = None
    best_score = 0.0
    for story in stories:
        story_id = story.get("story_id")
        if not story_id:
            continue
        ent_j = jaccard(my_ents, _norm_entities(story.get("top_entities")))
        title_j = jaccard(title_tokens,
                          set(story.get("title_tokens") or ()))
        if ent_j >= entity_threshold or title_j >= title_threshold:
            combined = ent_j + title_j
            if combined > best_score:
                best_score, best_id = combined, story_id
    return best_id


__all__ = [
    "PreScore", "TIER_WORDS", "cluster_match", "containment",
    "corroboration_count", "gate_input", "jaccard", "looks_english",
    "merge_entities", "parse_gate_json", "pre_score", "tokenize",
]
