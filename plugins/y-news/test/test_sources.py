# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Source-adapter and catalog tests (all upstream I/O is faked)."""

from __future__ import annotations

import gzip
import itertools
import json
import sys
from pathlib import Path

import httpx
import pytest

_ROOT = Path(__file__).resolve().parent.parent
if str(_ROOT) not in sys.path:
    sys.path.insert(0, str(_ROOT))

from y_news import config as cfgmod  # noqa: E402
from y_news.collector import Collector, CollectorConfig  # noqa: E402
from y_news.sources import (  # noqa: E402
    DEFAULT_MAX_BODY_BYTES, BodyTooLargeError, GdeltSource, JsonSource,
    McpSource, RssSource, SourceSpec, build_source, count_source_groups,
    format_news_time, source_group_of, stable_headline_id)

BASE = 1_700_000_000


class _Response:
    """A streamed response: ``chunks`` (any iterable, endless included), else
    ``content`` (or ``payload`` as JSON) in one chunk."""

    def __init__(self, *, status=200, content=b"", payload=None, headers=None,
                 chunks=None):
        self.status_code = status
        if payload is not None:
            content = json.dumps(payload).encode("utf-8")
        self._chunks = chunks if chunks is not None else [content]
        self.headers = headers or {}
        self.bytes_read = 0
        self.next_request = None

    async def aiter_raw(self):
        for chunk in self._chunks:
            self.bytes_read += len(chunk)
            yield chunk

    async def aclose(self):
        return None


class _Client:
    max_redirects = 20
    auth = None

    def __init__(self, *responses):
        self.responses = list(responses)
        self.calls = []

    def build_request(self, method, url, **kwargs):
        assert method == "GET"
        self.calls.append((url, kwargs))
        return url

    async def send(self, request, *, stream, follow_redirects, auth):
        assert stream and not follow_redirects
        return self.responses.pop(0)


def _spec(kind="rss", **options):
    return SourceSpec.from_block({
        "name": "fixture", "kind": kind, "url": "https://example.test/feed",
        "language": "de", "region": "DE", **options,
    })


@pytest.mark.asyncio
async def test_rss_normalizes_ids_text_dates_and_conditional_get():
    pytest.importorskip("feedparser")
    body = b"""<?xml version="1.0" encoding="UTF-8"?>
    <rss version="2.0"><channel><title>Fixture</title>
      <item><guid>story-1</guid><title>Ein &amp;amp; &lt;b&gt;Test&lt;/b&gt;</title>
        <link>https://example.test/1</link>
        <description><![CDATA[<p>Short <b>summary</b>.</p>]]></description>
        <pubDate>Tue, 14 Nov 2023 22:13:20 GMT</pubDate></item>
    </channel></rss>"""
    client = _Client(
        _Response(content=body,
                  headers={"ETag": '"abc"', "Last-Modified": "yesterday"}),
        _Response(status=304),
    )
    source = RssSource(_spec())

    first = await source.fetch(client, timeout=2)
    assert first.raw_count == 1
    assert len(first.headlines) == 1
    item = first.headlines[0]
    assert item["id"] == stable_headline_id("fixture", "story-1")
    assert item["title"] == "Ein & Test"
    assert item["summary"] == "Short summary ."
    assert item["published"] == BASE
    assert item["published_date_only"] is False
    assert item["language"] == "de" and item["region"] == "DE"

    second = await source.fetch(client, timeout=2)
    assert second.not_modified is True and second.headlines == []
    sent = client.calls[1][1]["headers"]
    assert sent["If-None-Match"] == '"abc"'
    assert sent["If-Modified-Since"] == "yesterday"


