# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""forecast_mcp — price forecast MCP server (Vault example).

Two backends (naive, prophet) live behind a single tool. The Analyst
sees `model: "<backend>@<rev>"` in every response so it can frame the
narration honestly ("our short-horizon model thinks…").
"""

from .server import build_server

__all__ = ["build_server"]
__version__ = "0.1.0"
