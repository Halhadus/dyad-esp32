# SPDX-License-Identifier: GPL-3.0-or-later
import os
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORKSPACE = Path(os.environ.get("DYAD_WORKSPACE", ROOT / "workspace")).expanduser().resolve()
if WORKSPACE.is_relative_to(ROOT) and not WORKSPACE.is_relative_to(ROOT / "workspace"):
    raise ValueError(
        "A workspace inside the checkout must be under workspace/; select an external directory otherwise"
    )
BUILD = WORKSPACE / "build"

_WORKSPACE_DIRS = (
    "backups",
    "build",
    "deps",
    "env",
    "keys",
    "packages",
    "reports",
    "state",
    "env/tmp",
    "env/pycache",
    "env/pip-cache",
)


def workspace_init() -> None:
    for name in _WORKSPACE_DIRS:
        (WORKSPACE / name).mkdir(parents=True, exist_ok=True)


def workspace_environment() -> dict[str, str]:
    workspace_init()
    env = dict(os.environ)
    for key in ("TMPDIR", "TMP", "TEMP"):
        env[key] = str(WORKSPACE / "env/tmp")
    env["PIP_CACHE_DIR"] = str(WORKSPACE / "env/pip-cache")
    env["PYTHONPYCACHEPREFIX"] = str(WORKSPACE / "env/pycache")
    tempfile.tempdir = env["TMPDIR"]
    return env


def activate_process_env() -> None:
    workspace_init()
    tmp = str(WORKSPACE / "env/tmp")
    for name in ("TMPDIR", "TMP", "TEMP"):
        os.environ[name] = tmp
    os.environ["PIP_CACHE_DIR"] = str(WORKSPACE / "env/pip-cache")
    os.environ["PYTHONPYCACHEPREFIX"] = str(WORKSPACE / "env/pycache")
    tempfile.tempdir = tmp
    sys.pycache_prefix = str(WORKSPACE / "env/pycache")
