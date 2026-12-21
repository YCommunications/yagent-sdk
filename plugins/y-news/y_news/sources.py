# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""News-source adapters and normalization for Y-News.

The collector deliberately knows nothing about feed formats.  Every adapter
implements :class:`CollectableNewsSource`: it fetches one upstream and returns
a :class:`FetchBatch` of normalized headline dictionaries.  The collector owns
cadence, timeout, backoff, exact-id dedupe, and publishing the latest snapshot.

RSS/Atom is the default and requires only a URL.  The JSON and GDELT adapters
cover HTTP APIs without putting credentials in config, while ``mcp`` lets a
remote ``*_headlines``-shaped MCP tool act as another source.
"""

from __future__ import annotations

import asyncio
import calendar
import hashlib
import html
import io
import json
import logging
import math
import os
import re
import threading
import zlib
from dataclasses import dataclass, field
from datetime import datetime, timezone
from email.utils import parsedate_to_datetime
from typing import Any, Optional, Protocol, runtime_checkable
from urllib.parse import urlparse

log = logging.getLogger("y_news.sources")

# The most bytes one response body may hold (collector.max_body_bytes): a body
# is streamed and the fetch abandoned once it passes this, so a misbehaving or
# hostile feed (or a redirect target) cannot exhaust memory within the timeout.
DEFAULT_MAX_BODY_BYTES = 10 * 1024 * 1024

Headline = dict[str, Any]

_TAG_RE = re.compile(r"<[^>]+>")
_SPACE_RE = re.compile(r"\s+")


class SourceConfigurationError(ValueError):
    """A source block is invalid or cannot be used safely."""


# Provenance classes consumed by independent-corroboration accounting.
# Unknown values fall back to independent_domestic rather than rejecting the
# whole catalog — a typo in one drop-in must not blank the feed list.
_ORIGIN_CLASSES = frozenset({
    "wire", "official", "state_media",
    "independent_domestic", "independent_foreign", "aggregator",
})


@dataclass(frozen=True)
class SourceSpec:
    """Common, validated fields from one ``sources[]`` config block."""

    name: str
    kind: str
    url: str
    language: str = "en"
    region: Optional[str] = None
    weight: float = 1.0
    enabled: bool = True
    min_interval_secs: Optional[float] = None
    # publisher collapse + origin class. Defaults keep the core
    # behaviour (each feed is its own group) until the catalog tags siblings.
    group: str = ""
    origin: str = "independent_domestic"
    options: dict[str, Any] = field(default_factory=dict)

    @classmethod
    def from_block(cls, block: dict[str, Any]) -> "SourceSpec":
        if not isinstance(block, dict):
            raise SourceConfigurationError("source entry must be an object")
        name = str(block.get("name") or "").strip()
        kind = str(block.get("kind") or "rss").strip().lower()
        url = str(block.get("url") or "").strip()
        if not name:
            raise SourceConfigurationError("source is missing a non-empty name")
        if kind not in {"rss", "atom", "json", "gdelt", "mcp"}:
            raise SourceConfigurationError(
                f"source {name!r} has unsupported kind {kind!r}")
        if not url:
            raise SourceConfigurationError(f"source {name!r} is missing url")
        parsed = urlparse(url)
        if parsed.scheme not in {"http", "https"} or not parsed.netloc:
            raise SourceConfigurationError(
                f"source {name!r} url must be absolute http(s)")
        if parsed.username or parsed.password:
            raise SourceConfigurationError(
                f"source {name!r} url must not contain credentials")

        language = str(block.get("language") or "en").strip().lower()
        region_value = block.get("region")
        region = str(region_value).strip().upper() if region_value else None
        try:
            weight = float(block.get("weight", 1.0))
        except (TypeError, ValueError) as exc:
            raise SourceConfigurationError(
                f"source {name!r} weight must be numeric") from exc
        if weight < 0:
            raise SourceConfigurationError(
                f"source {name!r} weight must be non-negative")

        interval = block.get("min_interval_secs",
                             block.get("refresh_secs"))
        if interval is not None:
            try:
                interval = float(interval)
            except (TypeError, ValueError) as exc:
                raise SourceConfigurationError(
                    f"source {name!r} min_interval_secs must be numeric") from exc
            if interval < 0:
                raise SourceConfigurationError(
                    f"source {name!r} min_interval_secs must be non-negative")

        group = str(block.get("group") or name).strip() or name
        origin = str(block.get("origin") or "independent_domestic").strip().lower()
        if origin not in _ORIGIN_CLASSES:
            origin = "independent_domestic"

        common = {
            "name", "kind", "url", "language", "region", "weight",
            "enabled", "min_interval_secs", "refresh_secs",
            "group", "origin",
        }
        return cls(
            name=name,
            kind=kind,
            url=url,
            language=language,
            region=region,
            weight=weight,
            enabled=bool(block.get("enabled", True)),
            min_interval_secs=interval,
            group=group,
            origin=origin,
            options={k: v for k, v in block.items() if k not in common},
        )


def source_group_of(source_name: str,
                    catalog: Optional[dict[str, "SourceSpec"]] = None) -> str:
    """Publisher group for a feed name; identity when the catalog is silent."""
    if catalog:
        spec = catalog.get(source_name)
        if spec is not None and spec.group:
            return spec.group
    return source_name or ""


def count_source_groups(sources: Any,
                        catalog: Optional[dict[str, "SourceSpec"]] = None
                        ) -> int:
    """Distinct publisher groups among feed names."""
    names: list[str] = []
    if isinstance(sources, str):
        try:
            sources = json.loads(sources)
        except (json.JSONDecodeError, ValueError):
            sources = [sources]
    for item in sources or ():
        name = str(item or "").strip()
        if name:
            names.append(name)
    if not names:
        return 0
    return len({source_group_of(n, catalog) for n in names})


@dataclass
class FetchBatch:
    """One successful upstream response after adapter normalization."""

    headlines: list[Headline] = field(default_factory=list)
    not_modified: bool = False
    raw_count: int = 0


@runtime_checkable
class NewsSource(Protocol):
    """The stable pull-query seam exposed by :class:`NewsMcpService`."""

    name: str

    def headlines(self, *, topic: Optional[str] = None,
                  region: Optional[str] = None, language: str = "en",
                  limit: int = 20) -> list[Headline]:
        ...


@runtime_checkable
class CollectableNewsSource(NewsSource, Protocol):
    """A configured source the collector can poll."""

    spec: SourceSpec

    async def fetch(self, http_client: Any, *, timeout: float) -> FetchBatch:
        ...

    def set_headlines(self, headlines: list[Headline]) -> None:
        ...


def stable_headline_id(source: str, guid_or_url: str) -> str:
    """Return the plan-defined exact id: SHA-1 of source + stable item key."""

    raw = f"{source}\0{guid_or_url}".encode("utf-8", errors="replace")
    return hashlib.sha1(raw, usedforsecurity=False).hexdigest()


def _clean_text(value: Any, *, limit: int = 8000) -> Optional[str]:
    if value is None:
        return None
    text = html.unescape(_TAG_RE.sub(" ", str(value)))
    text = _SPACE_RE.sub(" ", text).strip()
    return text[:limit] if text else None


def _parse_timestamp(value: Any) -> Optional[int]:
    """Parse common feed/API timestamps to Unix seconds."""

    if value is None or value == "":
        return None
    if hasattr(value, "tm_year"):
        try:
            return int(calendar.timegm(value))
        except (TypeError, ValueError, OverflowError):
            return None
    if isinstance(value, (int, float)):
        number = float(value)
        if not math.isfinite(number):  # json accepts NaN and Infinity
            return None
        if number > 10_000_000_000:  # milliseconds from JSON APIs
            number /= 1000.0
        return int(number)
    raw = str(value).strip()
    if not raw:
        return None
    if raw.isdigit():
        return _parse_timestamp(int(raw))
    try:
        dt = datetime.fromisoformat(raw.replace("Z", "+00:00"))
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return int(dt.timestamp())
    except ValueError:
        pass
    # GDELT's compact UTC date.
    for fmt in ("%Y%m%dT%H%M%SZ", "%Y%m%d%H%M%S"):
        try:
            return int(datetime.strptime(raw, fmt).replace(
                tzinfo=timezone.utc).timestamp())
        except ValueError:
            pass
    try:
        dt = parsedate_to_datetime(raw)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return int(dt.timestamp())
    except (TypeError, ValueError, OverflowError):
        return None


# A clock time in a feed date: "14:05" (RFC 822 / ISO 8601) or GDELT's compact
# "T140500" / 14-digit form. A dated string without one is a calendar date.
_TIME_OF_DAY_RE = re.compile(r"\d{1,2}:\d{2}|T\d{4}|^\d{14}$")


def _date_only(value: Any) -> bool:
    """True when a feed/API date gives a calendar day but no time of day
    ("2026-11-18", "18 Nov 2026"). Parsed structs and numbers carry a time."""
    if not isinstance(value, str):
        return False
    raw = value.strip()
    return bool(raw) and not raw.isdigit() and not _TIME_OF_DAY_RE.search(raw)


def format_news_time(ts: Any, date_only: Any = False, *,
                     tz: Any = None) -> Optional[str]:
    """A news item's date and time as people read it: ``2026-11-18 06:05 PST``
    in the host's time zone (``tz`` overrides it), or just ``2026-11-18`` for
    an item whose feed gave no time of day. None when ``ts`` is unusable.

    A date-only item is stored as midnight UTC of its calendar day, so its
    date is printed in UTC: converting it to a zone west of Greenwich would
    turn it into the previous day."""
    if ts is None or ts == "":
        return None
    try:
        when = datetime.fromtimestamp(int(ts), tz=timezone.utc)
    except (TypeError, ValueError, OverflowError, OSError):
        return None
    if date_only:
        return when.strftime("%Y-%m-%d")
    local = when.astimezone(tz)
    zone = local.strftime("%Z") or local.strftime("UTC%z")
    return f"{local:%Y-%m-%d %H:%M} {zone}"


def _path(value: Any, dotted: Optional[str], default: Any = None) -> Any:
    if dotted in (None, ""):
        return value
    current = value
    for part in str(dotted).split("."):
        if isinstance(current, dict):
            current = current.get(part, default)
        elif isinstance(current, list) and part.isdigit():
            index = int(part)
            current = current[index] if index < len(current) else default
        else:
            return default
        if current is default:
            return default
    return current


def _dedupe_headlines(headlines: list[Headline]) -> list[Headline]:
    seen: set[str] = set()
    out: list[Headline] = []
    for item in headlines:
        item_id = item.get("id")
        if item_id and item_id not in seen:
            seen.add(item_id)
            out.append(item)
    return out


class BaseNewsSource:
    """Thread-safe latest-snapshot cache shared by all concrete adapters."""

    def __init__(self, spec: SourceSpec):
        self.spec = spec
        self.name = spec.name
        self.kind = spec.kind
        self.url = spec.url
        self.language = spec.language
        self.region = spec.region
        self.enabled = spec.enabled
        self.weight = spec.weight
        self._latest: list[Headline] = []
        self._cache_lock = threading.RLock()

    def set_headlines(self, headlines: list[Headline]) -> None:
        with self._cache_lock:
            self._latest = [dict(item) for item in headlines]

    def headlines(self, *, topic: Optional[str] = None,
                  region: Optional[str] = None, language: str = "en",
                  limit: int = 20) -> list[Headline]:
        limit = max(1, min(int(limit), 100))
        # AND-of-terms topic match, mirroring Store.query_headlines: every
        # whitespace-separated term must appear somewhere, in any order.
        topic_terms = topic.casefold().split() if topic else []
        region_folded = region.casefold() if region else None
        language_folded = language.casefold() if language else None
        with self._cache_lock:
            snapshot = [dict(item) for item in self._latest]
        out: list[Headline] = []
        for item in snapshot:
            if region_folded and str(item.get("region") or "").casefold() != \
                    region_folded:
                continue
            if language_folded and str(item.get("language") or "").casefold() != \
                    language_folded:
                continue
            if topic_terms:
                haystack = (f"{item.get('title') or ''} "
                            f"{item.get('summary') or ''}").casefold()
                if not all(term in haystack for term in topic_terms):
                    continue
            out.append(item)
        out.sort(key=lambda h: h.get("published") or 0, reverse=True)
        return out[:limit]


class BodyTooLargeError(RuntimeError):
    """A response body went past the source's ``max_body_bytes``."""


