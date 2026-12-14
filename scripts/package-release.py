#!/usr/bin/env python3
"""Package one built binary as a reproducible release archive for install.sh.

Writes <output>/v<version>/<archive> and appends its line to SHA256SUMS. The
release workflow runs it once per platform and merges the results.
"""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import subprocess
import tarfile
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]
ARCHIVES = {
    'nubols-linux-x86_64.tar.gz',
    'nubols-darwin-arm64.tar.gz',
    'nubols-darwin-x86_64.tar.gz',
    'nubols-windows-x86_64.zip',
}


def package(binary, extra, output, version, archive_name, epoch):
    """Write the archive and add (or replace) its line in SHA256SUMS; return its checksum."""
    if archive_name not in ARCHIVES:
        raise ValueError('unknown archive name ' + archive_name)
    release = output / ('v' + version)
    release.mkdir(parents=True, exist_ok=True)
    archive = release / archive_name
    is_zip = archive_name.endswith('.zip')
    bin_name = 'nubols.exe' if is_zip else 'nubols'
    members = {bin_name: binary, 'LICENSE': ROOT / 'LICENSE', 'THIRD_PARTY_NOTICES.md': ROOT / 'THIRD_PARTY_NOTICES.md'}
    members.update({'licenses/' + p.name: p for p in (ROOT / 'licenses').iterdir() if p.is_file()})
    members.update(extra)
    if is_zip:
        dt = time.gmtime(max(epoch, 315532800))[:6]
        with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
            for name, path in sorted(members.items()):
                info = zipfile.ZipInfo(name, date_time=dt)
                info.compress_type = zipfile.ZIP_DEFLATED
                zf.writestr(info, Path(path).read_bytes())
    else:
        with archive.open('wb') as raw, gzip.GzipFile(fileobj=raw, mode='wb', filename='', mtime=epoch) as compressed:
            with tarfile.open(fileobj=compressed, mode='w') as tar:
                for name, path in sorted(members.items()):
                    data = Path(path).read_bytes()
                    entry = tarfile.TarInfo(name)
                    entry.size, entry.mtime, entry.mode = len(data), epoch, 0o755 if name == bin_name else 0o644
                    tar.addfile(entry, io.BytesIO(data))
    checksum = hashlib.sha256(archive.read_bytes()).hexdigest()
    sums = release / 'SHA256SUMS'
    lines = [line for line in (sums.read_text().splitlines() if sums.exists() else []) if not line.endswith('  ' + archive_name)]
    sums.write_text(''.join(sorted(line + '\n' for line in lines + [checksum + '  ' + archive_name])))
    (output / 'latest.txt').write_text(version + '\n')
    return checksum


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--archive', required=True, choices=sorted(ARCHIVES))
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cross', action='store_true', help='Skip running --version on a cross-compiled binary')
    args = parser.parse_args()
    expected_version = (ROOT / 'VERSION').read_text().strip()
    if args.cross:
        version = expected_version
        build = subprocess.check_output(['git', '-C', str(ROOT), 'rev-parse', '--short', 'HEAD'], text=True).strip()
    else:
        reported = json.loads(subprocess.check_output([str(args.binary.resolve()), '--version']))
        version = reported['version']
        assert version == expected_version, 'binary version differs from VERSION'
        build = reported['build']
    epoch = int(subprocess.check_output(['git', '-C', str(ROOT), 'show', '-s', '--format=%ct', 'HEAD'], text=True))
    checksum = package(args.binary, {}, args.output.resolve(), version, args.archive, epoch)
    print(json.dumps({'version': version, 'archive': args.archive, 'sha256': checksum, 'build': build}))


if __name__ == '__main__':
    main()
