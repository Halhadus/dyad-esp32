# SPDX-License-Identifier: GPL-3.0-or-later
import hashlib
import json
import os
import platform
import shutil
import tarfile
import tempfile
import urllib.request
import zipfile
from pathlib import Path

from config import ROOT, WORKSPACE, workspace_environment, workspace_init

MANIFEST = json.loads((ROOT / "tools/toolchain.json").read_text())


def tools_path() -> Path:
    return Path(os.environ.get("DYAD_TOOLS_PATH", WORKSPACE / "deps/toolchains")).expanduser().resolve()


def tool_path(name: str) -> Path:
    return tools_path() / "tools" / name / MANIFEST[name]["version"]


def python_environment() -> Path:
    folder = Path(os.environ.get("DYAD_PYTHON_ENV", WORKSPACE / "env/python")).expanduser().resolve()
    if not (folder / "bin/python").is_file():
        raise RuntimeError("Project Python environment is missing; run python3 tools/setup_workspace.py")
    return folder


def compiler() -> Path:
    path = tool_path("xtensa-esp-elf") / "xtensa-esp-elf/bin/xtensa-esp32s3-elf-gcc"
    if not path.is_file():
        raise RuntimeError("Target compiler is missing; run python3 tools/setup_workspace.py")
    return path


def qemu_binary() -> Path:
    path = tool_path("qemu-xtensa") / "qemu/bin/qemu-system-xtensa"
    if not path.is_file():
        raise RuntimeError("QEMU binary is missing; run python3 tools/setup_workspace.py --with-qemu")
    return path


def host_tool(name: str) -> str:
    path = python_environment() / "bin" / name
    if not path.is_file():
        raise RuntimeError(f"Missing tool {name}; run python3 tools/setup_workspace.py")
    return str(path)


def environment(include_qemu: bool = False) -> dict[str, str]:
    env = workspace_environment()
    folders = [str(compiler().parent), str(python_environment() / "bin")]
    if include_qemu:
        q = tool_path("qemu-xtensa") / "qemu/bin"
        if q.is_dir():
            folders.insert(0, str(q))
    env["PATH"] = os.pathsep.join(folders) + os.pathsep + env.get("PATH", "")
    return env


def host() -> str:
    system = platform.system()
    machine = platform.machine().lower()
    if system == "Linux":
        if machine in ("x86_64", "amd64"):
            return "linux-amd64"
        if machine in ("aarch64", "arm64"):
            return "linux-arm64"
        if machine.startswith("arm"):
            return "linux-armhf"
        return ""
    if system == "Darwin":
        return "macos-arm64" if machine == "arm64" else "macos"
    return ""


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def is_installed(name: str) -> bool:
    offer = MANIFEST[name]["platforms"].get(host(), MANIFEST[name]["platforms"].get("any"))
    if not offer:
        return False
    marker = tool_path(name) / ".archive-sha256"
    return marker.is_file() and marker.read_text().strip() == offer["sha256"]


def install(names: tuple[str, ...] = ("xtensa-esp-elf",)) -> None:
    workspace_init()
    for name in names:
        metadata = MANIFEST[name]
        platforms = metadata["platforms"]
        offer = platforms.get(host(), platforms.get("any"))
        if not offer:
            raise RuntimeError(f"Unsupported toolchain platform: {platform.system()} {platform.machine()}")
        destination = tool_path(name)
        marker = destination / ".archive-sha256"
        if marker.is_file() and marker.read_text().strip() == offer["sha256"]:
            print(f"Already installed {name} {metadata['version']}")
            continue
        if destination.exists():
            raise RuntimeError(f"Incomplete toolchain directory: {destination}")
        destination.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(prefix=".tool-", dir=destination.parent) as temp_dir:
            temp = Path(temp_dir)
            archive = temp / "download"
            print(f"Downloading {name} {metadata['version']}", flush=True)
            with urllib.request.urlopen(offer["url"], timeout=60) as source, archive.open("wb") as output:
                shutil.copyfileobj(source, output)
            digest = _sha256_file(archive)
            if archive.stat().st_size != offer["size"] or digest != offer["sha256"]:
                raise RuntimeError(f"Toolchain download checksum mismatch: {name}")
            extracted = temp / "files"
            extracted.mkdir()
            if offer["url"].endswith(".zip"):
                with zipfile.ZipFile(archive) as zf:
                    for entry in zf.infolist():
                        if not (extracted / entry.filename).resolve().is_relative_to(extracted.resolve()):
                            raise RuntimeError("Invalid archive member")
                    zf.extractall(extracted)
            else:
                with tarfile.open(archive) as tf:
                    tf.extractall(extracted, filter="data")
            (extracted / marker.name).write_text(offer["sha256"])
            try:
                extracted.rename(destination)
            except OSError:
                if not is_installed(name):
                    raise
        print(f"Installed {name} {metadata['version']}")
