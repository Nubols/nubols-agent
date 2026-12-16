#!/usr/bin/env python3
"""Inspect the shipped ELF, not the developer's compiler or declared version."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys


def output(*args):
    return subprocess.check_output(args, text=True)


def inspect(binary, contract):
    symbols = output('readelf', '--version-info', binary)
    maximum = {}
    for family, ceiling in contract['abi'].items():
        if family == 'openssl_soname':
            continue
        versions = re.findall(r'\b' + family + r'_([0-9.]+)', symbols)
        if not versions:
            continue
        highest = max(versions, key=lambda v: tuple(map(int, v.split('.'))))
        if tuple(map(int, highest.split('.'))) > tuple(map(int, ceiling.split('.'))):
            raise ValueError(f'{family}_{highest} exceeds declared floor {ceiling}')
        maximum[family] = highest
    needed = re.findall(r'Shared library: \[([^]]+)\]', output('readelf', '-d', binary))
    allowed_needed = set(contract['needed'])
    if os.environ.get('NUBOLS_TLS_MODE') == 'system':
        allowed_needed |= {'libcurl.so.4', 'libcrypto.so.3'}
    assert set(needed) <= allowed_needed, 'Undeclared direct dependency: ' + str(needed)
    if 'openssl_soname' in contract['abi']:
        assert contract['abi']['openssl_soname'] in needed, needed
    assert 'libz.so.1' in needed and 'libc.so.6' in needed, needed
    assert 'Advanced Micro Devices X86-64' in output('readelf', '-h', binary)
    notes = output('readelf', '-n', binary)
    assert not re.search(r'x86-64-v[234]', notes), 'Raised CPU ISA requirement'
    return {'sha256': hashlib.sha256(Path(binary).read_bytes()).hexdigest(),
            'required_symbols': maximum, 'needed': needed,
            'elf_notes': notes, 'version': json.loads(output(binary, '--version'))}


if __name__ == '__main__':
    matrix = json.loads(Path(__file__).with_name('matrix.json').read_text())
    result = inspect(str(Path(sys.argv[1]).resolve()), matrix)
    result['build'] = {'compiler': output('g++', '--version').splitlines()[0],
                       'base_image': os.environ.get('NUBOLS_BUILD_BASE_IMAGE', 'unknown'),
                       'flags': '-std=c++17 -Wall -Wextra -Werror -DCPPHTTPLIB_ZLIB_SUPPORT -Iinclude -MMD -MP -Os -march=x86-64 -mtune=generic',
                       'matrix_sha256': hashlib.sha256(Path(__file__).with_name('matrix.json').read_bytes()).hexdigest()}
    Path(sys.argv[2]).write_text(json.dumps(result, indent=2) + '\n')
