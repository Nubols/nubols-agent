#!/usr/bin/env python3
"""Release drafts must reject changed bytes and rehearsal-only candidates before GitHub."""
import hashlib
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location("release", ROOT / "scripts/release.py")
release = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release)
with tempfile.TemporaryDirectory(prefix="nubols-release-coordinator-") as directory:
    root = Path(directory)
    version = "0.2.0"
    payload = root / ("v" + version)
    payload.mkdir()
    archive = payload / "nubols-linux-x86_64.tar.gz"
    archive.write_bytes(b"fixture archive")
    installer = root / "install.sh"
    installer.write_text("# fixture installer\n")
    windows = root / "install.ps1"
    windows.write_text("# fixture Windows installer\n")
    checksum = hashlib.sha256(archive.read_bytes()).hexdigest()
    metadata = {"version": version, "archive_sha256": checksum,
                "installer_sha256": hashlib.sha256(installer.read_bytes()).hexdigest(),
                "windows_installer_sha256": hashlib.sha256(windows.read_bytes()).hexdigest(),
                "dirty": True}
    (payload / "SHA256SUMS").write_text(checksum + "  " + archive.name + "\n")
    (root / "latest.txt").write_text(version + "\n")
    (root / "release.json").write_text(json.dumps(metadata))
    assert release.candidate_at(root)[1] == metadata
    for target in [archive, installer, windows, payload / "SHA256SUMS", root / "latest.txt"]:
        original = target.read_bytes()
        target.write_bytes(original + b"changed")
        try:
            release.candidate_at(root)
            raise AssertionError("Changed candidate accepted: " + str(target))
        except ValueError:
            pass
        target.write_bytes(original)
    result = subprocess.run([sys.executable, str(ROOT / "scripts/release.py"), "draft",
                             "--candidate", str(root), "--repository", "fixture/never-upload",
                             "--notes-file", str(root / "notes.md")],
                            text=True, capture_output=True)
    assert result.returncode != 0 and "rehearsal-only" in result.stderr, result.stderr

# A passed check is skipped on the same clean tree, run again on another tree,
# and never recorded or skipped for a dirty one or under NUBOLS_RECHECK.
with tempfile.TemporaryDirectory(prefix="nubols-release-stamps-") as directory:
    ran = []
    state = {"tree": "tree-a", "dirty": ""}
    release.STAMPS = Path(directory) / "stamps"
    release.run = lambda *args: ran.append(args)
    release.git = lambda *args: state["dirty"] if args[0] == "status" else state["tree"]
    release.check("agent-test", "make", "test")
    release.check("agent-test", "make", "test")
    assert len(ran) == 1, ran
    state["tree"] = "tree-b"
    release.check("agent-test", "make", "test")
    assert len(ran) == 2, ran
    state["dirty"] = " M src/main.cc"
    release.check("agent-test", "make", "test")
    release.check("agent-test", "make", "test")
    assert len(ran) == 4, ran
    state["dirty"] = ""
    import os
    os.environ["NUBOLS_RECHECK"] = "1"
    release.check("agent-test", "make", "test")
    del os.environ["NUBOLS_RECHECK"]
    assert len(ran) == 5, ran
print("PASS: candidate integrity, dirty draft refusal and per-tree check stamps")
