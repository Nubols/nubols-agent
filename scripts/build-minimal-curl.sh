#!/bin/sh
# Build a minimal static libcurl (HTTP/HTTPS + OpenSSL + zlib only) into PREFIX.
# Avoids pulling in 27+ transitive shared libraries (gnutls, ldap, rtmp, ssh,
# krb5, brotli, zstd, libpsl, idn2, ...) on Linux release binaries.
set -eu

PREFIX="${1:-/opt/minimal-curl}"
CURL_VERSION="8.12.1"
CURL_URL="https://curl.se/download/curl-${CURL_VERSION}.tar.gz"
CURL_SHA256="7b40ea64947e0b440716a4d7f0b7aa56230a5341c8377d7b609649d4aea8dbcf"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

TARBALL="$WORK/curl-${CURL_VERSION}.tar.gz"
python3 - "$CURL_URL" "$TARBALL" <<'PY'
import sys, urllib.request
urllib.request.urlretrieve(sys.argv[1], sys.argv[2])
PY

printf '%s  %s\n' "$CURL_SHA256" "$TARBALL" | sha256sum -c -
tar -xzf "$TARBALL" -C "$WORK"

cd "$WORK/curl-${CURL_VERSION}"
CFLAGS="${CFLAGS:--Os -ffunction-sections -fdata-sections}" \
./configure \
  --prefix="$PREFIX" \
  --disable-shared \
  --enable-static \
  --with-openssl \
  --with-zlib \
  --without-libpsl \
  --without-libidn2 \
  --without-brotli \
  --without-zstd \
  --without-librtmp \
  --without-libssh \
  --without-libssh2 \
  --without-nghttp2 \
  --disable-ldap \
  --disable-ldaps \
  --disable-ftp \
  --disable-file \
  --disable-rtsp \
  --disable-dict \
  --disable-telnet \
  --disable-tftp \
  --disable-pop3 \
  --disable-imap \
  --disable-smb \
  --disable-smtp \
  --disable-gopher \
  --disable-mqtt \
  --disable-manual \
  --disable-docs \
  --disable-ntlm \
  --disable-sspi \
  --disable-tls-srp \
  --disable-alt-svc \
  --disable-hsts \
  --disable-cookies \
  --disable-websockets

JOBS="$(nproc 2>/dev/null || echo 2)"
make -C lib -j"$JOBS" install
make -C include -j"$JOBS" install
