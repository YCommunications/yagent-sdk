# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Configuration for the Y-News collector and MCP service."""

from __future__ import annotations

import json
import logging
import os
from copy import deepcopy
from pathlib import Path
from typing import Any

from .collector import CollectorConfig

log = logging.getLogger("y_news.config")

_DEFAULTS: dict[str, Any] = {
    "mcp": {"enabled": True, "host": "127.0.0.1", "port": 8091, "path": "/mcp",
            "instructions_file": None},
    "store": {
        "db_path": "data/ynews.db",
        "raw_retention_days": 7.0,
        "summary_retention_days": 180.0,
        "prune_interval_secs": 3600.0,
    },
    # summary pipeline knobs only. The LLM itself is the bridge's, reached via MCP
    # sampling — no endpoint/model here. `enabled: false` runs the
    # collector+store with no pipeline (the behaviour without a pipeline).
    "llm": {
        "enabled": True,
        "significance_floor": 0.35,
        "resummarize_secs": 900,
        "summary_min_sources": 1,
        # In-memory window of the work queue. The queue itself is the archive:
        # every article still awaiting the model stays `new` (or
        # `summary_pending`) in the store, so overflowing this window — or a
        # restart — never loses one; the dispatcher refills from the store as
        # the window drains.
        "queue_max": 500,
        # How long an article may wait for the model (LLM down, rate limited,
        # busy) before it is dropped as `expired`. Bounds how stale a
        # recovered backlog can be when it finally summarizes and alerts.
        "queue_max_age_secs": 86400,
        # Successful sampling calls per UTC day for the news pipeline (gate,
        # summary, relevance, translation), subject profiles and the alert
        # dedupe judge.
        "daily_call_budget": 500000,
        # The event and forecast passes' own daily budget (0 = unlimited),
        # separate from daily_call_budget. A forecast revision pass is ~500
        # calls every 30 min; on the shared budget (5000/day) the revisions
        # spent it within ~5 h and left the pipeline model-less for the rest
        # of the day. Past this cap they run statistical-only until 00:00 UTC.
        "background_daily_call_budget": 2000,
        # Deadline for ONE sampling call. Generous on purpose: the bridge runs
        # sampling `exclusive`, so a request queues behind any in-flight user
        # turn, and its own LLM-request deadline is 600s. A short deadline here does
        # not save work — it just abandons a call the bridge is still running,
        # and three of those in a row cost us the sampling session.
        "request_timeout_secs": 180.0,
        # gpt-oss spends part of this budget in its reasoning channel. 320
        # regularly truncated the final JSON object; 600 (the y-news-wide
        # bridge_llm.REPLY_MAX_TOKENS) leaves room for medium-effort reasoning
        # and the compact reply. The bridge's sampling.max_tokens must allow it.
        "gate_max_tokens": 2000,
        "summary_max_tokens": 600,
        # Persisted per article, so no item can consume the LLM forever even
        # across y-news restarts. Counts only calls the model ANSWERED
        # (malformed or empty replies included); an outage — LLM down, timed
        # out, transport gone — leaves the article queued instead.
        "max_gate_attempts": 3,
        # subject profiles: one cached LLM paraphrase per watch subject
        # (y_news/subjects.py). The paraphrase is rendered into the relevance
        # prompt so the model scores against a described subject rather than
        # the user's four bare words, and the profile's terms let the
        # subject-blind pre-score and significance gate keep a story that is
        # plainly about a watched subject but not world news. Off = both stages
        # stay subject-blind and the prompt carries the raw phrase.
        "subject_profiles": True,
        # How long a profile is trusted before it is rebuilt. A subject's cast
        # of characters drifts over weeks (new commanders, new front lines), so
        # this is a refresh cadence, not a cache expiry: one call per subject
        # per week. 0 disables refreshing (build once, keep forever).
        "subject_profile_ttl_secs": 604800,
        "subject_profile_max_terms": 24,
        "subject_profile_max_tokens": 600,
        # When the summary reply omits `watches` for a subject whose own
        # profile terms ARE in the story, ask once more in a dedicated call.
        # This is the difference between a quiet watch and a silent one: a
        # small model juggling summary + events + relevance in one object drops
        # the relevance array often, and without this that reads as "not
        # relevant" forever. Bounded by the user's own subjects, not the feed.
        "relevance_backstop": True,
    },
    "collector": {
        # Every source is swept once per sweep_interval_secs, one in flight,
        # inter_source_delay_secs apart; keep sources × delay well under the
        # interval (42 feeds × ~1.5s + fetches ≈ 80s of a 300s cycle).
        "sweep_interval_secs": 300.0,
        "inter_source_delay_secs": [1.0, 2.0],
        "request_timeout_secs": 10.0,
        "min_source_interval_secs": 60.0,
        "backoff_max_secs": 900.0,
        # Admission window by published date (collector.CollectorConfig): a
        # source's first poll takes the last day; later polls take what came
        # out since its previous poll (less the overlap, for items a feed
        # lists late), at most max_lookback back after an outage.
        "first_poll_lookback_secs": 86400.0,
        "max_lookback_secs": 28800.0,
        "poll_overlap_secs": 3600.0,
        # Maximum response size on the wire and after gzip decoding.
        "max_body_bytes": 10 * 1024 * 1024,
    },
    # Alert gating. cooldown_secs: min spacing before an escalated story
    # re-fires; breaking_min_* define the global breaking threshold (a story
    # crossing it alerts every subscribed session, independent of any watch).
    "alerts": {
        # How long an alert stays deliverable. One the pump has not taken by
        # then (bridge down, no recipient session) is dropped, not sent late,
        # and the outbox is pruned on the same horizon.
        "max_age_secs": 86400,
        "cooldown_secs": 1800,
        "breaking_min_sources": 3,
        "breaking_min_severity": "warning",
        # break/escalate on publisher groups instead of raw feed count.
        "use_source_groups": False,
        # Cross-story content dedupe (two-signal; see alerts.fingerprint_duplicate).
        # dedup_similarity is the entity-overlap (who/where) prior — 0 disables
        # all cross-story dedupe. It is confirmed by either specific-headline
        # containment (dedup_headline_containment) or topic overlap
        # (dedup_topic_similarity); entity-less stories use the headline-only
        # fallback bar. Window tightened to 6h so entity-weighted matching does
        # not fuse distinct same-actor events across a day.
        "dedup_similarity": 0.5,
        # Weaker, asymmetric entity prior for the case Jaccard misses: a cluster
        # that absorbed an unrelated item carries a far larger entity bag than
        # the reprint of the same event, so the union sinks Jaccard under the
        # bar. Overlap coefficient >= this admits the pair, and only the
        # stronger headline bar (dedup_headline_fallback) may confirm it.
        "dedup_entity_containment": 0.6,
        "dedup_headline_containment": 0.4,
        "dedup_topic_similarity": 0.5,
        "dedup_headline_fallback": 0.6,
        "dedup_window_secs": 21600,  # 6h
        # Semantic same-event judge (alerts._semantic_dup): one cheap model call
        # that catches cross-language / fully-reworded duplicates lexical tokens
        # can't. On only where a Sampler is available; conservative (an unsure
        # verdict lets the alert through). max_candidates bounds the prompt size.
        "dedup_judge": True,
        "dedup_judge_max_candidates": 6,
        # default relevance floor a story must clear to alert a watch, on
        # the summarizer's 0-1 scale: 1.0 directly about the subject, 0.7 a
        # development in it, 0.5 a knock-on effect worth knowing about, 0.2 a
        # passing mention or the same country on an unrelated matter. 0.35
        # admits the first three plus the band between "passing mention" and
        # "knock-on" a model uses when it is unsure — the side to err on, since
        # a missed development cannot be recovered and an extra alert can be
        # ignored. A watch can override it with its own relevance_min.
        "relevance_min": 0.35,
        # A story that already alerted a watch re-fires for a NEW development
        # (a headline mostly unseen by that recipient for the story, not called
        # the same event by the dedupe judge), at most once per
        # development_min_secs. Without it a broad subject gets one alert per
        # long-lived cluster per day. See alerts.AlertConfig.
        "development_refire": True,
        "development_min_secs": 900,
        # Who a breaking broadcast (a big story matching NO watch) reaches, out
        # of the recipient list the bridge pump polls with. "off" (default):
        # nobody — alerts are opt-in, sent only for a subject a user asked to
        # watch, and only to the session that asked. "watchers": the polled
        # sessions holding any live watch (nobody when none does). "all": the
        # historic fan-out to every session the pump serves.
        "breaking_scope": "off",
    },
    # Optional follow-on modules. `query` gates the query tool
    # surface (news_search/news_story/news_digest from y_news/query_tools.py);
    # `events` gates the Event-ledger package (y_news/events/) and
    # `forecast` the forecasting package (y_news/forecast/, requires
    # events). Flag off (or module file absent) = tools simply not advertised;
    # nothing in the core imports them. Provenance seams live in core.
    "modules": {"query": False, "events": False, "forecast": False},
    # Optional-module knobs — loaded even when the packages are absent so operators can
    # stage config ahead of enabling the modules.
    "events": {
        "episode_window_days": 30,
        "snapshot_interval_secs": 900,
        "relation_llm_candidates_per_cycle": 5,
        "syndication_jaccard": 0.8,
        "max_events_per_summary": 2,
    },
    "forecast": {
        "families": ["confirmation", "escalation", "actor_action",
                     "new_actor", "volume", "duration"],
        "revision_interval_secs": 1800,
        "llm_weight": 0.25,
        "probability_cap": 0.97,
        "scenario_top_episodes": 3,
    },
    # Optional drop-ins beside config.json. Each *.json may be a list or an
    # object with a ``sources`` list. Missing directories are harmless.
    "sources_dir": "sources.d",
    "sources": [],
}


