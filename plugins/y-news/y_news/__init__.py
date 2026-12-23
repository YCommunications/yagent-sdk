# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Y-News (`y_news`) — persona "Y-NewsWatch".

A self-contained Python service that aggregates international news from
multiple sources, surfaces cached headlines, and will push story alerts, all
exposed as **MCP tools** the `llm_bridge` Analyst drives over Y — the
bridge's multi-MCP mechanism publishes this server's `/ynews` skill the moment
its `initialize` handshake succeeds.

It has RSS/Atom, JSON, GDELT, and MCP source adapters, a continuous sequential
collector, a SQLite archive, a bridge-sampled language pipeline, and subject
alerts.

This is **not** a `yagentd` plugin: it never registers on the plugin socket or
holds a Y session; all user messaging is done by the Analyst.
"""

__version__ = "1.0.11"
