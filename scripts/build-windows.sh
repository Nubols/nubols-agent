#!/usr/bin/env bash
# Cross-builds nubols.exe for x86_64 Windows with Zig, from Linux or WSL.
# The libraries it links are built once, in NUBOLS_WINDOWS_DEPS.
set -euo pipefail
cd "$(dirname -- "${BASH_SOURCE[0]}")/.."
export PATH="$PATH:$HOME/.local/bin:$HOME/.local/zig"
target=x86_64-windows-gnu
deps="${NUBOLS_WINDOWS_DEPS:-$HOME/.cache/nubols-win-deps}"
command -v zig >/dev/null || { echo 'Zig is required: https://ziglang.org/download/' >&2; exit 1; }
[[ -f "$deps/lib/libcurl.a" ]] || sh scripts/build-cross-deps.sh "$target" "$deps"
exec make -j"${JOBS:-$(nproc)}" nubols.exe PLATFORM=windows OBJ_DIR=obj-win \
  CXX="zig c++ -target $target" CC="zig cc -target $target" CURL_PREFIX="$deps" MBEDTLS_PREFIX="$deps"
