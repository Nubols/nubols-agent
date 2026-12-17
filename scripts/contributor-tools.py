#!/usr/bin/env python3
"""Optional LLVM 18 tooling; never used by normal builds or installations."""
import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
VENDORED = {"include/json.hpp", "include/httplib.h", "src/httplib.cc"}
SUFFIXES = {".cc", ".cpp", ".c", ".hpp", ".h"}


def maintained_files():
    output = subprocess.check_output(
        ["git", "ls-files", "-z", "--cached", "--others", "--exclude-standard"], cwd=ROOT)
    return sorted({name for name in output.decode().split("\0")
                   if name and name.split("/")[0] in {"src", "include", "tests"}
                   and Path(name).suffix in SUFFIXES and name not in VENDORED
                   and (ROOT / name).is_file()})


def tool(name):
    executable = os.environ.get(name.upper().replace("-", "_"), name + "-18")
    try:
        version = subprocess.check_output([executable, "--version"], text=True)
    except FileNotFoundError:
        raise RuntimeError(f"Optional contributor tool missing: {executable}. Install {name}-18; normal make does not require it.")
    if not re.search(r"version 18\.", version):
        raise RuntimeError(f"{executable}: LLVM 18 is required to match CI")
    return executable


def database():
    # Ask Make for its actual compiler invocations, including generated-header
    # include paths and contributor overrides. No compiler/build-system switch.
    output = subprocess.check_output(
        ["make", "--no-print-directory", "-B", "-n", "all", "contributor-test-objects"], cwd=ROOT, text=True)
    entries = {}
    maintained = set(maintained_files())
    for line in output.splitlines():
        if " -c " not in line or " -o " not in line:
            continue
        arguments = shlex.split(line)
        source = arguments[arguments.index("-c") + 1]
        if source not in maintained:
            continue
        entries[source] = {"directory": str(ROOT), "file": source, "arguments": arguments}
    destination = ROOT / "compile_commands.json"
    destination.write_text(json.dumps(list(entries.values()), indent=2) + "\n")
    print(f"Wrote {len(entries)} compile commands to {destination}")
    return entries


def check_format(executable, files):
    """Report files needing formatting without dumping per-token diagnostics."""
    changed = []
    for name in files:
        result = subprocess.run(
            [executable, "--style=file:" + str(ROOT / ".clang-format"), name],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if result.returncode:
            print(f"Formatter failed for {name}:", file=sys.stderr)
            print("\n".join(result.stderr.decode(errors="replace").splitlines()[:20]), file=sys.stderr)
            return 1
        if result.stdout != (ROOT / name).read_bytes():
            changed.append(name)
    if changed:
        print(f"Formatting required in {len(changed)} file(s):", file=sys.stderr)
        for name in changed[:40]:
            print(f"  {name}", file=sys.stderr)
        if len(changed) > 40:
            print(f"  ... {len(changed) - 40} more files", file=sys.stderr)
        print("Run make format with LLVM 18, review the changes, and commit them.", file=sys.stderr)
        return 1
    print(f"PASS: formatting ({len(files)} files)")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["format", "format-check", "database", "lint"])
    parser.add_argument("files", nargs="*")
    args = parser.parse_args()
    if args.action in {"format", "format-check"}:
        if not (ROOT / ".clang-format").is_file():
            raise RuntimeError("Missing .clang-format. Restore and track the repository style; refusing LLVM's fallback style.")
        executable = tool("clang-format")
        files = maintained_files()
        if args.action == "format-check":
            return check_format(executable, files)
        return subprocess.call([executable, "--style=file:" + str(ROOT / ".clang-format"), "-i", *files], cwd=ROOT)
    entries = database()
    if args.action == "database":
        return 0
    executable = tool("clang-tidy")
    selected = args.files or sorted(name for name in entries if name.startswith("src/"))
    for source in selected:
        if source not in entries:
            raise RuntimeError(f"No compile command for {source}")
    # Six clang-tidy processes peak near 4 GB: a full lint takes ~4 minutes
    # instead of ~9 with two.
    jobs = int(os.environ.get("LINT_JOBS", str(min(6, os.cpu_count() or 2))))
    if jobs < 1:
        raise RuntimeError("LINT_JOBS must be positive")
    failed = False
    def inspect(source):
        print(f"Linting {source}", flush=True)
        return subprocess.run([executable, "-p", str(ROOT), source], cwd=ROOT,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        pending = {pool.submit(inspect, source): source for source in selected}
        for future in as_completed(pending):
            result = future.result()
            print(f"--- {pending[future]} ---\n{result.stdout}", flush=True)
            failed |= result.returncode != 0
    return int(failed)



if __name__ == "__main__":
    try:
        sys.exit(main())
    except (RuntimeError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        sys.exit(1)
