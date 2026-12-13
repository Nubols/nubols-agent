#!/usr/bin/env python3
"""Run the offline TUI menu gallery. Only a C/C++ toolchain is required."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def main():
    if not (sys.stdin.isatty() and sys.stdout.isatty()):
        sys.exit("Run the menu preview in an interactive terminal.")
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix="nubols-menus-") as directory:
        obj = Path(directory) / "linenoise.o"
        binary = Path(directory) / "menus"
        cc = shlex.split(os.environ.get("CC") or "cc")
        cxx = shlex.split(os.environ.get("CXX") or "c++")
        subprocess.run([*cc, "-Iinclude", "-c", "src/linenoise.c", "-o", obj], cwd=root, check=True)
        subprocess.run([*cxx, "-std=c++17", "-Iinclude", "-pthread", "scripts/menu-preview.cc",
                        "src/tui/display_lock.cc", obj, "-o", binary], cwd=root, check=True)
        return subprocess.call([binary])


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
    except (OSError, subprocess.CalledProcessError) as error:
        sys.exit(f"Could not build the preview with CC and CXX: {error}")
