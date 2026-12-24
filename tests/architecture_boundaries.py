#!/usr/bin/env python3
"""Check source and header dependencies, core output, and adapter execution."""
import json
import posixpath
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEBT = ROOT / "tests/architecture_debt.json"
CORE = {"agent", "runtime", "session", "config", "hooks", "tools",
        "remote", "security", "auth"}
EXTENSIONS = {".h", ".hh", ".hpp", ".hxx", ".c", ".cc", ".cpp", ".cxx"}

# Core layering, lowest first: a unit may include only units of equal or lower
# rank. Adapters (cli, http, tui) and nebulad sit above all of these.
LAYERS = (
    ("util", "platform"),
    ("security", "runtime/paths", "runtime/runtime_info", "runtime/documentation",
     "runtime/input_images", "runtime/pasted_images", "runtime/harness_messages", "runtime/primitives"),
    ("session",),
    ("auth", "config", "runtime/usage"),
    ("remote",),
    ("tools",),
    ("agent",),
    ("runtime/configuration", "runtime/execution"),
    ("hooks",),
)
RANK = {unit: rank for rank, units in enumerate(LAYERS) for unit in units}
# Leaf runtime services that lower layers may use. They must stay leaves: as
# "runtime/primitives" they may include only util, platform and security.
PRIMITIVES = {
    "runtime/execution/" + name for name in (
        "run_context", "job_budget", "process_state", "event_channel",
        "background_events", "session_notices", "steering", "run_registry",
        "run_status_bus", "hook_order", "command_owner", "approval")
} | {"runtime/configuration/credential_store"}

def layer_unit(path):
    """Map 'runtime/execution/run_context.hpp' to its layering unit."""
    stem = path.rsplit(".", 1)[0]
    if stem in PRIMITIVES:
        return "runtime/primitives"
    parts = path.split("/")
    if parts[0] == "runtime" and len(parts) > 1:
        return "runtime/" + parts[1].split(".")[0]
    return parts[0]

def tui_runtime_dependency(relative, dependency):
    # Check both include-root paths and paths relative to a TUI source/header.
    for base in ("include", relative.parent.as_posix()):
        path = posixpath.normpath(posixpath.join(base, dependency))
        folder, _, name = path.partition("/")
        if folder in {"src", "include"} and (
                name.split("/")[0] in CORE | {"http", "nebulad"} or
                name in {"platform/sandbox.hpp", "httplib.h"}):
            return True
    return False

def violations(root=ROOT):
    found = set()
    for folder in ("include", "src"):
        for path in (root / folder).rglob("*"):
            if path.suffix not in EXTENSIONS:
                continue
            relative = path.relative_to(root)
            subsystem = relative.parts[1]
            neutral = subsystem in CORE or (
                subsystem == "nebulad" and path.name != "main.cc")
            text = path.read_text()
            for dependency in re.findall(
                    r'^\s*#\s*include\s*["<]([^">]+)[">]', text, re.M):
                target = dependency.split("/")[0]
                forbidden = (
                    neutral and target in {"tui", "http"} or
                    subsystem in CORE - {"hooks"} and target in {"hooks", "nebulad"} or
                    subsystem == "http" and target == "tui" or
                    subsystem == "tui" and tui_runtime_dependency(relative, dependency))
                # OAuth and Antigravity's ACP MCP bridge own loopback-only listeners;
                # they do not import the Runtime API adapter. Other neutral modules cannot host it.
                if (neutral and dependency == "httplib.h" and
                        relative.as_posix() not in {"src/auth/codex_auth.cc", "src/remote/antigravity_source.cc"}):
                    forbidden = True
                if forbidden:
                    found.add(f"{relative.as_posix()}: include {dependency}")
                source_rank = RANK.get(layer_unit("/".join(relative.parts[1:])))
                target_rank = RANK.get(layer_unit(dependency)) if "/" in dependency else None
                if source_rank is not None and target_rank is not None and target_rank > source_rank:
                    found.add(f"{relative.as_posix()}: layer include {dependency}")
            if neutral:
                for output in ("std::cout", "std::cerr", "std::clog"):
                    if output in text:
                        found.add(f"{relative.as_posix()}: {output}")
                if re.search(r'(?<!\w)(?:std::)?(?:printf|puts|putchar)\s*\(', text):
                    found.add(f"{relative.as_posix()}: terminal stdio")
                if re.search(r'\bfprintf\s*\(\s*(?:stdout|stderr)\b', text):
                    found.add(f"{relative.as_posix()}: terminal stdio")
                if re.search(r'\bf(?:puts|putc)\s*\([^;]*,\s*(?:stdout|stderr)\s*\)', text):
                    found.add(f"{relative.as_posix()}: terminal stdio")
                if re.search(r'\\(?:033|x1[bB]|e)\[', text):
                    found.add(f"{relative.as_posix()}: terminal escape")
            # Operating-system specifics live only in src/platform/<os>/ behind
            # include/platform/ (vendored third-party libraries are exempt).
            if subsystem != "platform" and path.name not in {"yyjson.h", "yyjson.c", "httplib.h", "httplib.cc"}:
                if re.search(r'^\s*#\s*if.*\b(?:__linux__|__APPLE__|_WIN32|__MACH__)\b', text, re.M):
                    found.add(f"{relative.as_posix()}: OS check outside platform")
                for header in re.findall(r'^\s*#\s*include\s*<((?:linux|mach-o|sys/(?:inotify|prctl|syscall|epoll))[^>]*)>', text, re.M):
                    found.add(f"{relative.as_posix()}: include <{header}> outside platform")
            if subsystem in {"tui", "http", "nebulad", "hooks", "tools"}:
                if re.search(r'\brun_turn\s*\(', text):
                    found.add(f"{relative.as_posix()}: direct run_turn")
    return found

if __name__ == "__main__":
    actual = violations()
    allowed = set(json.loads(DEBT.read_text()))
    added, stale = actual - allowed, allowed - actual
    if added or stale:
        for item in sorted(added): print("Forbidden dependency:", item)
        for item in sorted(stale): print("Remove resolved migration debt:", item)
        raise SystemExit(1)
    print(f"PASS: architecture boundaries ({len(allowed)} explicitly tracked migration dependencies)")