@pytest.mark.asyncio
async def test_rss_marks_dates_without_a_time_and_leaves_undated_items_bare():
    """A feed date with no time of day is kept as that calendar date and
    flagged, so it is never shown as midnight; an item with no date at all
    carries none (the collector refuses it)."""
    pytest.importorskip("feedparser")
    body = b"""<?xml version="1.0" encoding="UTF-8"?>
    <rss version="2.0" xmlns:dc="http://purl.org/dc/elements/1.1/">
      <channel><title>Fixture</title>
      <item><guid>day</guid><title>Dated by day</title>
        <link>https://example.test/day</link><dc:date>2026-11-18</dc:date></item>
      <item><guid>live</guid><title>Live page</title>
        <link>https://example.test/live</link></item>
    </channel></rss>"""
    batch = await RssSource(_spec()).fetch(
        _Client(_Response(content=body)), timeout=2)
    items = {h["title"]: h for h in batch.headlines}
    day = items["Dated by day"]
    assert day["published"] == 1_794_960_000          # 2026-11-18 00:00 UTC
    assert day["published_date_only"] is True
    assert items["Live page"]["published"] is None
    assert items["Live page"]["published_date_only"] is False


def test_format_news_time_gives_date_and_time_or_the_date_alone():
    from datetime import timedelta, timezone
    pst = timezone(timedelta(hours=-8), "PST")
    assert format_news_time(BASE, tz=timezone.utc) == "2023-11-14 22:13 UTC"
    assert format_news_time(BASE, tz=pst) == "2023-11-14 14:13 PST"
    # A date-only item is midnight UTC of its day: printed in UTC, so a zone
    # west of Greenwich does not turn it into the day before.
    assert format_news_time(1_794_960_000, True, tz=pst) == "2026-11-18"
    # Host zone by default — still a date, a time and a zone.
    assert format_news_time(BASE).startswith("2023-11-1")
    assert format_news_time(None) is None
    assert format_news_time("garbage") is None


@pytest.mark.asyncio
async def test_json_adapter_supports_paths_and_env_api_key(monkeypatch):
    monkeypatch.setenv("FIXTURE_NEWS_KEY", "secret-value")
    source = JsonSource(_spec(
        "json", language="auto", region=None,
        items_path="data.items", api_key_env="FIXTURE_NEWS_KEY",
        api_key_header="X-Api-Key",
        fields={"id": "uuid", "title": "headline", "url": "link",
                "summary": "dek", "published": "when",
                "language": "lang", "region": "country"},
    ))
    client = _Client(_Response(payload={"data": {"items": [{
        "uuid": "remote-1", "headline": "World event",
        "link": "https://example.test/story", "dek": "Details",
        "when": "2023-11-14T22:13:20Z", "lang": "fr", "country": "fr",
    }]}}))

    batch = await source.fetch(client, timeout=2)
    assert batch.raw_count == 1
    assert batch.headlines[0]["language"] == "fr"
    assert batch.headlines[0]["region"] == "FR"
    assert batch.headlines[0]["published"] == BASE
    assert client.calls[0][1]["headers"]["X-Api-Key"] == "secret-value"
    assert "secret-value" not in repr(source.spec.options)


@pytest.mark.asyncio
async def test_gdelt_adapter_builds_query_and_normalizes_articles():
    source = GdeltSource(_spec(
        "gdelt", language="en", region=None,
        query="theme:EARTHQUAKE", max_records=25,
    ))
    client = _Client(_Response(payload={"articles": [{
        "title": "Major earthquake", "url": "https://wire.test/q",
        "seendate": "20231114T221320Z", "sourcecountry": "Japan",
    }]}))
    batch = await source.fetch(client, timeout=2)
    params = client.calls[0][1]["params"]
    assert params["query"] == "theme:EARTHQUAKE"
    assert params["maxrecords"] == 25 and params["format"] == "json"
    assert params["timespan"] == "1h"
    assert batch.headlines[0]["published"] == BASE
    assert batch.headlines[0]["region"] == "Japan"


@pytest.mark.asyncio
async def test_mcp_adapter_maps_structured_headlines():
    calls = []

    async def call_tool(tool, arguments):
        calls.append((tool, arguments))
        return {"headlines": [{
            "id": "remote", "title": "Remote headline",
            "url": "https://remote.test/1", "summary": "Remote summary",
            "published": BASE,
        }]}

    source = McpSource(SourceSpec.from_block({
        "name": "remote-mcp", "kind": "mcp",
        "url": "https://remote.test/mcp", "language": "en",
        "tool": "wire_headlines", "arguments": {"region": "EU"},
    }), call_tool=call_tool)
    batch = await source.fetch(None, timeout=1)
    assert calls == [("wire_headlines", {"region": "EU"})]
    assert batch.headlines[0]["source"] == "remote-mcp"
    assert batch.headlines[0]["id"] == stable_headline_id(
        "remote-mcp", "remote")


