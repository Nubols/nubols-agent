#!/bin/sh
# Build a minimal static libcurl (HTTP/HTTPS + TLS + zlib only) into PREFIX.
# Set MBEDTLS_PREFIX to build against static mbedTLS instead of OpenSSL.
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
if [ -n "${MBEDTLS_PREFIX:-}" ]; then
  TLS_ARGS="--without-openssl --with-mbedtls=$MBEDTLS_PREFIX --with-ca-bundle=/etc/ssl/certs/ca-certificates.crt --with-ca-path=/etc/ssl/certs"
  EXTRA_CPPFLAGS="-I$MBEDTLS_PREFIX/include"
  EXTRA_LDFLAGS="-L$MBEDTLS_PREFIX/lib"
  EXTRA_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lpthread"
else
  TLS_ARGS="--with-openssl"
  EXTRA_CPPFLAGS=""
  EXTRA_LDFLAGS=""
  EXTRA_LIBS=""
fi

CFLAGS="${CFLAGS:--Os -ffunction-sections -fdata-sections}" \
CPPFLAGS="${CPPFLAGS:-} $EXTRA_CPPFLAGS" \
LDFLAGS="${LDFLAGS:-} $EXTRA_LDFLAGS" \
LIBS="${LIBS:-} $EXTRA_LIBS" \
./configure \
  --prefix="$PREFIX" \
  --disable-shared \
  --enable-static \
  $TLS_ARGS \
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