def load_config(path: str | os.PathLike | None = None) -> dict[str, Any]:
    """Load merged config dict (defaults ← file)."""
    cfg = deepcopy(_DEFAULTS)
    cfg_path = path or os.environ.get("Y_NEWS_CONFIG")
    if cfg_path and Path(cfg_path).exists():
        with open(cfg_path, "r", encoding="utf-8") as fh:
            loaded = json.load(fh)
        if not isinstance(loaded, dict):
            raise ValueError("y-news config root must be an object")
        for key, value in loaded.items():
            if isinstance(value, dict) and isinstance(cfg.get(key), dict):
                cfg[key].update(value)
            else:
                cfg[key] = value
        # Remember where the file lives so relative paths inside it (e.g.
        # mcp.instructions_file) resolve against the config, not the CWD.
        cfg["_config_dir"] = str(Path(cfg_path).resolve().parent)
    cfg.setdefault("_config_dir", str(Path.cwd()))
    return cfg


def mcp_settings(cfg: dict[str, Any]) -> dict[str, Any]:
    """ynews MCP server settings with defaults filled in.

    ``context_tokens`` is the calling model's context window; every tool
    result is sized to a share of it (``y_news.budget``). ``result_tokens``
    overrides that share outright (null = 2/3 of context_tokens: ~22k
    tokens, 64 KB, at 32768)."""
    block = {"enabled": True, "host": "127.0.0.1", "port": 8091, "path": "/mcp",
             "instructions_file": None, "context_tokens": 32768,
             "result_tokens": None}
    block.update(cfg.get("mcp", {}) or {})
    block["context_tokens"] = max(2048, int(block["context_tokens"] or 32768))
    if block["result_tokens"] is not None:
        block["result_tokens"] = max(1, int(block["result_tokens"]))
    # A relative instructions_file resolves against the config file's directory.
    instr = block.get("instructions_file")
    if instr and not Path(instr).is_absolute():
        block["instructions_file"] = str(
            Path(cfg.get("_config_dir", ".")) / instr)
    return block


