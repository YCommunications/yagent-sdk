# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""news_mcp — RSS headline fetcher MCP server (Vault example).

Public surface mirrors market_mcp:
    news_mcp.build_server() -> mcp.server.fastmcp.FastMCP

The fetcher (news_mcp.feeds.RSSFetcher) is also exported so the D4
correlate server can reuse it without spawning a second news_mcp child.
"""

from .server import build_server
from .feeds import RSSFetcher, FeedItem

__all__ = ["build_server", "RSSFetcher", "FeedItem"]
__version__ = "0.1.0"
