# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

import gzip

import httpx
import pytest

from news_mcp import feeds


class Body(httpx.AsyncByteStream):
    def __init__(self, data):
        self.data = data
        self.read = False
        self.closed = False

    async def __aiter__(self):
        self.read = True
        yield self.data

    async def aclose(self):
        self.closed = True


@pytest.mark.asyncio
async def test_rss_redirect_closes_the_intermediate_body():
    intermediate = Body(b"redirect response")
    feed = b"<rss version='2.0'><channel><title>Fixture</title></channel></rss>"

    def respond(request):
        if request.url.path == "/old":
            return httpx.Response(302, headers={"Location": "/feed"}, stream=intermediate)
        assert request.url.path == "/feed"
        return httpx.Response(200, stream=Body(feed))

    fetcher = feeds.RSSFetcher()
    await fetcher.aclose()
    async with httpx.AsyncClient(transport=httpx.MockTransport(respond)) as client:
        fetcher._client = client
        assert await fetcher._fetch_body("https://feeds.example.test/old") == feed
    assert intermediate.closed
    assert not intermediate.read


@pytest.mark.asyncio
async def test_rss_gzip_obeys_the_decoded_limit(monkeypatch):
    feed = b"<rss version='2.0'><channel><title>Fixture</title>" + b" " * 128 + b"</channel></rss>"
    encoded = gzip.compress(feed)
    monkeypatch.setattr(feeds, "_MAX_FEED_BYTES", len(feed))
    headers = {"Content-Encoding": "gzip"}

    response = httpx.Response(200, headers=headers, stream=Body(encoded),
                              request=httpx.Request("GET", "https://feeds.example.test/feed"))
    assert await feeds.RSSFetcher._read_capped(response) == feed

    monkeypatch.setattr(feeds, "_MAX_FEED_BYTES", len(feed) - 1)
    response = httpx.Response(200, headers=headers, stream=Body(encoded),
                              request=httpx.Request("GET", "https://feeds.example.test/feed"))
    with pytest.raises(RuntimeError, match="RSS body exceeded"):
        try:
            await feeds.RSSFetcher._read_capped(response)
        finally:
            await response.aclose()