def store_settings(cfg: dict[str, Any]) -> dict[str, Any]:
    """Store block with defaults; db_path resolves like
    instructions_file — against the config file's directory, not the CWD."""

    block = dict(_DEFAULTS["store"])
    block.update(cfg.get("store", {}) or {})
    db_path = Path(str(block["db_path"]))
    if not db_path.is_absolute():
        block["db_path"] = str(Path(cfg.get("_config_dir", ".")) / db_path)
    for key in ("raw_retention_days", "summary_retention_days",
                "prune_interval_secs"):
        block[key] = max(0.0, float(block[key]))
    return block


def llm_settings(cfg: dict[str, Any]) -> dict[str, Any]:
    """summary pipeline block with defaults; the model is the bridge's."""
    block = dict(_DEFAULTS["llm"])
    block.update(cfg.get("llm", {}) or {})
    block["enabled"] = bool(block.get("enabled", True))
    block["significance_floor"] = float(block.get("significance_floor", 0.35))
    block["request_timeout_secs"] = max(
        0.1, float(block.get("request_timeout_secs", 180.0)))
    for key in ("resummarize_secs", "summary_min_sources", "queue_max",
                "queue_max_age_secs",
                "daily_call_budget", "background_daily_call_budget",
                "gate_max_tokens", "summary_max_tokens",
                "max_gate_attempts", "subject_profile_ttl_secs",
                "subject_profile_max_terms", "subject_profile_max_tokens"):
        block[key] = int(block[key])
    block["max_gate_attempts"] = max(1, block["max_gate_attempts"])
    block["queue_max_age_secs"] = max(60, block["queue_max_age_secs"])
    block["subject_profile_ttl_secs"] = max(
        0, block["subject_profile_ttl_secs"])
    block["subject_profile_max_terms"] = max(
        1, block["subject_profile_max_terms"])
    block["subject_profile_max_tokens"] = max(
        64, block["subject_profile_max_tokens"])
    block["subject_profiles"] = bool(block.get("subject_profiles", True))
    block["relevance_backstop"] = bool(block.get("relevance_backstop", True))
    return block


