# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Forecast tests: registry, templates, resolver,
statistical + LLM forecasters, pooling/calibration, scenarios, and
forecast-mode watches."""

from __future__ import annotations

import asyncio
import sys
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news.events import migrate as ev_migrate, Ledger  # noqa: E402
from y_news.events.ingest import LedgerIngest  # noqa: E402
from y_news.events.maintenance import EpisodeMaintainer  # noqa: E402
from y_news.forecast import migrate as fc_migrate  # noqa: E402
from y_news.forecast.engine import ForecastEngine  # noqa: E402
from y_news.forecast.forecasters import (  # noqa: E402
    PoissonForecaster, default_forecasters)
from y_news.forecast.llm_forecaster import LlmForecaster, parse_forecast  # noqa: E402
from y_news.forecast.pooling import pool  # noqa: E402
from y_news.forecast.registry import ForecastRegistry  # noqa: E402
from y_news.forecast.resolver import Resolver  # noqa: E402
from y_news.forecast.scenarios import ScenarioBuilder, ScenarioService  # noqa: E402
from y_news.forecast import scoring  # noqa: E402
from y_news.forecast.templates import TemplateGenerator  # noqa: E402
from y_news.forecast.watch import ForecastWatchMatcher  # noqa: E402
from y_news.store import Store  # noqa: E402

BASE = 1_700_000_000
DAY = 86400


class FakeSampler:
    """A canned sampler for the LLM forecaster / scenario narration."""

    def __init__(self, text: str, *, up: bool = True):
        self._text = text
        self._up = up

    def available(self) -> bool:
        return self._up

    async def sample(self, *, system, user, max_tokens, temperature):
        return self._text


@pytest.fixture
def env(tmp_path):
    store = Store(tmp_path / "news.db").open()
    ev_migrate(store.conn)
    fc_migrate(store.conn)
    ledger = Ledger(store)
    registry = ForecastRegistry(store)
    try:
        yield store, ledger, registry
    finally:
        store.close()


def _ingest(ledger, story_id, entities, ts, events=None, severity="warning"):
    store = ledger._store
    aid = f"{story_id}-a"
    store.write_articles([{
        "id": aid, "title": "t", "url": "u", "source": "reuters",
        "region": "IR", "language": "en", "published": ts, "summary": None}],
        fetched=ts)
    store.conn.execute("UPDATE article SET story_id=? WHERE id=?", (story_id, aid))
    store.conn.commit()
    store.upsert_story(story_id, first_ts=ts, last_ts=ts, article_count=1,
                       source_count=1, top_entities=list(entities))
    ing = LedgerIngest(ledger, cfg={"episode_window_days": 30},
                       source_catalog={}, clock=lambda: ts)
    p = {"story_id": story_id, "headline": "h", "summary": "s",
         "severity": severity, "entities": list(entities), "first_seen": ts}
    if events is not None:
        p["events"] = events
    return asyncio.run(ing.on_summary(p))


def _snapshot(ledger, now):
    asyncio.run(EpisodeMaintainer(
        ledger, cfg={"snapshot_interval_secs": 900, "episode_window_days": 30,
                     "relation_llm_candidates_per_cycle": 0},
        sampler=None, clock=lambda: now).run_once())


# -- registry ----------------------------------------------------------------

def test_registry_dedupe_key_blocks_second_open(env):
    _store, _ledger, reg = env
    fid = reg.create_forecast(
        family="escalation", question="q", outcomes=["yes", "no"],
        resolution_rule={"family": "escalation"}, horizon_end=BASE + DAY,
        episode_id="ep1", dedupe_key="ep1:escalation", created_at=BASE)
    assert fid is not None
    dup = reg.create_forecast(
        family="escalation", question="q2", outcomes=["yes", "no"],
        resolution_rule={"family": "escalation"}, horizon_end=BASE + DAY,
        episode_id="ep1", dedupe_key="ep1:escalation", created_at=BASE)
    assert dup is None  # UNIQUE(dedupe_key) blocks the second live question


def test_revisions_are_immutable(env):
    _store, _ledger, reg = env
    fid = reg.create_forecast(
        family="duration", question="q", outcomes=["yes", "no"],
        resolution_rule={}, horizon_end=BASE + DAY, dedupe_key=None,
        created_at=BASE)
    assert reg.append_revision(fid, as_of=BASE, probabilities_raw={"yes": 0.6, "no": 0.4})
    # A second write at the same as_of must NOT overwrite the prediction.
    assert not reg.append_revision(
        fid, as_of=BASE, probabilities_raw={"yes": 0.9, "no": 0.1})
    assert reg.latest_revision(fid)["probabilities_raw"]["yes"] == 0.6


# -- templates ---------------------------------------------------------------

def test_templates_generate_auto_resolvable_questions(env):
    _store, ledger, _reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE,
            events=[{"type": "DIPLOMACY.TALKS", "actor": "Israel",
                     "target": "Iran"}])
    _snapshot(ledger, BASE)
    gen = TemplateGenerator(ledger, clock=lambda: BASE)
    specs = gen.generate(now=BASE)
    families = {s.family for s in specs}
    assert {"escalation", "duration", "actor_action"} <= families
    for s in specs:
        assert s.outcomes == ["yes", "no"] and s.horizon_end > BASE
        assert s.resolution_rule.get("stage")  # stage stamped for transition


# -- resolver ----------------------------------------------------------------

def test_resolver_escalation_yes_on_strike(env):
    _store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE)
    fid = reg.create_forecast(
        family="escalation", question="q", outcomes=["yes", "no"],
        resolution_rule={"family": "escalation", "episode_id": "ep_st1",
                         "event_types": ["CONFLICT.STRIKE"], "since": BASE},
        horizon_end=BASE + 7 * DAY, episode_id="ep_st1", created_at=BASE)
    resolver = Resolver(ledger, clock=lambda: BASE + DAY)
    assert resolver.resolve(reg.get_forecast(fid), now=BASE + DAY) is None
    _ingest(ledger, "st1b", ["Israel", "Iran"], BASE + DAY,
            events=[{"type": "CONFLICT.STRIKE", "actor": "Iran",
                     "target": "Israel"}])
    res = resolver.resolve(reg.get_forecast(fid), now=BASE + 2 * DAY)
    assert res is not None and res.outcome == "yes" and res.evidence_ids


def test_resolver_no_at_horizon(env):
    _store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE)
    fid = reg.create_forecast(
        family="escalation", question="q", outcomes=["yes", "no"],
        resolution_rule={"family": "escalation", "episode_id": "ep_st1",
                         "event_types": ["CONFLICT.STRIKE"], "since": BASE},
        horizon_end=BASE + DAY, episode_id="ep_st1", created_at=BASE)
    res = Resolver(ledger).resolve(reg.get_forecast(fid), now=BASE + 2 * DAY)
    assert res is not None and res.outcome == "no"


def test_resolver_duration_settles_only_at_horizon(env):
    _store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE,
            events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                     "target": "Iran"}])
    fid = reg.create_forecast(
        family="duration", question="q", outcomes=["yes", "no"],
        resolution_rule={"family": "duration", "episode_id": "ep_st1",
                         "active_window_secs": 3 * DAY, "since": BASE},
        horizon_end=BASE + DAY, episode_id="ep_st1", created_at=BASE)
    # Before the horizon: unresolved.
    assert Resolver(ledger).resolve(reg.get_forecast(fid), now=BASE) is None
    # At the horizon, the recent event keeps it active → yes.
    res = Resolver(ledger).resolve(reg.get_forecast(fid), now=BASE + DAY)
    assert res is not None and res.outcome == "yes"


# -- forecasters + pooling ---------------------------------------------------

def test_poisson_abstains_for_non_count_families(env):
    _store, ledger, _reg = env
    fc = {"family": "confirmation", "episode_id": "ep1",
          "horizon_end": BASE + DAY, "resolution_rule": {}}
    out = PoissonForecaster().forecast(
        forecast=fc, ledger=ledger, registry=None, as_of=BASE, base_rate=0.5)
    assert out is None


def test_base_rate_forecaster_echoes_family_rate(env):
    _store, ledger, reg = env
    fc = {"family": "escalation", "episode_id": "ep1",
          "horizon_end": BASE + DAY, "resolution_rule": {}}
    out = default_forecasters()[0].forecast(
        forecast=fc, ledger=ledger, registry=reg, as_of=BASE, base_rate=0.3)
    assert abs(out["probabilities"]["yes"] - 0.3) < 1e-9


def test_pool_shrinks_toward_base_rate_but_not_fully():
    raw, cal = pool({"llm": {"yes": 0.9, "no": 0.1}}, base_rate=0.2,
                    sample_size=0, cap=0.97)
    assert raw["yes"] > 0.5           # raw reflects the strong signal
    assert 0.2 < cal["yes"] < raw["yes"]  # shrunk toward base, not collapsed


def test_pool_caps_extremes():
    _raw, cal = pool({"llm": {"yes": 0.999, "no": 0.001}}, base_rate=0.5,
                     sample_size=10_000, cap=0.9)
    assert cal["yes"] <= 0.9


def test_parse_forecast_normalizes_probabilities():
    out = parse_forecast('{"probabilities": {"yes": 2, "no": 2}}')
    assert abs(out["probabilities"]["yes"] - 0.5) < 1e-9
    assert parse_forecast("garbage") is None


async def test_llm_forecaster_abstains_without_sampler(env):
    _store, ledger, reg = env
    comp = LlmForecaster(ledger, sampler=FakeSampler("{}", up=False))
    fc = {"family": "escalation", "episode_id": "ep1", "question": "q",
          "outcomes": ["yes", "no"], "horizon_end": BASE + DAY,
          "resolution_rule": {}}
    assert await comp.forecast(forecast=fc, ledger=ledger, registry=reg,
                               as_of=BASE, base_rate=0.5) is None


# -- scoring / calibration ---------------------------------------------------

def test_scoring_brier_and_logloss():
    s = scoring.score_revision({"yes": 0.8, "no": 0.2}, "yes", BASE + DAY, BASE)
    assert abs(s["brier"] - 0.04) < 1e-6 and s["lead_time"] == DAY


def test_calibration_reports_base_rate_skill(env):
    _store, _ledger, reg = env
    # Two resolved forecasts, one yes one no, both predicted 0.5.
    for i, outcome in enumerate(("yes", "no")):
        fid = reg.create_forecast(
            family="escalation", question="q", outcomes=["yes", "no"],
            resolution_rule={}, horizon_end=BASE + DAY,
            dedupe_key=f"k{i}", created_at=BASE)
        reg.append_revision(fid, as_of=BASE, probabilities_raw={"yes": 0.5, "no": 0.5})
        reg.record_resolution(fid, outcome=outcome, resolved_at=BASE + DAY)
        scoring.score_forecast(reg, reg.get_forecast(fid), outcome)
    cal = scoring.calibration(reg)
    assert cal["count"] == 2 and cal["base_rate"] == 0.5


# -- engine end-to-end -------------------------------------------------------

def test_engine_full_lifecycle(env):
    _store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE,
            events=[{"type": "DIPLOMACY.TALKS", "actor": "Israel",
                     "target": "Iran"}])
    _snapshot(ledger, BASE)
    cfg = {"revision_interval_secs": 1800, "probability_cap": 0.97,
           "episode_window_days": 30}
    eng = ForecastEngine(reg, ledger, components=default_forecasters(),
                         cfg=cfg, clock=lambda: BASE)
    c1 = asyncio.run(eng.run_once(now=BASE))
    assert c1["created"] >= 1 and c1["revised"] == c1["created"]
    # A strike a day later resolves the escalation question "yes".
    _ingest(ledger, "st1b", ["Israel", "Iran"], BASE + DAY,
            events=[{"type": "CONFLICT.STRIKE", "actor": "Iran",
                     "target": "Israel"}])
    eng2 = ForecastEngine(reg, ledger, components=default_forecasters(),
                          cfg=cfg, clock=lambda: BASE + DAY)
    c2 = asyncio.run(eng2.run_once(now=BASE + DAY))
    assert c2["resolved"] >= 1 and c2["scored"] >= 1
    res = reg.get_resolution(
        reg.list_forecasts(family="escalation")[0]["forecast_id"])
    assert res["outcome"] == "yes"


# -- scenarios ---------------------------------------------------------------

def test_scenarios_branches_sum_to_one(env):
    _store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE,
            events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                     "target": "Iran"}])
    _snapshot(ledger, BASE)
    eng = ForecastEngine(reg, ledger, components=default_forecasters(),
                         cfg={"revision_interval_secs": 1800}, clock=lambda: BASE)
    asyncio.run(eng.run_once(now=BASE))
    builder = ScenarioBuilder(reg, ledger, sampler=None,
                              cfg={"scenario_top_episodes": 3}, clock=lambda: BASE)
    svc = ScenarioService(reg, ledger, builder, clock=lambda: BASE)
    out = svc.news_scenarios(query="iran")
    assert out["count"] >= 1
    tree = out["scenarios"][0]
    assert abs(sum(b["probability"] for b in tree["branches"]) - 1.0) < 1e-6


# -- forecast-mode watches ---------------------------------------------------

def test_forecast_watch_fires_and_dedupes(env):
    store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE,
            events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                     "target": "Iran"}])
    _snapshot(ledger, BASE)
    eng = ForecastEngine(reg, ledger, components=default_forecasters(),
                         cfg={"revision_interval_secs": 1800}, clock=lambda: BASE)
    asyncio.run(eng.run_once(now=BASE))
    store.add_watch(session_id="s1", subject="iran war", mode="forecast",
                    probability_min=0.4)
    matcher = ForecastWatchMatcher(reg, store, ledger=ledger, clock=lambda: BASE)
    fired = matcher.scan(now=BASE)
    assert fired >= 1
    # Immediate re-scan does not re-page (no probability move).
    assert matcher.scan(now=BASE) == 0
    assert store.pending_alert_count() == fired


def test_observed_mode_watch_is_ignored_by_forecast_matcher(env):
    store, ledger, reg = env
    _ingest(ledger, "st1", ["Israel", "Iran"], BASE,
            events=[{"type": "CONFLICT.STRIKE", "actor": "Israel",
                     "target": "Iran"}])
    _snapshot(ledger, BASE)
    ForecastEngine(reg, ledger, components=default_forecasters(),
                   cfg={}, clock=lambda: BASE)
    asyncio.run(ForecastEngine(reg, ledger, components=default_forecasters(),
                               cfg={}, clock=lambda: BASE).run_once(now=BASE))
    store.add_watch(session_id="s1", subject="iran war")  # default observed mode
    matcher = ForecastWatchMatcher(reg, store, ledger=ledger, clock=lambda: BASE)
    assert matcher.scan(now=BASE) == 0