@dataclass
class HttpBody:
    """What a fetch keeps of a response: its status, headers and capped body."""

    status_code: int
    headers: Any
    content: bytes = b""

    def json(self) -> Any:
        return json.loads(self.content)


class HttpNewsSource(BaseNewsSource):
    """HTTP adapter base with conditional-GET state kept per source."""

    # Set by the collector from its config; the default serves direct use.
    max_body_bytes: int = DEFAULT_MAX_BODY_BYTES

    accept = "application/json, */*;q=0.8"

    def __init__(self, spec: SourceSpec):
        super().__init__(spec)
        self.etag: Optional[str] = None
        self.last_modified: Optional[str] = None

    def _headers(self, extra_headers: Optional[dict[str, str]] = None) -> dict[str, str]:
        headers = {"Accept": self.accept}
        configured = self.spec.options.get("headers") or {}
        if isinstance(configured, dict):
            headers.update({str(k): str(v) for k, v in configured.items()})
        if extra_headers:
            headers.update(extra_headers)
        if self.etag:
            headers["If-None-Match"] = self.etag
        if self.last_modified:
            headers["If-Modified-Since"] = self.last_modified
        headers = {key: value for key, value in headers.items()
                   if key.lower() != "accept-encoding"}
        headers["Accept-Encoding"] = "gzip, identity"
        return headers

    async def _get(self, http_client: Any, *, timeout: float,
                   params: Optional[dict[str, Any]] = None,
                   extra_headers: Optional[dict[str, str]] = None,
                   follow_redirects: bool = True) -> HttpBody:
        if http_client is None:
            raise RuntimeError("HTTP source requires an open collector client")
        request = http_client.build_request("GET", self.url, headers=self._headers(extra_headers),
                                            params=params or None, timeout=timeout)
        for hop in range(http_client.max_redirects + 1):
            # httpx buffers bodies when it follows redirects automatically.
            # Reuse its redirect request without reading the intermediate body
            # or reapplying client authentication to a redirected request.
            response = await http_client.send(request, stream=True, follow_redirects=False,
                                              auth=None if hop else http_client.auth)
            try:
                if follow_redirects and response.next_request is not None:
                    request = response.next_request
                    continue
                status = response.status_code
                headers = response.headers
                if status == 304:
                    self._remember_validators(response)
                    return HttpBody(status, headers)
                if not 200 <= status < 300:
                    # httpx's status exception includes the possibly keyed URL.
                    raise RuntimeError(f"HTTP {status} from {self.name}")
                return HttpBody(status, headers, await self._read_capped(response, headers))
            finally:
                await response.aclose()
        raise RuntimeError(f"too many redirects from {self.name}")

    async def _read_capped(self, response: Any, headers: Any) -> bytes:
        """The body, or BodyTooLargeError once it passes ``max_body_bytes``.

        Enforces the cap on both incoming and decoded bytes. Decode gzip with
        an output limit because httpx decodes a full chunk before yielding it.
        """

        cap = max(1, int(self.max_body_bytes))
        lower = {str(k).lower(): str(v) for k, v in headers.items()}
        declared = lower.get("content-length", "")
        too_large = declared.isdigit() and int(declared) > cap
        encoding = lower.get("content-encoding", "identity").strip().lower()
        if encoding not in ("", "identity", "gzip"):
            raise RuntimeError(f"unsupported response encoding from {self.name}")
        decoder = zlib.decompressobj(16 + zlib.MAX_WBITS) if encoding == "gzip" else None
        body = bytearray()
        wire_bytes = 0
        if not too_large:
            async for chunk in response.aiter_raw():
                wire_bytes += len(chunk)
                if wire_bytes > cap:
                    too_large = True
                    break
                if decoder is None:
                    body.extend(chunk)
                    continue
                while chunk:
                    if decoder.eof:
                        decoder = zlib.decompressobj(16 + zlib.MAX_WBITS)
                    body.extend(decoder.decompress(chunk, cap - len(body) + 1))
                    if len(body) > cap:
                        too_large = True
                        break
                    chunk = decoder.unused_data
                if too_large:
                    break
        if too_large:
            log.warning("source %s: response body is larger than %d bytes "
                        "(collector.max_body_bytes); skipped this poll",
                        self.name, cap)
            raise BodyTooLargeError(
                f"response from {self.name} is larger than {cap} bytes")
        if decoder is not None and not decoder.eof:
            raise RuntimeError(f"incomplete gzip response from {self.name}")
        return bytes(body)

    def _remember_validators(self, response: Any) -> None:
        headers = getattr(response, "headers", {}) or {}
        # httpx.Headers is case-insensitive; plain test dicts are not.
        lower = {str(k).lower(): str(v) for k, v in headers.items()}
        self.etag = lower.get("etag", self.etag)
        self.last_modified = lower.get("last-modified", self.last_modified)