def alerts_settings(cfg: dict[str, Any]) -> dict[str, Any]:
    """Alert block with defaults; severity clamped to a known
    level so a typo can't set an impossible breaking floor."""
    block = dict(_DEFAULTS["alerts"])
    block.update(cfg.get("alerts", {}) or {})
    block["max_age_secs"] = max(60, int(block.get("max_age_secs", 86400)))
    block["cooldown_secs"] = max(0, int(block.get("cooldown_secs", 1800)))
    block["breaking_min_sources"] = max(
        1, int(block.get("breaking_min_sources", 3)))
    sev = str(block.get("breaking_min_severity", "warning")).lower()
    block["breaking_min_severity"] = (
        sev if sev in ("info", "warning", "critical") else "warning")
    block["use_source_groups"] = bool(block.get("use_source_groups", False))
    # Clamp the dedupe thresholds to [0, 1]; dedup_similarity 0 disables
    # cross-story suppression entirely.
    def _unit(key: str, default: float) -> float:
        try:
            val = float(block.get(key, default))
        except (TypeError, ValueError):
            val = default
        return min(1.0, max(0.0, val))

    block["dedup_similarity"] = _unit("dedup_similarity", 0.5)
    block["dedup_entity_containment"] = _unit("dedup_entity_containment", 0.6)
    block["dedup_headline_containment"] = _unit("dedup_headline_containment", 0.4)
    block["dedup_headline_fallback"] = _unit("dedup_headline_fallback", 0.6)
    # Topic overlap is the coarsest (most aggressive) confirmation: same actors +
    # same topic label with no shared headline noun can fuse two distinct
    # same-category events (e.g. an earthquake and a wildfire in one country).
    # Allowed to exceed 1.0 so an operator can disable the topic path outright
    # (a Jaccard never exceeds 1.0) while keeping entity+headline dedupe.
    try:
        topic = float(block.get("dedup_topic_similarity", 0.5))
    except (TypeError, ValueError):
        topic = 0.5
    block["dedup_topic_similarity"] = min(2.0, max(0.0, topic))
    block["dedup_window_secs"] = max(0, int(block.get("dedup_window_secs", 21600)))
    block["dedup_judge"] = bool(block.get("dedup_judge", True))
    block["dedup_judge_max_candidates"] = max(
        1, int(block.get("dedup_judge_max_candidates", 6)))
    block["relevance_min"] = _unit("relevance_min", 0.35)
    block["development_refire"] = bool(block.get("development_refire", True))
    block["development_min_secs"] = max(
        0, int(block.get("development_min_secs", 900)))
    # A typo must never widen the audience: anything unknown means "off".
    scope = str(block.get("breaking_scope", "off")).strip().lower()
    block["breaking_scope"] = (scope if scope in ("off", "watchers", "all")
                               else "off")
    return block


def modules_settings(cfg: dict[str, Any]) -> dict[str, bool]:
    """Optional-module flags with defaults; strictly boolean.
    ``forecast`` implies ``events`` (the registry reads the ledger)."""
    block = dict(_DEFAULTS["modules"])
    block.update(cfg.get("modules", {}) or {})
    out = {"query": bool(block.get("query")),
           "events": bool(block.get("events")),
           "forecast": bool(block.get("forecast"))}
    if out["forecast"]:
        out["events"] = True
    return out


