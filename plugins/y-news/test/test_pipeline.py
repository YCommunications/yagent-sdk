# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Deterministic pipeline tests (pre-score, tokenization, clustering).

Pure functions — no store, no model — so every step 1/3 behaviour is pinned
down exactly."""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import pipeline as p  # noqa: E402


def test_tokenize_is_unicode_and_accent_folded():
    assert p.tokenize("Élection présidentielle") == {"election", "presidentielle"}
    assert p.tokenize("Élection") == p.tokenize("election")  # accent-folded
    # Tiny tokens and stopwords drop; digits are not tokens.
    assert p.tokenize("the war on 2 fronts") == {"war", "fronts"}


def test_jaccard_bounds():
    assert p.jaccard(set(), {"a"}) == 0.0
    assert p.jaccard({"a", "b"}, {"a", "b"}) == 1.0
    assert 0 < p.jaccard({"a", "b"}, {"a", "c"}) < 1


def test_containment_ignores_length_asymmetry():
    assert p.containment(set(), {"a"}) == 0.0
    # A subset scores 1.0 no matter how much longer the superset is (where
    # Jaccard would be dragged down by the extra tokens).
    assert p.containment({"a", "b"}, {"a", "b", "c", "d", "e"}) == 1.0
    assert p.jaccard({"a", "b"}, {"a", "b", "c", "d", "e"}) == 0.4
    assert p.containment({"a", "x"}, {"a", "y", "z"}) == 0.5


def test_pre_score_tiers_and_floor():
    crit = p.pre_score(title="Missile strike kills dozens in the capital")
    assert crit.tier == "critical" and crit.passed and crit.is_breaking_tier1

    warn = p.pre_score(title="Mass protests erupt over new sanctions")
    assert warn.tier == "warning" and warn.passed

    boring = p.pre_score(title="Museum unveils restored painting",
                         source_weight=0.7)
    assert boring.tier is None and not boring.passed and boring.score == 0.0


def test_pre_score_corroboration_lifts_a_plain_title_over_the_floor():
    # No tier word, but four independent outlets running it clears the floor.
    plain = p.pre_score(title="Prime minister announces cabinet reshuffle",
                        corroboration=4)
    assert plain.tier is None and plain.passed and plain.score >= 0.35


def test_corroboration_counts_distinct_other_sources_only():
    title = "Ceasefire deal reached after marathon talks"
    recent = [
        {"source": "reuters", "title": "Ceasefire deal reached after talks"},
        {"source": "reuters", "title": "Ceasefire deal reached after talks"},  # dup src
        {"source": "afp", "title": "Marathon talks produce a ceasefire deal"},
        {"source": "self", "title": "Ceasefire deal reached after marathon talks"},
        {"source": "espn", "title": "Local derby ends in a draw"},  # unrelated
    ]
    n = p.corroboration_count(title, recent, this_source="self")
    assert n == 2  # reuters + afp; self excluded, dup collapsed, espn unrelated


def test_cluster_match_by_entities_across_languages():
    # A French item joins an English story on the shared entity set even though
    # the titles share no tokens.
    stories = [{
        "story_id": "st_gaza",
        "top_entities": ["Israel", "Gaza", "Hamas"],
        "title_tokens": ["israel", "gaza", "strikes"],
    }]
    # Shared proper nouns (Gaza, Israël→Israel after folding) carry the match
    # even though the French title tokens don't overlap the English ones.
    match = p.cluster_match(
        entities=["Israël", "Gaza", "Cisjordanie"],
        title_tokens=p.tokenize("Négociations sur un cessez-le-feu à Doha"),
        stories=stories)
    assert match == "st_gaza"


def test_cluster_match_opens_new_story_when_unrelated():
    stories = [{"story_id": "st_iran",
                "top_entities": ["Iran", "IAEA"], "title_tokens": ["iran"]}]
    assert p.cluster_match(
        entities=["Brazil", "Amazon"],
        title_tokens=p.tokenize("Deforestation hits record in the Amazon"),
        stories=stories) is None


def test_cluster_match_by_title_tokens_same_language():
    stories = [{"story_id": "st_quake", "top_entities": [],
                "title_tokens": list(p.tokenize(
                    "Powerful earthquake strikes coastal city overnight"))}]
    match = p.cluster_match(
        entities=[],
        title_tokens=p.tokenize("Earthquake strikes coastal city, rescue underway"),
        stories=stories)
    assert match == "st_quake"


def test_merge_entities_dedupes_caps_and_preserves_order():
    merged = p.merge_entities(["Iran", "IAEA"], ["iran", "Hormuz", "Tehran"],
                              cap=3)
    assert merged == ["Iran", "IAEA", "Hormuz"]  # 'iran' folds to Iran; capped


def test_parse_gate_json_tolerant_and_normalizing():
    assert p.parse_gate_json(None) is None
    assert p.parse_gate_json("no json here") is None
    out = p.parse_gate_json(
        'sure:\n```json\n{"significant": true, "severity": "SHOUT", '
        '"entities": ["A", "A", "B"], "topics": "conflict", "headline_en": " Hi "}\n```')
    assert out["significant"] is True
    assert out["severity"] == "info"          # unknown severity clamps to info
    assert out["entities"] == ["A", "B"]       # deduped
    assert out["topics"] == ["conflict"]       # scalar coerced to list
    assert out["headline_en"] == "Hi"          # trimmed


# --- English-output guard  ------------------------------

@pytest.mark.parametrize("text", [
    "Germany announced new sanctions against Russia after the EU summit. "
    "The measures target energy exports and take effect in March.",
    # English prose carrying foreign NAME particles must never read as foreign:
    # "von der" / "de" / "El" are the false-positive trap this guard must pass.
    "Ursula von der Leyen said the European Union will impose sanctions.",
    "Talks in Rio de Janeiro and El Salvador ended with no deal, according to "
    "two officials from the region.",
    # No language signal at all (a bare headline) reads as English by design —
    # the guard targets mirrored prose, not fragments.
    "Merz kuendigt Sanktionen an",
    None, "",
])
def test_looks_english_accepts_english_and_signal_free_text(text):
    assert p.looks_english(text) is True


@pytest.mark.parametrize("text", [
    "Der Bundeskanzler hat neue Sanktionen gegen Russland angekündigt. Die "
    "Maßnahmen zielen auf Energieexporte ab und treten im März in Kraft.",
    "Le chancelier a annoncé de nouvelles sanctions contre la Russie. Les "
    "mesures visent les exportations d'énergie et entrent en vigueur en mars.",
    "Según el gobierno, las medidas más duras se aplicarán desde el próximo "
    "año en todo el país.",
    "Il cancelliere tedesco ha annunciato nuove sanzioni contro la Russia. Le "
    "misure riguardano le esportazioni di energia.",
    "O presidente anunciou novas medidas para os trabalhadores do país em uma "
    "entrevista na capital.",
    "De Nederlandse regering heeft niet besloten over de nieuwe maatregelen "
    "voor de energiesector.",
    # Non-Latin scripts are foreign outright — no function-word vote needed.
    "Президент подписал указ о новых санкциях против России.",
    "中国政府宣布了新的经济刺激计划。",
    "الحكومة تعلن عن إجراءات جديدة بشأن الطاقة",
])
def test_looks_english_rejects_source_language_prose(text):
    assert p.looks_english(text) is False


def test_looks_english_does_not_trip_on_the_german_word_war():
    # German "war" (= "was") is also a critical TIER_WORD in English, so it is
    # deliberately absent from the foreign marker set: an English sentence
    # about a war must never be scored as German.
    assert p.looks_english(
        "The war in the region has killed at least 40 people, officials "
        "said, and the strike hit a port that had been hit before.") is True
