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

"""Launcher for watch_eval_mcp.

The receptacle spawns this script directly. Adds the handler dir plus
sibling market_mcp / news_mcp dirs to sys.path so watch_eval_mcp can
reuse their data plumbing without an install step. Same pattern as
correlate_mcp.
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

for p in (_HERE, _HANDLERS / "market_mcp", _HANDLERS / "news_mcp"):
    sp = str(p)
    if sp not in sys.path:
        sys.path.insert(0, sp)

from watch_eval_mcp.server import main  # noqa: E402


if __name__ == "__main__":
    main()
