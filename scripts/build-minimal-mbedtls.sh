#!/bin/sh
# Build a minimal static mbedTLS 3.6 LTS into PREFIX for Linux release binaries.
# Keeps TLS 1.2/1.3, X.509, SHA-256, Base64, and RSA/ECDSA with pthread safety,
# eliminating the ~3.8 MB OpenSSL runtime RSS and libssl3/libssl3t64 ABI coupling.
set -eu

PREFIX="${1:-/opt/minimal-mbedtls}"
MBEDTLS_VERSION="3.6.5"
MBEDTLS_URL="https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBEDTLS_VERSION}/mbedtls-${MBEDTLS_VERSION}.tar.bz2"
MBEDTLS_SHA256="4a11f1777bb95bf4ad96721cac945a26e04bf19f57d905f241fe77ebeddf46d8"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

TARBALL="$WORK/mbedtls-${MBEDTLS_VERSION}.tar.bz2"
python3 - "$MBEDTLS_URL" "$TARBALL" <<'PY'
import sys, urllib.request
urllib.request.urlretrieve(sys.argv[1], sys.argv[2])
PY

printf '%s  %s\n' "$MBEDTLS_SHA256" "$TARBALL" | sha256sum -c -
python3 - "$TARBALL" "$WORK" <<'PY'
import sys, tarfile
with tarfile.open(sys.argv[1], "r:bz2") as tf:
    tf.extractall(sys.argv[2])
PY

cd "$WORK/mbedtls-${MBEDTLS_VERSION}"
# Enable pthread locking so concurrent libcurl HTTPS requests share entropy safely.
python3 scripts/config.py set MBEDTLS_THREADING_C
python3 scripts/config.py set MBEDTLS_THREADING_PTHREAD

JOBS="$(nproc 2>/dev/null || echo 2)"
CFLAGS_VAL="${CFLAGS:--Os -ffunction-sections -fdata-sections}"
make -j"$JOBS" lib CFLAGS="$CFLAGS_VAL"

mkdir -p "$PREFIX/lib" "$PREFIX/include"
cp -R include/mbedtls include/psa "$PREFIX/include/"
cp library/libmbedtls.a library/libmbedx509.a library/libmbedcrypto.a "$PREFIX/lib/"