class RssSource(HttpNewsSource):
    """RSS/Atom adapter using feedparser with conditional GET."""

    accept = "application/atom+xml, application/rss+xml, application/xml, text/xml"

    async def fetch(self, http_client: Any, *, timeout: float) -> FetchBatch:
        response = await self._get(http_client, timeout=timeout)
        if int(response.status_code) == 304:
            return FetchBatch(not_modified=True)
        try:
            import feedparser  # type: ignore[import-not-found]
        except ImportError as exc:  # pragma: no cover - packaging error
            raise RuntimeError(
                "RSS sources require feedparser; install requirements.txt") from exc

        # Feed parsing is pure but synchronous; keep it off the shared MCP loop.
        # A stream, never bytes: feedparser first tries to open() a bytes or
        # str argument as a local path, so a feed whose body is "/dev/zero"
        # (or names a readable XML file) would be read from disk.
        parsed = await asyncio.to_thread(feedparser.parse, io.BytesIO(response.content))
        entries = list(getattr(parsed, "entries", []) or [])
        if getattr(parsed, "bozo", False) and not entries:
            error = getattr(parsed, "bozo_exception", "invalid feed")
            raise ValueError(f"invalid RSS/Atom from {self.name}: {error}")

        headlines: list[Headline] = []
        for entry in entries:
            title = _clean_text(entry.get("title"))
            url = str(entry.get("link") or "").strip()
            guid = str(entry.get("id") or entry.get("guid") or url).strip()
            if not title or not url or not guid:
                continue
            raw_date = entry.get("published") or entry.get("updated")
            published = _parse_timestamp(
                entry.get("published_parsed") or entry.get("updated_parsed") or
                raw_date)
            headlines.append({
                "id": stable_headline_id(self.name, guid),
                "title": title,
                "url": url,
                "source": self.name,
                "region": self.region,
                # Feed config is authoritative; The pipeline adds lightweight detection
                # only for sources that are known to mislabel content.
                "language": self.language,
                "published": published,
                "published_date_only": (published is not None
                                        and _date_only(raw_date)),
                "summary": _clean_text(entry.get("summary") or
                                       entry.get("description")),
            })
        batch = FetchBatch(_dedupe_headlines(headlines), raw_count=len(entries))
        self._remember_validators(response)
        return batch


