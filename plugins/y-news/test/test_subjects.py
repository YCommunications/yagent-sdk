# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Subject-profile tests: parsing, term hygiene, and maintenance.

No bridge and no model — a scripted fake sampler stands in, so the cache's
persistence, TTL refresh and removal behaviour are deterministic."""

from __future__ import annotations

import asyncio
import json
import sys
from pathlib import Path

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

import pytest  # noqa: E402

from y_news import subjects  # noqa: E402
from y_news.store import Store  # noqa: E402
from y_news.subjects import SubjectProfiles  # noqa: E402

BASE = 1_700_000_000

_REPLY = json.dumps({
    "paraphrase": "Military, diplomatic and economic developments in the armed "
                  "confrontation between the United States and Iran.",
    "aspects": ["US strikes on Iranian targets", "Iranian retaliation",
                "nuclear talks", "sanctions and oil effects"],
    "terms": ["Iran", "Tehran", "Strait of Hormuz", "IRGC", "strike", "war",
              "Natanz"],
    "exclusions": ["Iranian cinema"],
})


class FakeSampler:
    def __init__(self, replies, *, available=True):
        self._replies = list(replies)
        self._available = available
        self.calls: list[str] = []

    def available(self) -> bool:
        return self._available

    async def sample(self, *, system, user, max_tokens, temperature):
        self.calls.append(user)
        return self._replies.pop(0) if self._replies else None


@pytest.fixture
def store(tmp_path):
    with Store(tmp_path / "news.db") as st:
        yield st


def _run(coro):
    return asyncio.run(coro)


def test_parse_profile_drops_generic_severity_vocabulary():
    """"strike"/"war" say how bad a story is, not which subject it is — keeping
    them would rescue every crisis on earth into the pipeline."""
    profile = subjects.parse_profile("us iran war", _REPLY, now=BASE)
    assert profile is not None
    assert "strike" not in profile.terms and "war" not in profile.terms
    # Multi-word terms are split by the shared tokenizer.
    assert {"iran", "tehran", "hormuz", "irgc", "natanz"} <= profile.terms
    assert profile.paraphrase.startswith("Military, diplomatic")


def test_parse_profile_is_none_on_anything_unusable():
    for text in (None, "", "no json here", "[]", '{"paraphrase": ""}'):
        assert subjects.parse_profile("s", text) is None


def test_prompt_text_renders_the_meaning_and_is_bounded():
    profile = subjects.parse_profile("us iran war", _REPLY, now=BASE)
    text = profile.prompt_text()
    assert text.startswith("us iran war — Military, diplomatic")
    assert "Counts: US strikes on Iranian targets;" in text
    assert "Not: Iranian cinema." in text
    assert len(text) <= subjects._MAX_PROMPT_CHARS


def test_hits_report_matched_terms_and_ignore_unrelated_copy(store):
    store.add_watch(session_id="s1", subject="us iran war", created_at=BASE)
    profiles = SubjectProfiles(store, FakeSampler([_REPLY]),
                               clock=lambda: BASE)
    assert _run(profiles.maintain())["profiled"] == 1
    assert profiles.hits("Blast reported near Natanz, Tehran says") == {
        "us iran war": 2}
    assert profiles.hits("Bundesliga: Bayern win the derby") == {}


def test_a_profile_survives_a_restart_without_re_sampling(store):
    store.add_watch(session_id="s1", subject="us iran war", created_at=BASE)
    sampler = FakeSampler([_REPLY])
    _run(SubjectProfiles(store, sampler, clock=lambda: BASE).maintain())
    assert len(sampler.calls) == 1

    fresh = SubjectProfiles(store, sampler, clock=lambda: BASE + 60)
    assert _run(fresh.maintain())["profiled"] == 0
    assert len(sampler.calls) == 1              # cache came from the store
    assert fresh.get("US Iran War") is not None  # keyed case-insensitively


def test_a_stale_profile_is_rebuilt_and_a_removed_watch_is_forgotten(store):
    wid = store.add_watch(session_id="s1", subject="us iran war",
                          created_at=BASE)
    sampler = FakeSampler([_REPLY, _REPLY])
    profiles = SubjectProfiles(store, sampler, ttl_secs=100,
                               clock=lambda: BASE)
    _run(profiles.maintain())
    assert _run(profiles.maintain(now=BASE + 500))["profiled"] == 1

    store.remove_watch(wid)
    assert _run(profiles.maintain(now=BASE + 600)) == {
        "profiled": 0, "dropped": 1, "known": 0}
    assert store.list_subject_profiles() == []


def test_an_unavailable_bridge_is_retried_not_cached(store):
    store.add_watch(session_id="s1", subject="us iran war", created_at=BASE)
    down = SubjectProfiles(store, FakeSampler([], available=False),
                           clock=lambda: BASE)
    assert _run(down.maintain())["profiled"] == 0
    assert down.get("us iran war") is None
    # The subject line degrades to the user's bare phrase — the prior behaviour.
    assert down.prompt_line("us iran war") == "us iran war"