def test_build_source_dispatches_atom_as_rss():
    source = build_source({
        "name": "atom", "kind": "atom", "url": "https://example.test/a",
    })
    assert isinstance(source, RssSource)


def test_default_catalog_has_30_plus_enabled_and_launch_languages():
    config_path = _ROOT / "config.json"
    cfg = cfgmod.load_config(config_path)
    sources = cfgmod.sources_config(cfg)
    assert len(sources) >= 30
    assert sum(bool(item.get("enabled", True)) for item in sources) >= 30
    assert {"en", "de", "fr", "es", "ru", "ar", "zh", "ja"} <= {
        item["language"] for item in sources}
    assert len({item["name"] for item in sources}) == len(sources)
    assert len([build_source(item) for item in sources]) == len(sources)


def test_source_spec_group_origin_defaults_and_catalog_tags():
    # Absent fields → group=name, origin=independent_domestic.
    bare = SourceSpec.from_block({
        "name": "solo", "kind": "rss", "url": "https://example.test/f",
    })
    assert bare.group == "solo"
    assert bare.origin == "independent_domestic"

    tagged = SourceSpec.from_block({
        "name": "bbc-mundo", "kind": "rss", "url": "https://example.test/f",
        "group": "bbc", "origin": "independent_foreign",
    })
    assert tagged.group == "bbc"
    assert tagged.origin == "independent_foreign"

    # Bad origin falls back rather than rejecting the catalog entry.
    bad = SourceSpec.from_block({
        "name": "x", "kind": "rss", "url": "https://example.test/f",
        "origin": "not-a-class",
    })
    assert bad.origin == "independent_domestic"

    catalog = {
        "bbc-world": SourceSpec.from_block({
            "name": "bbc-world", "kind": "rss",
            "url": "https://example.test/a", "group": "bbc",
        }),
        "bbc-mundo": SourceSpec.from_block({
            "name": "bbc-mundo", "kind": "rss",
            "url": "https://example.test/b", "group": "bbc",
        }),
        "dw-en-top": SourceSpec.from_block({
            "name": "dw-en-top", "kind": "rss",
            "url": "https://example.test/c", "group": "dw",
        }),
    }
    assert source_group_of("bbc-mundo", catalog) == "bbc"
    # Three feeds, two publishers.
    assert count_source_groups(
        ["bbc-world", "bbc-mundo", "dw-en-top"], catalog) == 2

    # Shipped catalog collapses the BBC language family.
    cfg = cfgmod.load_config(_ROOT / "config.json")
    built = {s["name"]: SourceSpec.from_block(s)
             for s in cfgmod.sources_config(cfg)}
    bbc = {n for n, s in built.items() if s.group == "bbc"}
    assert "bbc-world" in bbc and "bbc-mundo" in bbc and "bbc-arabic" in bbc


def test_sources_dir_dropins_are_merged_in_sorted_order(tmp_path):
    (tmp_path / "sources.d").mkdir()
    (tmp_path / "sources.d" / "b.json").write_text(json.dumps({"sources": [
        {"name": "b"}]}))
    (tmp_path / "sources.d" / "a.json").write_text(json.dumps([
        {"name": "a"}]))
    config_path = tmp_path / "config.json"
    config_path.write_text(json.dumps({"sources": [{"name": "inline"}]}))
    cfg = cfgmod.load_config(config_path)
    assert [item["name"] for item in cfgmod.sources_config(cfg)] == [
        "inline", "a", "b"]


# -- download cap ---------------------------------------------------------

_RSS_ONE = b"""<?xml version="1.0" encoding="UTF-8"?>
<rss version="2.0"><channel><title>Fixture</title>
  <item><guid>capped</guid><title>Within the cap</title>
    <link>https://example.test/c</link>
    <pubDate>Tue, 14 Nov 2023 22:13:20 GMT</pubDate></item>
</channel></rss>"""