_DEFAULT_FIELDS = {
    "id": "id",
    "title": "title",
    "url": "url",
    "summary": "description",
    "published": "publishedAt",
    "language": "language",
    "region": "region",
}


class JsonSource(HttpNewsSource):
    """Generic NewsAPI-compatible JSON adapter with configurable field paths."""

    async def fetch(self, http_client: Any, *, timeout: float) -> FetchBatch:
        params = dict(self.spec.options.get("params") or {})
        headers = self.spec.options.get("headers")
        if headers is not None and not isinstance(headers, dict):
            raise SourceConfigurationError(
                f"source {self.name!r} headers must be an object")

        key_env = self.spec.options.get("api_key_env")
        extra_headers: dict[str, str] = {}
        if key_env:
            value = os.environ.get(str(key_env))
            if not value:
                raise SourceConfigurationError(
                    f"source {self.name!r} requires environment variable {key_env}")
            key_header = self.spec.options.get("api_key_header")
            if key_header:
                # Do not persist the resolved secret on the source object.
                extra_headers[str(key_header)] = value
            else:
                params[str(self.spec.options.get("api_key_param") or "apiKey")] = value
        # A request carrying a key or configured headers is not redirected:
        # httpx strips only Authorization and Cookie when a redirect leaves the
        # host, so an X-Api-Key-style header would follow it (even to http://).
        response = await self._get(http_client, timeout=timeout, params=params,
                                   extra_headers=extra_headers,
                                   follow_redirects=not (key_env or headers))

        if int(response.status_code) == 304:
            return FetchBatch(not_modified=True)
        data = await asyncio.to_thread(response.json)
        batch = self._batch_from_data(data)
        self._remember_validators(response)
        return batch

    def _batch_from_data(self, data: Any) -> FetchBatch:
        items_path = str(self.spec.options.get("items_path") or "articles")
        items = _path(data, items_path, [])
        if not isinstance(items, list):
            raise ValueError(
                f"source {self.name!r} JSON path {items_path!r} is not a list")
        fields = {**_DEFAULT_FIELDS,
                  **(self.spec.options.get("fields") or
                     self.spec.options.get("mapping") or {})}
        headlines = [item for raw in items
                     if isinstance(raw, dict)
                     if (item := self._normalize_item(raw, fields)) is not None]
        return FetchBatch(_dedupe_headlines(headlines), raw_count=len(items))

    def _normalize_item(self, item: dict[str, Any],
                        fields: dict[str, str]) -> Optional[Headline]:
        title = _clean_text(_path(item, fields["title"]))
        url = str(_path(item, fields["url"], "") or "").strip()
        remote_id = _path(item, fields.get("id"), None)
        stable_key = str(remote_id or url).strip()
        if not title or not url or not stable_key:
            return None
        language = self.language
        if language == "auto":
            language = str(_path(item, fields.get("language"), "") or "und").lower()
        region = self.region
        if region is None:
            raw_region = _path(item, fields.get("region"), None)
            region = str(raw_region).upper() if raw_region else None
        raw_date = _path(item, fields.get("published"))
        published = _parse_timestamp(raw_date)
        return {
            "id": stable_headline_id(self.name, stable_key),
            "title": title,
            "url": url,
            "source": self.name,
            "region": region,
            "language": language,
            "published": published,
            "published_date_only": (published is not None
                                    and _date_only(raw_date)),
            "summary": _clean_text(_path(item, fields.get("summary"))),
        }


