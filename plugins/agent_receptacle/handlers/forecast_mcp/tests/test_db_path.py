# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""Where the forecast log goes by default.

`storage.py` is loaded by path, as in test_score_window.py, so these run
without `mcp` installed.

    cd handlers/forecast_mcp && python -m pytest tests/test_db_path.py
"""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

import pytest

_STORAGE = Path(__file__).resolve().parent.parent / "forecast_mcp" / "storage.py"
_spec = importlib.util.spec_from_file_location("fc_storage_paths", _STORAGE)
assert _spec is not None and _spec.loader is not None
storage = importlib.util.module_from_spec(_spec)
sys.modules["fc_storage_paths"] = storage
_spec.loader.exec_module(storage)


@pytest.fixture(autouse=True)
def _no_override(monkeypatch, tmp_path):
    for name in ("FORECAST_MCP_DB_PATH", "XDG_DATA_HOME", "ProgramData", "LOCALAPPDATA"):
        monkeypatch.delenv(name, raising=False)
    monkeypatch.setattr(storage.Path, "home", lambda: tmp_path / "home")


def test_windows_uses_the_installed_vaults_folder(monkeypatch, tmp_path):
    monkeypatch.setattr(storage.sys, "platform", "win32")
    monkeypatch.setenv("ProgramData", str(tmp_path / "pd"))
    monkeypatch.setenv("LOCALAPPDATA", str(tmp_path / "lad"))
    data = tmp_path / "pd" / "Y-agent" / "y-agent-receptacle"
    data.mkdir(parents=True)
    assert storage.default_db_path() == data / "forecast_log.db"


def test_windows_without_an_installed_vault(monkeypatch, tmp_path):
    monkeypatch.setattr(storage.sys, "platform", "win32")
    monkeypatch.setenv("ProgramData", str(tmp_path / "pd"))
    monkeypatch.setenv("LOCALAPPDATA", str(tmp_path / "lad"))
    sub = Path("Y-agent") / "y-agent-receptacle" / "forecast_log.db"
    assert storage.default_db_path() == tmp_path / "lad" / sub
    monkeypatch.delenv("LOCALAPPDATA")
    assert storage.default_db_path() == tmp_path / "home" / "AppData" / "Local" / sub


def test_posix_defaults(monkeypatch, tmp_path):
    monkeypatch.setattr(storage.sys, "platform", "linux")
    assert storage.default_db_path() == tmp_path / "home/.local/share/y-agent-receptacle/forecast_log.db"
    monkeypatch.setenv("XDG_DATA_HOME", str(tmp_path / "xdg"))
    assert storage.default_db_path() == tmp_path / "xdg/y-agent-receptacle/forecast_log.db"
    monkeypatch.setattr(storage.sys, "platform", "darwin")
    assert storage.default_db_path() == (
        tmp_path / "home/Library/Application Support/com.ycomm.y-agent-receptacle/forecast_log.db")


@pytest.mark.parametrize("platform", ["win32", "linux", "darwin"])
def test_the_override_wins_and_no_default_is_relative(monkeypatch, tmp_path, platform):
    monkeypatch.setattr(storage.sys, "platform", platform)
    assert storage.default_db_path().is_absolute()
    monkeypatch.setenv("FORECAST_MCP_DB_PATH", str(tmp_path / "mine.db"))
    assert storage.default_db_path() == tmp_path / "mine.db"
