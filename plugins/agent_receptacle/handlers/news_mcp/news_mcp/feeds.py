# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""RSS fetcher with TTL cache.

Designed to be importable by D4 (correlate_mcp) — see RSSFetcher class.
The server.py module wraps this with the FastMCP tool surface and
symbol-keyword filtering; the fetcher itself just returns parsed items.
"""

from __future__ import annotations

import asyncio
import datetime as dt
import io
import logging
import os
import time
import zlib
from dataclasses import dataclass
from email.utils import parsedate_to_datetime
from urllib.parse import urlparse

import feedparser
import httpx

from .dispatch import _is_private_host

log = logging.getLogger("news_mcp.feeds")

# Audit H23: cap feed-body size at 10 MiB. feedparser uses Python's xml.sax
# under the hood; an oversized response would let a malicious or
# misconfigured upstream drive memory pressure (and amplify any
# billion-laughs-style attack on the parser). Real RSS feeds are tens of
# kilobytes — 10 MiB is generous headroom.
_MAX_FEED_BYTES = 10 * 1024 * 1024

@dataclass(frozen=True)
class FeedItem:
    ts: dt.datetime          # tz-aware UTC; falls back to fetch time if absent
    title: str
    summary: str
    link: str
    source: str              # netloc of the feed URL (e.g. "coindesk.com")


class _Cache:
    def __init__(self, ttl_seconds: float) -> None:
        self._ttl = ttl_seconds
        self._entries: dict[str, tuple[float, list[FeedItem]]] = {}
        self._locks: dict[str, asyncio.Lock] = {}
        self._mu = asyncio.Lock()

    async def lock(self, url: str) -> asyncio.Lock:
        async with self._mu:
            lk = self._locks.get(url)
            if lk is None:
                lk = asyncio.Lock()
                self._locks[url] = lk
            return lk

    def get(self, url: str) -> list[FeedItem] | None:
        hit = self._entries.get(url)
        if hit is None:
            return None
        ts, items = hit
        if time.monotonic() - ts >= self._ttl:
            return None
        return items

    def put(self, url: str, items: list[FeedItem]) -> None:
        now = time.monotonic()
        # Drop what has expired, and idle locks: the URLs embed caller-chosen
        # symbols, so both maps would grow for as long as the handler runs.
        for key in [k for k, (ts, _) in self._entries.items() if now - ts >= self._ttl]:
            del self._entries[key]
        for key in [k for k, lk in self._locks.items()
                    if k not in self._entries and k != url and not lk.locked()]:
            del self._locks[key]
        self._entries[url] = (now, items)


def _domain(url: str) -> str:
    try:
        host = urlparse(url).netloc.lower()
        return host[4:] if host.startswith("www.") else host
    except Exception:
        return url


def _parse_ts(entry) -> dt.datetime:
    """Try the well-known RFC-822/published_parsed fields; fall back to now."""
    for fld in ("published", "updated", "created"):
        raw = entry.get(fld)
        if raw:
            try:
                t = parsedate_to_datetime(raw)
                if t.tzinfo is None:
                    t = t.replace(tzinfo=dt.timezone.utc)
                return t.astimezone(dt.timezone.utc)
            except Exception:
                pass
    for fld in ("published_parsed", "updated_parsed"):
        raw = entry.get(fld)
        if raw:
            try:
                return dt.datetime(*raw[:6], tzinfo=dt.timezone.utc)
            except Exception:
                pass
    return dt.datetime.now(dt.timezone.utc)


async def _refuse_private_redirect(response: httpx.Response) -> None:
    """The SSRF guard again, for each redirect: the extra feeds were checked
    once at startup, but a public feed may redirect to a metadata address or
    an intranet host."""
    if not response.has_redirect_location:
        return
    # Resolved as httpx resolves it (the hook runs before it builds the next
    # request).
    target = response.url.join(response.headers["Location"])
    if target.scheme not in ("http", "https") or await asyncio.to_thread(
            _is_private_host, target.host):
        raise RuntimeError(f"redirect to {target.scheme}://{target.host} refused (SSRF guard)")


class RSSFetcher:
    """Async RSS fetcher with per-URL TTL cache. Reused by D4."""

    def __init__(
        self,
        ttl_seconds: float | None = None,
        http_timeout: float | None = None,
    ) -> None:
        self._ttl = ttl_seconds if ttl_seconds is not None else float(
            os.environ.get("NEWS_MCP_CACHE_TTL_SEC", "300")
        )
        self._timeout = http_timeout if http_timeout is not None else float(
            os.environ.get("NEWS_MCP_HTTP_TIMEOUT_SEC", "10")
        )
        self._cache = _Cache(self._ttl)
        self._client = httpx.AsyncClient(
            timeout=httpx.Timeout(self._timeout),
            event_hooks={"response": [_refuse_private_redirect]},
            headers={
                "accept":     "application/rss+xml, application/xml;q=0.9, text/xml;q=0.8, */*;q=0.5",
                "accept-encoding": "gzip, identity",
                "user-agent": "y-vault-news_mcp/0.1",
            },
        )

    async def aclose(self) -> None:
        await self._client.aclose()

    async def _fetch_body(self, url: str) -> bytes:
        request = self._client.build_request("GET", url)
        for _ in range(self._client.max_redirects + 1):
            # The response hook checks each redirect. Follow its prepared
            # request after closing the current body, without buffering it.
            response = await self._client.send(request, stream=True, follow_redirects=False)
            try:
                if response.next_request is not None:
                    request = response.next_request
                    continue
                if not response.is_success:
                    raise RuntimeError(f"fetch '{url}': HTTP {response.status_code}")
                return await self._read_capped(response)
            finally:
                await response.aclose()
        raise RuntimeError(f"fetch '{url}': too many redirects")

    @staticmethod
    async def _read_capped(response: httpx.Response) -> bytes:
        cap = _MAX_FEED_BYTES
        too_large = RuntimeError(f"RSS body exceeded {cap} bytes")
        declared = response.headers.get("content-length", "")
        if declared.isdigit() and int(declared) > cap:
            raise too_large
        encoding = response.headers.get("content-encoding", "identity").strip().lower()
        if encoding not in ("", "identity", "gzip"):
            raise RuntimeError("unsupported RSS response encoding")
        decoder = zlib.decompressobj(16 + zlib.MAX_WBITS) if encoding == "gzip" else None
        body = bytearray()
        wire_bytes = 0
        async for chunk in response.aiter_raw():
            wire_bytes += len(chunk)
            if wire_bytes > cap:
                raise too_large
            if decoder is None:
                body.extend(chunk)
                continue
            while chunk:
                if decoder.eof:
                    decoder = zlib.decompressobj(16 + zlib.MAX_WBITS)
                body.extend(decoder.decompress(chunk, cap - len(body) + 1))
                if len(body) > cap:
                    raise too_large
                chunk = decoder.unused_data
        if decoder is not None and not decoder.eof:
            raise RuntimeError("incomplete gzip RSS response")
        return bytes(body)

    async def fetch(self, url: str) -> list[FeedItem]:
        cached = self._cache.get(url)
        if cached is not None:
            return cached

        lock = await self._cache.lock(url)
        async with lock:
            cached = self._cache.get(url)
            if cached is not None:
                return cached
            try:
                body = await self._fetch_body(url)
            except httpx.HTTPError as e:
                raise RuntimeError(f"fetch '{url}': {e}") from e
            # A stream, never bytes: feedparser first tries to open() a bytes
            # argument as a local path ("/dev/zero" as a feed body).
            parsed = feedparser.parse(io.BytesIO(body))
            if parsed.bozo and not parsed.entries:
                raise RuntimeError(
                    f"fetch '{url}': not a valid feed ({parsed.bozo_exception})"
                )
            host = _domain(url)
            items: list[FeedItem] = []
            for entry in parsed.entries:
                items.append(FeedItem(
                    ts=_parse_ts(entry),
                    title=(entry.get("title") or "").strip(),
                    summary=(entry.get("summary") or entry.get("description") or "").strip(),
                    link=(entry.get("link") or "").strip(),
                    source=host,
                ))
            self._cache.put(url, items)
            return items

    async def fetch_many(self, urls: list[str]) -> dict[str, list[FeedItem] | Exception]:

        async def one(u: str) -> tuple[str, list[FeedItem] | Exception]:
            try:
                return u, await self.fetch(u)
            except Exception as e:
                log.warning("feed %s failed: %s", u, e)
                return u, e
        results = await asyncio.gather(*[one(u) for u in urls])
        return {u: v for u, v in results}