class GdeltSource(HttpNewsSource):
    """GDELT 2.0 Doc API adapter (``mode=ArtList``, JSON output)."""

    async def fetch(self, http_client: Any, *, timeout: float) -> FetchBatch:
        params = {
            "query": self.spec.options.get("query", "sourcelang:english"),
            "mode": "ArtList",
            "maxrecords": int(self.spec.options.get("max_records", 75)),
            "format": "json",
            "sort": self.spec.options.get("sort", "DateDesc"),
            # A news collector needs the current window, not GDELT's much
            # heavier default multi-month search. The documented minimum is
            # 15 minutes; one hour tolerates delayed indexing without overload.
            "timespan": self.spec.options.get("timespan", "1h"),
        }
        params.update(self.spec.options.get("params") or {})
        response = await self._get(http_client, timeout=timeout, params=params)
        if int(response.status_code) == 304:
            return FetchBatch(not_modified=True)
        data = await asyncio.to_thread(response.json)
        items = data.get("articles", []) if isinstance(data, dict) else []
        if not isinstance(items, list):
            raise ValueError(f"source {self.name!r} returned invalid GDELT JSON")
        headlines: list[Headline] = []
        for item in items:
            if not isinstance(item, dict):
                continue
            title = _clean_text(item.get("title"))
            url = str(item.get("url") or "").strip()
            if not title or not url:
                continue
            headlines.append({
                "id": stable_headline_id(self.name, url),
                "title": title,
                "url": url,
                "source": self.name,
                "region": self.region or item.get("sourcecountry"),
                "language": self.language,
                "published": _parse_timestamp(item.get("seendate")),
                "published_date_only": False,  # seendate is a full timestamp
                "summary": _clean_text(item.get("summary")),
            })
        batch = FetchBatch(_dedupe_headlines(headlines), raw_count=len(items))
        self._remember_validators(response)
        return batch


