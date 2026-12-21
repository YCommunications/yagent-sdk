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

"""Create or update a Python handler's virtual environment.

    python3.11 setup_handler.py HANDLER_DIR [--rebuild]

Run it with the Python the handler should use (3.11 or later). It reads the
handler's handler.json, then:

1. creates the environment, or recreates it when it doesn't run or was made
   with another Python version;
2. installs the handler's requirements, so an existing environment gets the
   packages a new version needs;
3. checks that the handler's MCP server module can be imported.

Exit code 0 means the handler can run. When the packages can't be updated (no
network, say) but the existing environment still works, it is kept, with a
warning. The Vault installers run this on every platform.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

MIN_PYTHON = (3, 11)


def say(message: str) -> None:
    print(f"  {message}", flush=True)


def venv_python(venv: Path) -> Path:
    return venv / ("Scripts/python.exe" if os.name == "nt" else "bin/python3")


def python_version(python: Path) -> str:
    """'3.13' for an interpreter that runs, '' otherwise."""
    try:
        proc = subprocess.run([str(python), "-c", "import sys; print('%d.%d' % sys.version_info[:2])"],
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    except OSError:
        return ""
    return proc.stdout.strip() if proc.returncode == 0 else ""


def import_probe(requirements: dict) -> str:
    """The module that proves the handler can start.

    A bare `import mcp` also passes with releases before 1.2, which lack the
    mcp.server.fastmcp the servers use.
    """
    probe = requirements.get("import_probe") or ""
    return probe if probe and probe != "mcp" else "mcp.server.fastmcp"


def can_import(python: Path, module: str) -> bool:
    try:
        return subprocess.run([str(python), "-c", f"import {module}"],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0
    except OSError:
        return False


def setup(handler: Path, rebuild: bool = False) -> bool:
    """Returns whether the handler's environment can run it."""
    handler = handler.resolve()
    try:
        manifest = json.loads((handler / "handler.json").read_text(encoding="utf-8"))
        needs = manifest.get("requirements") or {}
    except (OSError, ValueError, AttributeError) as exc:
        say(f"cannot read {handler / 'handler.json'}: {exc}")
        return False

    venv = (handler / (needs.get("venv") or ".venv")).resolve()
    if handler not in venv.parents:
        say(f"requirements.venv must name a folder inside {handler}")
        return False
    python = venv_python(venv)
    probe = import_probe(needs)
    wanted = "%d.%d" % sys.version_info[:2]

    found = python_version(python) if python.exists() else ""
    if rebuild or found != wanted:
        if venv.is_dir() and any(venv.iterdir()):
            if not (venv / "pyvenv.cfg").is_file():
                say(f"{venv} is not a virtual environment; leaving it alone")
                return False
            say(f"recreating the virtual environment (Python {found or 'unknown'} -> {wanted}); "
                "install any optional packages again")
        else:
            say(f"creating the virtual environment (Python {wanted})")
        if subprocess.run([sys.executable, "-m", "venv", "--clear", str(venv)]).returncode != 0:
            say("could not create the virtual environment")
            return False

    requirements = handler / (needs.get("requirements_file") or "requirements.txt")
    updated = True
    if requirements.is_file():
        say(f"installing {requirements.name} (slow the first time; needs network access)")
        updated = subprocess.run([str(python), "-m", "pip", "install", "--disable-pip-version-check",
                                  "--quiet", "--prefer-binary", "-r", str(requirements)]).returncode == 0

    if not can_import(python, probe):
        say(f"the virtual environment cannot import {probe}")
        return False
    if not updated:
        say(f"warning: could not update the packages; keeping the installed ones. "
            f"Some features may need {requirements.name}")
    return True


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="Create or update a Python handler's virtual environment.")
    parser.add_argument("handler", type=Path, help="the directory that holds handler.json")
    parser.add_argument("--rebuild", action="store_true", help="recreate the environment even if it works")
    args = parser.parse_args(argv)
    if sys.version_info < MIN_PYTHON:
        say("handlers need Python %d.%d or later; this is %d.%d" % (*MIN_PYTHON, *sys.version_info[:2]))
        return 1
    return 0 if setup(args.handler, args.rebuild) else 1


if __name__ == "__main__":
    sys.exit(main())
