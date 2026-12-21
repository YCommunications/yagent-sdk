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

"""Launcher for forecast_mcp.

Adds both the handler dir AND the sibling market_mcp dir to sys.path so
forecast_mcp.data can import market_mcp's source layer without a
separate install.
"""

from __future__ import annotations

# Upstream noise suppression. pydantic-settings warns
# (IncompleteFieldDefinitionWarning) that FastMCP's `Settings.lifespan`
# field has an unresolved forward reference, so settings sources may not
# resolve it. None of the Vault handlers pass `lifespan` — they construct
# FastMCP(name=..., instructions=...) only — so the field is never
# populated from a settings source and the warning is inert here. It is
# emitted at import time, once per child process, and lands in the
# receptacle's stderr log on every start. Matched on message text only:
# the `module=` form matches where a warning is *attributed* (stacklevel),
# not where it is raised, which is unreliable here. Other pydantic
# warnings still surface. Drop this block once the MCP SDK calls
# model_rebuild() on Settings.
import warnings

warnings.filterwarnings(
    "ignore",
    message=r".*has an incomplete definition.*",
)

import sys
from pathlib import Path

_HERE = Path(__file__).resolve().parent
_HANDLERS = _HERE.parent
_MARKET = _HANDLERS / "market_mcp"
# Optional sibling handlers used by `forecast_mcp.news_features`. Adding
# them to sys.path is harmless when the env gate (FORECAST_NEWS_FEATURES)
# is off; news_features.py guards every import in a try block.
_CORRELATE = _HANDLERS / "correlate_mcp"
_NEWS = _HANDLERS / "news_mcp"

for p in (_HERE, _MARKET, _CORRELATE, _NEWS):
    sp = str(p)
    if sp not in sys.path:
        sys.path.insert(0, sp)

from forecast_mcp.server import main  # noqa: E402


if __name__ == "__main__":
    main()
