# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Y-News collector + store + Streamable-HTTP MCP entrypoint.

The sequential collector and MCP server share one asyncio loop. The collector
persists every new article to the SQLite archive (writes stay on the loop
thread — the single-writer rule); tool calls read the archive over their
own per-thread connections and never perform upstream network I/O.

    python3 -m y_news.main [--config path/to/config.json]
"""

from __future__ import annotations

import argparse
import asyncio
import logging
import os
import signal
import sys
import time
from pathlib import Path

# Allow running as `python3 -m y_news.main` from the package dir or repo.
_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import budget  # noqa: E402
from y_news import config as cfgmod  # noqa: E402
from y_news.alerts import AlertConfig, AlertGate, AlertMatcher  # noqa: E402
from y_news.collector import Collector  # noqa: E402
from y_news.mcp_server import (  # noqa: E402
    NewsMcpService, build_server, load_instructions, serve)
from y_news.bridge_llm import SamplingDispatcher, SessionSampler  # noqa: E402
from y_news.sources import (  # noqa: E402
    SourceConfigurationError, build_source)
from y_news.store import Store  # noqa: E402
from y_news.subjects import SubjectProfiles  # noqa: E402

log = logging.getLogger("y_news")

_HEALTH_PERSIST_SECS = 60.0


async def _store_maintenance(store: Store, collector: Collector,
                             store_cfg: dict, *,
                             alert_max_age_secs: int | None = None,
                             event_module=None, forecast_module=None,
                             subject_profiles=None) -> None:
    """Persist collector health each minute; prune on the configured cadence;
    refresh the subject profiles; run the event-ledger and forecast
    maintenance passes when those modules are enabled.

    Runs on the shared loop so its writes stay on the same thread (and thus
    the same connection) as the collector's article writes. The optional modules
    throttle themselves internally (snapshot / revision intervals), so a 60 s
    tick is a cheap no-op when nothing is due. Subject profiling is likewise a
    no-op unless a watch was added or one has aged past its TTL — this is also
    where a profile missed at startup (bridge not yet connected) is picked up.
    """
    prune_interval = store_cfg["prune_interval_secs"]
    last_prune = 0.0
    while True:
        await asyncio.sleep(_HEALTH_PERSIST_SECS)
        try:
            store.upsert_source_health(collector.source_health())
            now = time.time()
            if prune_interval > 0 and now - last_prune >= prune_interval:
                counts = store.prune(
                    now=now,
                    raw_retention_days=store_cfg["raw_retention_days"],
                    summary_retention_days=store_cfg["summary_retention_days"],
                    alert_retention_secs=alert_max_age_secs)
                last_prune = now
                if any(counts.values()):
                    log.info("store prune: %s", counts)
            if subject_profiles is not None:
                sp = await subject_profiles.maintain()
                if sp["profiled"] or sp["dropped"]:
                    log.info("subject profiles: %s", sp)
            if event_module is not None:
                ev = await event_module.maintain()
                if any(ev.values()):
                    log.debug("event maintenance: %s", ev)
            if forecast_module is not None:
                fc = await forecast_module.maintain()
                if any(fc.values()):
                    log.info("forecast maintenance: %s", fc)
        except asyncio.CancelledError:
            raise
        except Exception:  # maintenance must never kill the service
            log.exception("store maintenance pass failed")


def _build_sources(cfg) -> list:
    """Construct valid source adapters without letting one bad block sink collection."""

    blocks = cfgmod.sources_config(cfg)
    sources = []
    names: set[str] = set()
    for index, block in enumerate(blocks):
        try:
            source = build_source(block)
            if source.name in names:
                raise SourceConfigurationError(
                    f"duplicate source name {source.name!r}")
        except (SourceConfigurationError, TypeError, ValueError) as exc:
            log.error("source block %d ignored: %s", index, exc)
            continue
        names.add(source.name)
        sources.append(source)
    return sources


async def run(config_path: str | None) -> None:
    cfg = cfgmod.load_config(config_path)
    mcp_cfg = cfgmod.mcp_settings(cfg)
    # Before any tool is registered: every result is sized to this budget.
    result_bytes = budget.configure(mcp_cfg["context_tokens"],
                                    mcp_cfg["result_tokens"])
    log.info("tool results sized for a %d-token context (<= %d bytes each)",
             mcp_cfg["context_tokens"], result_bytes)
    store_cfg = cfgmod.store_settings(cfg)
    llm_cfg = cfgmod.llm_settings(cfg)
    # Read here, not just inside the pipeline branch: news_wait_alert resolves a
    # breaking broadcast's audience from `breaking_scope` whether or not the
    # sampling pipeline that produces those alerts is enabled in this process.
    alert_cfg = cfgmod.alerts_settings(cfg)
    sources = _build_sources(cfg)

    # thread_local: the collector loop thread is the single writer; the MCP
    # server's thread-pool tool calls each read over their own connection.
    store = Store(store_cfg["db_path"], thread_local=True).open()

    # The summary dispatcher is built below (it needs the service for its sampling
    # session). on_articles late-binds it so a new article is both archived and
    # queued for the pipeline in one collector callback.
    dispatcher: SamplingDispatcher | None = None

    def on_articles(headlines: list) -> list:
        new = store.write_articles(headlines)
        if dispatcher is not None and new:
            dispatcher.enqueue_headlines(new)
        return new

    seen_ttl = store_cfg["raw_retention_days"] * 86400
    seen_cutoff = int(time.time() - seen_ttl)
    collector = await Collector(
        cfgmod.collector_config(cfg), sources,
        on_articles=on_articles,
        seen_ids=store.recent_article_ids(since_ts=seen_cutoff),
        seen_titles=store.recent_source_titles(since_ts=seen_cutoff),
        seen_ttl_secs=seen_ttl,
        # Where each source's admission window resumes: its last successful
        # poll before this start. None on a new archive — the last day.
        last_success=store.source_last_success()).open()
    service = NewsMcpService(
        sources=sources, health_provider=collector.source_health, store=store,
        pipeline_stats=lambda: dispatcher.stats if dispatcher else None,
        breaking_scope=alert_cfg["breaking_scope"],
        alert_max_age_secs=alert_cfg["max_age_secs"])
    log.info("store: %s (%d archived article(s))", store_cfg["db_path"],
             store.stats()["articles"])

    sampler = None  # set when the summary pipeline is enabled; None keeps the optional modules read-only
    # The event/forecast passes' view of `sampler`: same channel, own budget.
    background_sampler = None
    profiles = None  # subject profiles; None keeps every stage subject-blind
    if llm_cfg["enabled"]:
        weights = {s.spec.name: s.spec.weight for s in sources}
        sampler = SessionSampler(service.current_session,
                                 daily_call_budget=llm_cfg["daily_call_budget"],
                                 request_timeout_secs=
                                 llm_cfg["request_timeout_secs"],
                                 session_invalidator=service.clear_session)
        # The service borrows the same sampler (and thus the same daily budget)
        service.attach_sampler(sampler)
        background_sampler = sampler.budgeted(
            "background", llm_cfg["background_daily_call_budget"])

        # the alert matcher runs on every recorded summary — subject matches
        # + the global breaking threshold, gated to one alert per story — and
        # pushes findings onto the service's news_wait_alert queue. Subject
        # matching reads the relevance scores the summarizer already produced;
        # the sampler it still holds is for the same-event dedupe judge.
        gate = AlertGate(store, AlertConfig(
            cooldown_secs=alert_cfg["cooldown_secs"],
            breaking_min_sources=alert_cfg["breaking_min_sources"],
            breaking_min_severity=alert_cfg["breaking_min_severity"],
            use_source_groups=alert_cfg["use_source_groups"],
            dedup_similarity=alert_cfg["dedup_similarity"],
            dedup_entity_containment=alert_cfg["dedup_entity_containment"],
            dedup_headline_containment=alert_cfg["dedup_headline_containment"],
            dedup_topic_similarity=alert_cfg["dedup_topic_similarity"],
            dedup_headline_fallback=alert_cfg["dedup_headline_fallback"],
            dedup_window_secs=alert_cfg["dedup_window_secs"],
            dedup_judge=alert_cfg["dedup_judge"],
            dedup_judge_max_candidates=alert_cfg["dedup_judge_max_candidates"],
            relevance_min=alert_cfg["relevance_min"],
            development_refire=alert_cfg["development_refire"],
            development_min_secs=alert_cfg["development_min_secs"],
            breaking=alert_cfg["breaking_scope"] != "off"))
        matcher = AlertMatcher(store, gate, gate.cfg, service.push_alert,
                               clock=time.time, sampler=sampler)

        # name → SourceSpec so summary payloads can count publisher
        # groups (bbc-world + bbc-mundo → 1 group, not 2 feeds).
        source_catalog = {s.spec.name: s.spec for s in sources}

        # one cached LLM paraphrase per watch subject. The pipeline reads
        # this cache synchronously; only the maintenance tick refreshes it.
        if llm_cfg["subject_profiles"]:
            profiles = SubjectProfiles(
                store, sampler,
                ttl_secs=llm_cfg["subject_profile_ttl_secs"],
                max_terms=llm_cfg["subject_profile_max_terms"],
                max_tokens=llm_cfg["subject_profile_max_tokens"])
            profiles.load()

        dispatcher = SamplingDispatcher(
            store, sampler, source_weights=weights,
            significance_floor=llm_cfg["significance_floor"],
            resummarize_secs=llm_cfg["resummarize_secs"],
            summary_min_sources=llm_cfg["summary_min_sources"],
            queue_max=llm_cfg["queue_max"],
            gate_max_tokens=llm_cfg["gate_max_tokens"],
            summary_max_tokens=llm_cfg["summary_max_tokens"],
            max_gate_attempts=llm_cfg["max_gate_attempts"],
            on_summary=matcher.on_summary,
            source_catalog=source_catalog,
            subject_profiles=profiles,
            relevance_backstop=llm_cfg["relevance_backstop"],
            max_age_secs=llm_cfg["queue_max_age_secs"])
        # Resume articles archived but never finished (bridge or model was
        # away), up to the queue's age limit; the rest follow as it drains.
        seeded = dispatcher.resume_pending()
        log.info("summary pipeline enabled (budget=%d/day, background=%d/day, "
                 "%d pending seeded); "
                 "alerts on (cooldown=%ds, breaking>=%s/%d %s, "
                 "relevance>=%.2f, profiles=%s, backstop=%s)",
                 llm_cfg["daily_call_budget"],
                 llm_cfg["background_daily_call_budget"], seeded,
                 alert_cfg["cooldown_secs"], alert_cfg["breaking_min_severity"],
                 alert_cfg["breaking_min_sources"],
                 ("publisher groups" if alert_cfg["use_source_groups"]
                  else "feeds"),
                 alert_cfg["relevance_min"],
                 "on" if profiles is not None else "off",
                 "on" if llm_cfg["relevance_backstop"] else "off")
    else:
        log.info("summary pipeline disabled; collector+store only "
                 "(news_watch stores watches but nothing fires them)")

    # The served persona: mcp.instructions_file when configured, else the
    # compiled _PERSONA. Either way it reaches the llm_bridge as the MCP
    # initialize `instructions` and becomes the /ynews system prompt.
    instructions = None
    if mcp_cfg.get("instructions_file"):
        instructions = load_instructions(mcp_cfg["instructions_file"])
        if instructions:
            log.info("ynews persona from %s", mcp_cfg["instructions_file"])

    server_task: asyncio.Task | None = None
    event_module = None      # event-ledger handle (ingest hook + maintenance)
    forecast_module = None   # forecast handle (engine + scenarios + watches)
    if mcp_cfg["enabled"]:
        mcp = build_server(service, host=mcp_cfg["host"], port=mcp_cfg["port"],
                           path=mcp_cfg["path"], instructions=instructions)
        # Optional Query module: registered onto the same FastMCP
        # server behind modules.query. The core never imports it — an absent
        # module (or an off flag) just means the tools are not advertised.
        modules = cfgmod.modules_settings(cfg)
        if modules["query"]:
            try:
                from y_news.query_tools import register_query_tools
                register_query_tools(mcp, service, store)
                log.info("query module enabled "
                         "(news_search/news_story/news_digest)")
            except ImportError:
                log.warning("modules.query is enabled but "
                            "y_news/query_tools.py is absent; skipping")

        # Event ledger + forecasting. Registered on the same
        # FastMCP server behind modules.events / modules.forecast, before the
        # pipeline task starts consuming the queue (so the dispatcher can be
        # wired to the ledger ingest hook and the events-extraction prompt).
        event_module = None
        if modules["events"]:
            from y_news.events import register_event_module
            from y_news.events.extract import events_prompt
            events_cfg = cfgmod.events_settings(cfg)
            source_catalog = {s.spec.name: s.spec for s in sources}
            event_module = register_event_module(
                mcp, store, cfg=events_cfg, sampler=background_sampler,
                source_catalog=source_catalog)
            if dispatcher is not None:
                dispatcher.add_summary_hook(event_module.on_summary)
                dispatcher.enable_event_extraction(
                    events_prompt(events_cfg["max_events_per_summary"]),
                    events_cfg["max_events_per_summary"])
            log.info("event ledger on (episode window=%dd, "
                     "extract<=%d events/summary)",
                     events_cfg["episode_window_days"],
                     events_cfg["max_events_per_summary"])
        if modules["forecast"] and event_module is not None:
            from y_news.forecast import register_forecast_module
            fc_cfg = {**cfgmod.events_settings(cfg),
                      **cfgmod.forecast_settings(cfg)}
            forecast_module = register_forecast_module(
                mcp, store, event_module.ledger, cfg=fc_cfg,
                sampler=background_sampler)
            log.info("forecast module on (families=%s, revise=%ds)",
                     ",".join(fc_cfg["families"]),
                     fc_cfg["revision_interval_secs"])
        server_task = asyncio.create_task(serve(mcp), name="ynews")
        log.info("ynews on http://%s:%s%s  (sources=%d)",
                 mcp_cfg["host"], mcp_cfg["port"], mcp_cfg["path"],
                 len(service.source_names))
    else:
        log.info("ynews MCP server disabled; collector remains active")
    log.info("collector active: %d configured source(s), %d enabled",
             len(sources), sum(1 for source in sources if source.spec.enabled))

    # Stop cleanly on the server task failing (e.g. port already in use) or on a
    # termination signal.
    def _on_server_done(task: asyncio.Task) -> None:
        if task.cancelled():
            return
        exc = task.exception()
        if exc is not None:
            log.error("ynews server exited (%s: %s); is port %s already in use?",
                      type(exc).__name__, exc, mcp_cfg["port"])
        collector.stop()

    if server_task is not None:
        server_task.add_done_callback(_on_server_done)

    loop = asyncio.get_running_loop()
    for sig in (signal.SIGINT, signal.SIGTERM):
        try:
            loop.add_signal_handler(sig, collector.stop)
        except NotImplementedError:
            pass  # signal handlers unsupported (e.g. Windows) — Ctrl-C still raises

    maintenance_task = asyncio.create_task(
        _store_maintenance(store, collector, store_cfg,
                           alert_max_age_secs=alert_cfg["max_age_secs"],
                           event_module=event_module,
                           forecast_module=forecast_module,
                           subject_profiles=profiles),
        name="ynews-store")
    pipeline_task: asyncio.Task | None = None
    if dispatcher is not None:
        pipeline_task = asyncio.create_task(dispatcher.run(), name="ynews-llm")

    try:
        await collector.run()
    finally:
        if dispatcher is not None:
            dispatcher.stop()
        for task in (server_task, maintenance_task, pipeline_task):
            if task is None:
                continue
            task.cancel()
            try:
                await task
            except asyncio.CancelledError:
                pass
        await collector.aclose()
        store.close()
        log.info("y_news stopped")


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Y-News ynews MCP service")
    parser.add_argument("--config", default="config.json", help="path to config.json")
    parser.add_argument("--verbose", "-v", action="store_true", help="debug logging")
    parser.add_argument(
        "--log-dir", default="",
        help="append stderr/stdout to DIR/y-news.err.log and DIR/y-news.out.log "
             "(the Windows scheduled task uses this; systemd and launchd redirect "
             "the streams themselves)")
    args = parser.parse_args(argv)

    if args.log_dir:
        os.makedirs(args.log_dir, exist_ok=True)
        # Line-buffered, so the log is current while the service runs.
        sys.stderr = open(os.path.join(args.log_dir, "y-news.err.log"), "a",
                          encoding="utf-8", buffering=1)
        sys.stdout = open(os.path.join(args.log_dir, "y-news.out.log"), "a",
                          encoding="utf-8", buffering=1)

    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s: %(message)s",
        stream=sys.stderr,
    )
    # httpx logs every request's full URL at INFO, and a JSON source's API key
    # may be in its query string. Their warnings and errors still show.
    for noisy in ("httpx", "httpcore"):
        logging.getLogger(noisy).setLevel(logging.WARNING)
    try:
        asyncio.run(run(args.config))
    except KeyboardInterrupt:
        pass
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
