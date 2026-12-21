# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Per-symbol feed selection.

The default registry is intentionally small — quality over quantity, so
the Analyst's narration always cites the same handful of reputable
sources. NEWS_MCP_EXTRA_FEEDS adds more.
"""

from __future__ import annotations

import ipaddress
import logging
import os
import re
import socket
from urllib.parse import quote, urlparse

log = logging.getLogger("news_mcp.dispatch")

CRYPTO_TICKERS: frozenset[str] = frozenset({
    "BTC", "ETH", "SOL", "USDT", "USDC", "BNB", "XRP", "ADA", "DOGE",
    "TRX", "AVAX", "DOT", "MATIC", "LINK", "LTC", "BCH", "ATOM",
})

# Always queried regardless of symbol.
GENERAL_FEEDS: list[str] = [
    "https://seekingalpha.com/market_currents.xml",
]

# Crypto sources — added when the symbol set contains any CRYPTO_TICKERS.
CRYPTO_FEEDS: list[str] = [
    "https://www.coindesk.com/arc/outboundfeeds/rss/?outputType=xml",
    "https://cointelegraph.com/rss",
]

# Audit C9: symbols flow in from the LLM/upstream and are interpolated into
# Yahoo's URL. Without a strict allow-pattern, "AAPL&x=" smuggles query
# parameters and "AAPL/../../../etc" sets the LLM up to poison the cache or
# walk the host. Tickers cap at 16 chars in every real venue we ingest.
_SYMBOL_RE = re.compile(r"^[A-Za-z0-9.\-^=]{1,16}$")


def _valid_symbol(s: str) -> bool:
    return bool(_SYMBOL_RE.fullmatch(s))


def equity_feed(symbol: str) -> str:
    """Yahoo's per-ticker RSS endpoint. Symbol is URL-quoted defensively
    even though _valid_symbol() rules out anything that would need
    quoting — belt-and-suspenders so future symbol allowlist relaxation
    can't silently re-open the injection."""
    return (
        "https://finance.yahoo.com/rss/headline?"
        f"s={quote(symbol.upper(), safe='')}"
    )


def _is_private_host(host: str) -> bool:
    """Resolve `host` and return True if any A/AAAA record is a private,
    loopback, link-local, or multicast address. Used by the
    NEWS_MCP_EXTRA_FEEDS validator below — refuses to register an extra
    feed that points at internal infrastructure (cloud metadata, intranet
    services, etc.). Failing resolution returns True (refuse the URL)."""
    try:
        infos = socket.getaddrinfo(host, None)
    except Exception:
        return True
    for info in infos:
        sockaddr = info[4]
        if not sockaddr:
            continue
        try:
            ip = ipaddress.ip_address(sockaddr[0])
        except ValueError:
            return True
        if (ip.is_private or ip.is_loopback or ip.is_link_local
                or ip.is_multicast or ip.is_reserved or ip.is_unspecified):
            return True
    return False


def _safe_extra_feed(url: str) -> bool:
    """Audit C9: an operator-supplied NEWS_MCP_EXTRA_FEEDS entry must be
    http/https and must not resolve to a private/loopback address.
    Refuses anything else and logs a warning so the misconfiguration is
    visible during startup. We re-check on each redirect at fetch time
    (feeds.py) — this is the first-line filter."""
    try:
        p = urlparse(url)
    except Exception:
        return False
    if p.scheme not in ("http", "https"):
        log.warning("rejecting NEWS_MCP_EXTRA_FEEDS entry %r: bad scheme", url)
        return False
    host = (p.hostname or "").strip()
    if not host:
        log.warning("rejecting NEWS_MCP_EXTRA_FEEDS entry %r: no host", url)
        return False
    if _is_private_host(host):
        log.warning(
            "rejecting NEWS_MCP_EXTRA_FEEDS entry %r: resolves to "
            "private/loopback IP (SSRF guard)", url,
        )
        return False
    return True


def feeds_for(symbols: list[str]) -> list[str]:
    """Return the deduped set of RSS URLs to query for the symbol set."""
    feeds: list[str] = list(GENERAL_FEEDS)
    has_crypto = any(
        _valid_symbol(s) and s.upper() in CRYPTO_TICKERS for s in symbols
    )
    if has_crypto:
        feeds.extend(CRYPTO_FEEDS)
    for s in symbols:
        # Audit C9: silently drop symbols that fail the allow-pattern.
        # Logging the rejected value would echo attacker input into the
        # operator's log; the caller's request just returns fewer feeds.
        if not _valid_symbol(s):
            log.warning("dropping invalid symbol (regex mismatch)")
            continue
        if s.upper() not in CRYPTO_TICKERS:
            feeds.append(equity_feed(s))
    extra = os.environ.get("NEWS_MCP_EXTRA_FEEDS", "").strip()
    if extra:
        for u in (u.strip() for u in extra.split(",")):
            if u and _safe_extra_feed(u):
                feeds.append(u)
    # Dedupe while preserving order.
    seen: set[str] = set()
    out: list[str] = []
    for f in feeds:
        if f not in seen:
            seen.add(f)
            out.append(f)
    return out