def events_settings(cfg: dict[str, Any]) -> dict[str, Any]:
    """events-module knobs with defaults (harmless without the events package)."""
    block = dict(_DEFAULTS["events"])
    block.update(cfg.get("events", {}) or {})
    block["episode_window_days"] = max(
        1, int(block.get("episode_window_days", 30)))
    block["snapshot_interval_secs"] = max(
        60, int(block.get("snapshot_interval_secs", 900)))
    block["relation_llm_candidates_per_cycle"] = max(
        0, int(block.get("relation_llm_candidates_per_cycle", 5)))
    block["syndication_jaccard"] = min(
        1.0, max(0.0, float(block.get("syndication_jaccard", 0.8))))
    block["max_events_per_summary"] = max(
        1, min(4, int(block.get("max_events_per_summary", 2))))
    return block


def forecast_settings(cfg: dict[str, Any]) -> dict[str, Any]:
    """forecast-module knobs with defaults (harmless without the forecast package)."""
    block = dict(_DEFAULTS["forecast"])
    block.update(cfg.get("forecast", {}) or {})
    families = block.get("families") or []
    if not isinstance(families, list):
        families = list(_DEFAULTS["forecast"]["families"])
    block["families"] = [str(f) for f in families]
    block["revision_interval_secs"] = max(
        60, int(block.get("revision_interval_secs", 1800)))
    block["llm_weight"] = min(
        1.0, max(0.0, float(block.get("llm_weight", 0.25))))
    block["probability_cap"] = min(
        0.999, max(0.5, float(block.get("probability_cap", 0.97))))
    block["scenario_top_episodes"] = max(
        0, int(block.get("scenario_top_episodes", 3)))
    return block


def sources_config(cfg: dict[str, Any]) -> list[dict[str, Any]]:
    """Return inline plus sorted ``sources.d`` source blocks."""

    blocks = list(cfg.get("sources", []) or [])
    source_dir = cfg.get("sources_dir")
    if not source_dir:
        return blocks
    directory = Path(str(source_dir))
    if not directory.is_absolute():
        directory = Path(cfg.get("_config_dir", ".")) / directory
    if not directory.exists():
        return blocks
    if not directory.is_dir():
        raise ValueError(f"sources_dir is not a directory: {directory}")
    for path in sorted(directory.glob("*.json")):
        try:
            with open(path, "r", encoding="utf-8") as fh:
                payload = json.load(fh)
            extra = payload.get("sources") if isinstance(payload, dict) else payload
            if not isinstance(extra, list):
                raise ValueError("expected a list or an object with sources[]")
            blocks.extend(extra)
        except (OSError, json.JSONDecodeError, ValueError) as exc:
            # One bad optional drop-in must not erase the valid catalog.
            log.warning("source drop-in %s ignored: %s", path, exc)
    return blocks


def collector_config(cfg: dict[str, Any]) -> CollectorConfig:
    """Project the merged ``collector`` block onto :class:`CollectorConfig`."""

    block = dict(cfg.get("collector", {}) or {})
    delay = block.get("inter_source_delay_secs", [1.0, 2.0])
    if not isinstance(delay, (list, tuple)) or len(delay) != 2:
        raise ValueError("collector.inter_source_delay_secs must have two values")
    return CollectorConfig(
        inter_source_delay_secs=(float(delay[0]), float(delay[1])),
        request_timeout_secs=float(block.get("request_timeout_secs", 10.0)),
        min_source_interval_secs=float(
            block.get("min_source_interval_secs", 60.0)),
        backoff_max_secs=float(block.get("backoff_max_secs", 900.0)),
        sweep_interval_secs=float(block.get("sweep_interval_secs", 300.0)),
        first_poll_lookback_secs=float(
            block.get("first_poll_lookback_secs", 86400.0)),
        max_lookback_secs=float(block.get("max_lookback_secs", 28800.0)),
        poll_overlap_secs=float(block.get("poll_overlap_secs", 3600.0)),
        # Validated (positive integer, else the default) by CollectorConfig.
        max_body_bytes=block.get("max_body_bytes", 10 * 1024 * 1024),
    )