class McpSource(BaseNewsSource):
    """Adapter for a remote MCP server's headlines-shaped tool."""

    def __init__(self, spec: SourceSpec, *, call_tool=None):
        super().__init__(spec)
        self._call_tool = call_tool or self._call_remote_tool

    async def fetch(self, http_client: Any, *, timeout: float) -> FetchBatch:
        del http_client, timeout  # the collector enforces the hard outer timeout
        tool = str(self.spec.options.get("tool") or "news_headlines")
        arguments = dict(self.spec.options.get("arguments") or {})
        data = await self._call_tool(tool, arguments)
        items_path = str(self.spec.options.get("items_path") or "headlines")
        items = _path(data, items_path, [])
        if not isinstance(items, list):
            raise ValueError(
                f"source {self.name!r} MCP path {items_path!r} is not a list")
        fields = {**_DEFAULT_FIELDS,
                  "summary": "summary", "published": "published",
                  **(self.spec.options.get("fields") or
                     self.spec.options.get("mapping") or {})}
        normalizer = JsonSource(self.spec)
        headlines = [item for raw in items
                     if isinstance(raw, dict)
                     if (item := normalizer._normalize_item(raw, fields)) is not None]
        return FetchBatch(_dedupe_headlines(headlines), raw_count=len(items))

    async def _call_remote_tool(self, tool: str,
                                arguments: dict[str, Any]) -> Any:
        # Lazy imports keep RSS-only deployments independent of MCP client
        # internals beyond the server dependency they already install.
        from mcp import ClientSession  # type: ignore[import-not-found]
        from mcp.client.streamable_http import streamablehttp_client

        async with streamablehttp_client(self.url) as (read, write, _):
            async with ClientSession(read, write) as session:
                await session.initialize()
                result = await session.call_tool(tool, arguments)
        structured = getattr(result, "structuredContent", None)
        if structured is not None:
            return structured
        for block in getattr(result, "content", []) or []:
            text = getattr(block, "text", None)
            if text:
                try:
                    return json.loads(text)
                except json.JSONDecodeError:
                    continue
        return {}


def build_source(block: dict[str, Any]) -> CollectableNewsSource:
    """Construct one adapter from a validated config block."""

    spec = SourceSpec.from_block(block)
    if spec.kind in {"rss", "atom"}:
        return RssSource(spec)
    if spec.kind == "json":
        return JsonSource(spec)
    if spec.kind == "gdelt":
        return GdeltSource(spec)
    if spec.kind == "mcp":
        return McpSource(spec)
    raise AssertionError(f"unhandled source kind {spec.kind}")


def build_sources(blocks: list[dict[str, Any]]) -> list[CollectableNewsSource]:
    """Construct sources and reject duplicate stable names."""

    sources: list[CollectableNewsSource] = []
    names: set[str] = set()
    for block in blocks:
        source = build_source(block)
        if source.name in names:
            raise SourceConfigurationError(
                f"duplicate source name {source.name!r}")
        names.add(source.name)
        sources.append(source)
    return sources


__all__ = [
    "CollectableNewsSource", "FetchBatch", "GdeltSource", "Headline",
    "JsonSource", "McpSource", "NewsSource", "RssSource", "SourceSpec",
    "SourceConfigurationError", "build_source", "build_sources",
    "count_source_groups", "format_news_time", "source_group_of",
    "stable_headline_id",
]
