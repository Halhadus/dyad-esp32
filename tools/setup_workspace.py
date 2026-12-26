#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import sys

sys.dont_write_bytecode = True

import argparse
import shutil
import subprocess

from config import ROOT, WORKSPACE, workspace_environment, workspace_init
from toolchain import MANIFEST, install, is_installed, tool_path, tools_path


def print_status() -> None:
    venv = WORKSPACE / "env/python"
    py = venv / "bin/python"
    esptool_ver = "MISSING"
    if py.is_file():
        r = subprocess.run([str(py), "-m", "esptool", "version"], capture_output=True, text=True)
        if r.returncode == 0 and r.stdout.strip():
            esptool_ver = r.stdout.strip().splitlines()[0]
    print(f"dyad workspace: {WORKSPACE}")
    print(f"  tools:   {tools_path()}")
    print(f"  python:  {py if py.is_file() else 'MISSING'}")
    print(f"  esptool: {esptool_ver}")
    for name in MANIFEST:
        ok = is_installed(name)
        print(f"  {name}: {tool_path(name) if ok else 'MISSING'}")
    print(f"  picocom: {shutil.which('picocom') or 'MISSING'}")


def main() -> None:
    parser = argparse.ArgumentParser(description="Prepare the isolated Dyad workspace.")
    parser.add_argument("--offline", action="store_true", help="Create venv and install cached Python packages only.")
    parser.add_argument("--with-qemu", action="store_true", help="Also install pinned qemu-xtensa, GDB, and ROM ELFs.")
    parser.add_argument("--all", action="store_true", help="Install all tools in tools/toolchain.json.")
    parser.add_argument("--status", action="store_true", help="Print workspace and toolchain status without modifying anything.")
    parser.add_argument("--skip-python", action="store_true", help="Skip Python environment creation and dependency installation.")
    args = parser.parse_args()

    if args.status:
        print_status()
        return

    workspace_init()
    if not args.skip_python:
        env = workspace_environment()
        venv = WORKSPACE / "env/python"
        python = venv / "bin/python"
        if not python.exists():
            subprocess.run([sys.executable, "-m", "venv", str(venv)], check=True, env=env)
        pip_cmd = [str(python), "-m", "pip", "install"]
        if args.offline:
            pip_cmd.append("--no-index")
        pip_cmd.extend(["-r", str(ROOT / "requirements.txt")])
        subprocess.run(pip_cmd, check=True, env=env)
    if args.offline:
        print_status()
        return
    names = ["xtensa-esp-elf"]
    if args.with_qemu or args.all:
        names.extend(["qemu-xtensa", "xtensa-esp-elf-gdb", "esp-rom-elfs"])
    install(tuple(names))
    print_status()


if __name__ == "__main__":
    main()
