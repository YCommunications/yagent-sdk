# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Minimal async-test support without a pytest-asyncio dependency.

The y_news test suite uses ``@pytest.mark.asyncio`` on coroutine tests. To keep
the test toolchain to just ``pytest``, this conftest runs those coroutines via
``asyncio.run`` itself.
"""

from __future__ import annotations

import asyncio
import inspect
import pytest

def pytest_configure(config):
    config.addinivalue_line("markers", "asyncio: run this coroutine test via asyncio.run")

@pytest.hookimpl(tryfirst=True)
def pytest_pyfunc_call(pyfuncitem):
    test_fn = pyfuncitem.obj
    if not inspect.iscoroutinefunction(test_fn):
        return None
    # Pass only the fixtures the test actually declares.
    kwargs = {name: pyfuncitem.funcargs[name] for name in pyfuncitem._fixtureinfo.argnames}
    asyncio.run(test_fn(**kwargs))
    return True
