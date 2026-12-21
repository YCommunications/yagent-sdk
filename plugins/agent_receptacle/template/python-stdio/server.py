#!/usr/bin/env python3
# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""{{NAME}} — MCP server (stdio transport).

Scaffolded by `yagent-receptacle-handler new --template python-stdio`.
Replace the `echo` tool with whatever your handler should do. Each tool
function decorated with @mcp.tool() becomes a callable MCP tool; its
docstring becomes the tool's description, its type hints become the
input schema.
"""
from __future__ import annotations

from mcp.server.fastmcp import FastMCP


mcp = FastMCP("{{NAME}}")


@mcp.tool()
def echo(text: str) -> str:
    """Return the input text verbatim.

    Replace this with your real tool. Add more @mcp.tool() functions
    to expose multiple tools; remember to mirror their names in
    handler.json's tool_allowlist so the receptacle lets peers reach them.
    """
    return text


def main() -> None:
    mcp.run(transport="stdio")


if __name__ == "__main__":
    main()