@pytest.mark.asyncio
async def test_body_up_to_the_cap_parses_as_before():
    pytest.importorskip("feedparser")
    source = RssSource(_spec())
    assert source.max_body_bytes == DEFAULT_MAX_BODY_BYTES
    source.max_body_bytes = len(_RSS_ONE)  # exactly at the cap is allowed
    half = len(_RSS_ONE) // 2
    batch = await source.fetch(_Client(_Response(
        chunks=[_RSS_ONE[:half], _RSS_ONE[half:]])), timeout=2)
    assert [h["title"] for h in batch.headlines] == ["Within the cap"]


@pytest.mark.asyncio
async def test_body_over_the_cap_is_refused_without_reading_it_all(caplog):
    source = JsonSource(_spec("json", api_key_env=None))
    source.max_body_bytes = 4096
    endless = _Response(chunks=itertools.repeat(b"x" * 1024))
    with pytest.raises(BodyTooLargeError):
        await source.fetch(_Client(endless), timeout=2)
    assert endless.bytes_read <= 4096 + 1024  # stopped at the first chunk past it
    assert "fixture" in caplog.text and "4096" in caplog.text
    assert "example.test" not in caplog.text  # never the URL (it may hold a key)


@pytest.mark.asyncio
async def test_declared_length_over_the_cap_reads_nothing():
    source = RssSource(_spec())
    source.max_body_bytes = 100
    response = _Response(content=b"x" * 50,
                         headers={"Content-Length": "1000000"})
    with pytest.raises(BodyTooLargeError):
        await source.fetch(_Client(response), timeout=2)
    assert response.bytes_read == 0


@pytest.mark.asyncio
async def test_redirect_body_is_closed_without_being_read():
    class RedirectBody(httpx.AsyncByteStream):
        closed = False

        async def __aiter__(self):
            pytest.fail("the redirect body must not be read")
            yield b""

        async def aclose(self):
            self.closed = True

    intermediate = RedirectBody()

    def respond(request):
        if request.url.path == "/feed":
            return httpx.Response(302, headers={"Location": "/next"}, stream=intermediate)
        assert request.url.path == "/next"
        return httpx.Response(304)

    async with httpx.AsyncClient(transport=httpx.MockTransport(respond)) as client:
        result = await RssSource(_spec()).fetch(client, timeout=2)
    assert result.not_modified
    assert intermediate.closed


@pytest.mark.asyncio
async def test_gzip_is_bounded_by_the_decoded_size():
    pytest.importorskip("feedparser")
    source = RssSource(_spec())
    compressed = gzip.compress(_RSS_ONE)
    source.max_body_bytes = len(_RSS_ONE)
    ok = await source.fetch(_Client(_Response(content=compressed,
                            headers={"Content-Encoding": "gzip"})), timeout=2)
    assert ok.headlines[0]["title"] == "Within the cap"

    source.max_body_bytes -= 1
    with pytest.raises(BodyTooLargeError):
        await source.fetch(_Client(_Response(content=compressed,
                           headers={"Content-Encoding": "gzip"})), timeout=2)


@pytest.mark.asyncio
async def test_collector_poll_records_an_over_cap_body_as_a_failure():
    source = RssSource(_spec())
    endless = _Response(chunks=itertools.repeat(b"x" * 1024))
    collector = Collector(
        CollectorConfig(inter_source_delay_secs=(0.0, 0.0),
                        request_timeout_secs=5.0, max_body_bytes=2048),
        [source], http_client=_Client(endless))
    assert source.max_body_bytes == 2048  # the collector hands its cap down
    result = await collector.tick()
    assert result is not None and result.ok is False
    assert "BodyTooLargeError" in (result.error or "")
    assert endless.bytes_read <= 2048 + 1024


def test_collector_config_max_body_bytes_falls_back_on_bad_values():
    for bad in (0, -5, "lots", None, True):
        assert CollectorConfig(max_body_bytes=bad).max_body_bytes == \
            DEFAULT_MAX_BODY_BYTES
    assert CollectorConfig(max_body_bytes=12345).max_body_bytes == 12345
    cfg = cfgmod.collector_config({"collector": {"max_body_bytes": 2048}})
    assert cfg.max_body_bytes == 2048
    assert cfgmod.collector_config({}).max_body_bytes == DEFAULT_MAX_BODY_BYTES
