# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""market_mcp — OHLCV snapshot MCP server (Vault example).

See ../README.md for the wire shape. Public surface:

    market_mcp.build_server() -> mcp.server.fastmcp.FastMCP

The Analyst plugin reaches us through the receptacle's mcp.call handler;
this module only knows how to answer one tool ("snapshot") and never
talks to Y directly.
"""

from .server import build_server  # re-export for "python -m market_mcp"

__all__ = ["build_server"]
__version__ = "0.1.0"
