#!/usr/bin/env python3
"""Local release coordinator. Only the explicit draft command contacts GitHub."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]


def run(*args):
    subprocess.run([str(arg) for arg in args], cwd=ROOT, check=True)


def git(*args):
    return subprocess.check_output(["git", *args], cwd=ROOT, text=True).strip()


# A check that passed is recorded under the source tree it ran on, so a later
# step on the same tree (the release branch, its squash-merged main commit, the
# deploy) does not run it again. NUBOLS_RECHECK=1 runs everything anyway.
STAMPS = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache") / "nubols-checks"


def stamp(name):
    if os.environ.get("NUBOLS_RECHECK") or git("status", "--porcelain", "--untracked-files=normal"):
        return None
    return STAMPS / (name + "-" + git("rev-parse", "HEAD^{tree}"))


def check(name, *args):
    path = stamp(name)
    if path and path.exists():
        print(f"SKIP: {name} already passed on this source tree")
        return
    run(*args)
    if path:
        STAMPS.mkdir(parents=True, exist_ok=True)
        path.write_text(git("rev-parse", "HEAD") + "\n")


def checks():
    # Quickest first, so a formatting or lint finding stops the release early.
    check("agent-format", "make", "format-check")
    check("agent-lint", "make", "lint")
    check("agent-test", "make", "-j2", "test")


def candidate_at(path):
    path = path.resolve()
    metadata = json.loads((path / "release.json").read_text())
    version = metadata["version"]
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?", version):
        raise ValueError("Invalid candidate version")
    release = path / ("v" + version)
    archive = release / "nubols-linux-x86_64.tar.gz"
    checksum = hashlib.sha256(archive.read_bytes()).hexdigest()
    if checksum != metadata["archive_sha256"]:
        raise ValueError("Candidate archive changed after preparation")
    if (release / "SHA256SUMS").read_text() != checksum + "  " + archive.name + "\n":
        raise ValueError("Candidate checksums do not match")
    installer = path / "install.sh"
    if hashlib.sha256(installer.read_bytes()).hexdigest() != metadata["installer_sha256"]:
        raise ValueError("Candidate installer changed after preparation")
    windows = path / "install.ps1"
    if hashlib.sha256(windows.read_bytes()).hexdigest() != metadata.get("windows_installer_sha256"):
        raise ValueError("Candidate Windows installer is missing or changed after preparation")
    if (path / "latest.txt").read_text().strip() != version:
        raise ValueError("latest.txt differs from candidate version")
    return path, metadata, archive


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("check", help="Format check, lint and tests, skipped for a tree that already passed")
    prepare = commands.add_parser("prepare", help="Validate and build a local Linux candidate")
    prepare.add_argument("--output", type=Path, required=True)
    prepare.add_argument("--allow-dirty", action="store_true", help="Rehearsal only; cannot create a GitHub draft")
    rehearse = commands.add_parser("rehearse", help="Install, update, rollback and uninstall in a temporary HOME")
    rehearse.add_argument("--candidate", type=Path, required=True)
    draft = commands.add_parser("draft", help="Explicitly upload a qualified Linux candidate as a GitHub draft")
    draft.add_argument("--candidate", type=Path, required=True)
    draft.add_argument("--repository", required=True, help="Public release destination OWNER/REPO")
    draft.add_argument("--notes-file", type=Path, required=True)
    args = parser.parse_args()
    if args.command == "check":
        checks()
    elif args.command == "prepare":
        if not args.allow_dirty and git("status", "--porcelain", "--untracked-files=normal"):
            parser.error("Source is dirty; commit before preparing, or use --allow-dirty for rehearsal only")
        checks()
        options = ["--allow-dirty"] if args.allow_dirty else []
        run(sys.executable, "scripts/release-linux.py", "--output", args.output,
            "--with-upgrade-fixture", *options)
        path = args.output.resolve()
        candidate_at(path)
    elif args.command == "rehearse":
        path, metadata, _ = candidate_at(args.candidate)
        evidence = path / "installer-evidence.json"
        run(sys.executable, "tests/compatibility/install_test.py", "--release", path,
            "--previous", path / "upgrade-fixture", "--output", evidence)
        report = json.loads(evidence.read_text())
        if report["artifact_sha256"] != metadata["artifact_sha256"]:
            raise ValueError("Rehearsal did not exercise the prepared binary")
    else:
        path, metadata, archive = candidate_at(args.candidate)
        if not re.fullmatch(r"[A-Za-z0-9_.-]+/[A-Za-z0-9_.-]+", args.repository):
            parser.error("Repository must be OWNER/REPO")
        if metadata["dirty"] or git("status", "--porcelain", "--untracked-files=normal"):
            parser.error("Dirty or rehearsal-only source cannot be uploaded")
        if metadata["source_revision"] != git("rev-parse", "HEAD"):
            parser.error("Candidate belongs to a different source revision")
        report = json.loads((path / "installer-evidence.json").read_text())
        required = {"clean-install", "self-update", "update-rollback", "corrupt-download",
                    "retained-session-after-upgrade-and-rollback", "uninstall-preserves-state"}
        if (report["status"] != "passed" or report["version"] != metadata["version"]
                or report["artifact_sha256"] != metadata["artifact_sha256"]
                or not required.issubset(report["checks"])):
            parser.error("Candidate needs a successful installation/update rehearsal")
        notes = args.notes_file.resolve()
        if not notes.is_file():
            parser.error("Release notes file does not exist")
        tag = "v" + metadata["version"]
        reference = json.loads(subprocess.check_output(
            ["gh", "api", "repos/" + args.repository + "/git/ref/tags/" + tag],
            text=True))["object"]
        for _ in range(5):
            if reference["type"] != "tag":
                break
            reference = json.loads(subprocess.check_output(
                ["gh", "api", "repos/" + args.repository + "/git/tags/" + reference["sha"]],
                text=True))["object"]
        if reference["type"] != "commit" or reference["sha"] != metadata["source_revision"]:
            parser.error("Remote release tag does not point at the qualified source revision")
        # No tag creation, public publication, latest promotion or Actions dispatch.
        run("gh", "release", "create", tag, "--repo", args.repository, "--verify-tag",
            "--draft", "--title", "Nubols Agent " + tag + " (Linux x86_64)",
            "--notes-file", notes, archive, archive.parent / "SHA256SUMS",
            path / "latest.txt", path / "install.sh", path / "install.ps1")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print("release: " + str(error), file=sys.stderr)
        raise SystemExit(1)
