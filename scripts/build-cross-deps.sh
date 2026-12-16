#!/bin/sh
# Cross-build minimal static zlib + mbedTLS 3.6.5 + libcurl 8.12.1 into PREFIX
# using `zig cc` (or a custom CC/AR/RANLIB).
#
# Usage:
#   sh scripts/build-cross-deps.sh <zig-target> <prefix>
# Examples:
#   sh scripts/build-cross-deps.sh x86_64-windows-gnu ~/.cache/nubols-win-deps
#   sh scripts/build-cross-deps.sh aarch64-macos      ~/.cache/nubols-macos-arm64-deps
set -eu

TARGET="${1:?usage: build-cross-deps.sh <zig-target> <prefix>}"
PREFIX="${2:?usage: build-cross-deps.sh <zig-target> <prefix>}"
ZIG="${ZIG:-zig}"

ZLIB_VER="1.3.1"
ZLIB_URL="https://github.com/madler/zlib/releases/download/v${ZLIB_VER}/zlib-${ZLIB_VER}.tar.gz"
ZLIB_SHA="9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"

MBED_VER="3.6.5"
MBED_URL="https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-${MBED_VER}/mbedtls-${MBED_VER}.tar.bz2"
MBED_SHA="4a11f1777bb95bf4ad96721cac945a26e04bf19f57d905f241fe77ebeddf46d8"

CURL_VER="8.12.1"
CURL_URL="https://curl.se/download/curl-${CURL_VER}.tar.gz"
CURL_SHA="7b40ea64947e0b440716a4d7f0b7aa56230a5341c8377d7b609649d4aea8dbcf"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

# Wrapper scripts so autotools/make see single-word CC/AR/RANLIB executables.
cat > "$WORK/cc" <<EOF
#!/bin/sh
exec "$ZIG" cc -target "$TARGET" "\$@"
EOF
cat > "$WORK/ar" <<EOF
#!/bin/sh
exec "$ZIG" ar "\$@"
EOF
cat > "$WORK/ranlib" <<EOF
#!/bin/sh
exec "$ZIG" ranlib "\$@"
EOF
chmod +x "$WORK/cc" "$WORK/ar" "$WORK/ranlib"

export CC="$WORK/cc"
export AR="$WORK/ar"
export RANLIB="$WORK/ranlib"
JOBS="$(nproc 2>/dev/null || echo 2)"
mkdir -p "$PREFIX/lib" "$PREFIX/include"

fetch_and_verify() {
  url="$1" out="$2" sha="$3"
  python3 - "$url" "$out" <<'PY'
import sys, urllib.request
urllib.request.urlretrieve(sys.argv[1], sys.argv[2])
PY
  printf '%s  %s\n' "$sha" "$out" | sha256sum -c -
}

# 1. zlib
fetch_and_verify "$ZLIB_URL" "$WORK/zlib.tar.gz" "$ZLIB_SHA"
tar -xzf "$WORK/zlib.tar.gz" -C "$WORK"
(
  cd "$WORK/zlib-${ZLIB_VER}"
  CFLAGS="-Os -ffunction-sections -fdata-sections" ./configure --prefix="$PREFIX" --static
  make -j"$JOBS" libz.a
  cp libz.a "$PREFIX/lib/"
  cp zlib.h zconf.h "$PREFIX/include/"
)

# 2. mbedTLS 3.6.5 LTS
fetch_and_verify "$MBED_URL" "$WORK/mbedtls.tar.bz2" "$MBED_SHA"
python3 - "$WORK/mbedtls.tar.bz2" "$WORK" <<'PY'
import sys, tarfile
with tarfile.open(sys.argv[1], "r:bz2") as tf:
    tf.extractall(sys.argv[2])
PY
(
  cd "$WORK/mbedtls-${MBED_VER}"
  case "$TARGET" in
    *windows*)
      # Windows uses native Win32 threads; avoid pthread dependency in mbedTLS.
      ;;
    *)
      python3 scripts/config.py set MBEDTLS_THREADING_C
      python3 scripts/config.py set MBEDTLS_THREADING_PTHREAD
      ;;
  esac
  make -j"$JOBS" lib CC="$CC" AR="$AR" CFLAGS="-Os -ffunction-sections -fdata-sections"
  cp -R include/mbedtls include/psa "$PREFIX/include/"
  cp library/libmbedtls.a library/libmbedx509.a library/libmbedcrypto.a "$PREFIX/lib/"
)

# 3. minimal static libcurl 8.12.1
fetch_and_verify "$CURL_URL" "$WORK/curl.tar.gz" "$CURL_SHA"
tar -xzf "$WORK/curl.tar.gz" -C "$WORK"
(
  cd "$WORK/curl-${CURL_VER}"
  case "$TARGET" in
    x86_64-windows-*)
      HOST_TRIPLET="x86_64-w64-mingw32"
      EXTRA_TLS="--with-ca-native"
      EXTRA_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lz -lws2_32 -lbcrypt -lcrypt32"
      ;;
    aarch64-macos*)
      HOST_TRIPLET="aarch64-apple-darwin"
      EXTRA_TLS="--with-ca-bundle=/etc/ssl/cert.pem"
      EXTRA_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lz -lpthread"
      ;;
    x86_64-macos*)
      HOST_TRIPLET="x86_64-apple-darwin"
      EXTRA_TLS="--with-ca-bundle=/etc/ssl/cert.pem"
      EXTRA_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lz -lpthread"
      ;;
    *)
      HOST_TRIPLET="$TARGET"
      EXTRA_TLS="--with-ca-bundle=/etc/ssl/certs/ca-certificates.crt --with-ca-path=/etc/ssl/certs"
      EXTRA_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -lz -lpthread"
      ;;
  esac
  CFLAGS="-Os -ffunction-sections -fdata-sections" \
  CPPFLAGS="-I$PREFIX/include" \
  LDFLAGS="-L$PREFIX/lib" \
  LIBS="$EXTRA_LIBS" \
  ./configure \
    --host="$HOST_TRIPLET" \
    --prefix="$PREFIX" \
    --disable-shared \
    --enable-static \
    --without-openssl \
    --with-mbedtls="$PREFIX" \
    $EXTRA_TLS \
    --with-zlib="$PREFIX" \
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
  make -C lib -j"$JOBS" install
  make -C include -j"$JOBS" install
)
echo "Cross-compiled static deps for $TARGET into $PREFIX"
