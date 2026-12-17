#!/usr/bin/env python3
"""Produce an immutable Linux candidate outside the checkout; never publish it."""
import argparse
import hashlib
import importlib.util
import json
from pathlib import Path
import os
import subprocess
import shutil

ROOT = Path(__file__).resolve().parents[1]
_spec = importlib.util.spec_from_file_location('package_release', ROOT / 'scripts/package-release.py')
package_release = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(package_release)


def git(*args):
    return subprocess.check_output(['git', '-C', str(ROOT), *args], text=True).strip()


def package(artifact, output, version):
    output.mkdir(parents=True, exist_ok=True)
    epoch = int(git('show', '-s', '--format=%ct', 'HEAD'))
    extra = {'manifest.json': artifact / 'manifest.json', 'build-packages.txt': artifact / 'build-packages.txt'}
    return package_release.package(artifact / 'nubols', extra, output, version, 'nubols-linux-x86_64.tar.gz', epoch)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True, help='NEW directory outside the source checkout')
    parser.add_argument('--allow-dirty', action='store_true', help='Local experiments only; manifest remains dirty')
    parser.add_argument('--artifact', type=Path, help='Package an existing inspected artifact instead of rebuilding')
    parser.add_argument('--with-upgrade-fixture', action='store_true', help='Build a test-only second version for installer lifecycle checks')
    args = parser.parse_args()
    output = args.output.resolve()
    if output == ROOT or ROOT in output.parents: parser.error('Output must be outside the repository')
    dirty = bool(git('status', '--porcelain', '--untracked-files=normal'))
    if dirty and not args.allow_dirty: parser.error('Commit source before producing a release; --allow-dirty is for local tests')
    output.mkdir(parents=True, exist_ok=False)
    matrix = json.loads((ROOT / 'tests/compatibility/matrix.json').read_text())
    baseline = matrix['targets'][matrix['build_target']]['image']
    artifact = args.artifact.resolve() if args.artifact else output / 'artifact'
    revision = git('rev-parse', 'HEAD')
    jobs = os.environ.get('NUBOLS_BUILD_JOBS', '4')
    if not args.artifact:
        command = ['docker', 'build', '--no-cache', '--progress', 'plain', '-f', 'tests/compatibility/containers/build.Dockerfile',
                   '--build-arg', 'BASE=' + baseline, '--build-arg', 'REVISION=' + revision,
                   '--build-arg', 'DIRTY=' + str(dirty).lower(), '--build-arg', 'JOBS=' + jobs, '--target', 'artifact',
                   '--output', 'type=local,dest=' + str(artifact), '.']
        with (output / 'build.log').open('w') as log:
            subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
    manifest = json.loads((artifact / 'manifest.json').read_text())
    assert hashlib.sha256((artifact / 'nubols').read_bytes()).hexdigest() == manifest['sha256']
    if not args.allow_dirty:
        assert manifest['version']['build'] == {'revision': revision, 'dirty': False}, 'Artifact does not match clean source'
    version = manifest['version']['version']
    assert version == (ROOT / 'VERSION').read_text().strip()
    checksum = package(artifact, output, version)
    if args.with_upgrade_fixture:
        fixture = output / 'fixture-artifact'
        command = ['docker', 'build', '--progress', 'plain', '-f', 'tests/compatibility/containers/build.Dockerfile',
                   '--build-arg', 'BASE=' + baseline, '--build-arg', 'REVISION=' + revision,
                   '--build-arg', 'DIRTY=' + str(dirty).lower(), '--build-arg', 'JOBS=' + jobs, '--target', 'fixture-artifact',
                   '--output', 'type=local,dest=' + str(fixture), '.']
        with (output / 'fixture-build.log').open('w') as log:
            subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, check=True)
        package(fixture, output / 'upgrade-fixture', '0.0.0-fixture')
    summary = {'version': version, 'artifact_sha256': manifest['sha256'], 'archive_sha256': checksum,
               'source_revision': manifest['version']['build']['revision'], 'dirty': manifest['version']['build']['dirty'],
               'baseline_image': baseline, 'status': 'candidate-not-published'}
    shutil.copy2(ROOT / 'scripts/install.sh', output / 'install.sh')
    summary['installer_sha256'] = hashlib.sha256((output / 'install.sh').read_bytes()).hexdigest()
    # Windows: installs the same release inside WSL (irm https://nubols.com/install.ps1 | iex).
    shutil.copy2(ROOT / 'scripts/install.ps1', output / 'install.ps1')
    summary['windows_installer_sha256'] = hashlib.sha256((output / 'install.ps1').read_bytes()).hexdigest()
    (output / 'release.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(json.dumps(summary))


if __name__ == '__main__':
    main()
