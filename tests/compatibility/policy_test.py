#!/usr/bin/env python3
"""Prove ABI guards reject a real artifact under deliberately tighter policies."""
import copy
import json
from pathlib import Path
import sys
from artifact import inspect

matrix = json.loads(Path(__file__).with_name('matrix.json').read_text())
binary = str(Path(sys.argv[1]).resolve())
inspect(binary, matrix)
for family in ('GLIBC', 'GLIBCXX', 'CXXABI', 'OPENSSL', 'openssl_soname'):
    stricter = copy.deepcopy(matrix)
    stricter['abi'][family] = 'libcrypto.so.999' if family == 'openssl_soname' else '0.0'
    try:
        inspect(binary, stricter)
    except (AssertionError, ValueError):
        continue
    raise AssertionError('Artifact policy did not enforce ' + family)
stricter = copy.deepcopy(matrix)
stricter['needed'].remove('libssl.so.3')
try:
    inspect(binary, stricter)
except AssertionError:
    pass
else:
    raise AssertionError('Undeclared SONAME accepted')
print('PASS: real ELF accepted at baseline and rejected for undeclared ABI requirements')
