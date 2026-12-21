# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Allow `python -m market_mcp` to launch the stdio MCP server.

Equivalent to running `server.py`. Wired this way so the receptacle's
spawn command can be the short form when the package is on PYTHONPATH.
"""

from .server import build_server


def main() -> None:
    build_server().run()


if __name__ == "__main__":
    main()
