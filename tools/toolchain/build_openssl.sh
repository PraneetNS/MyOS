#!/usr/bin/env bash
# tools/toolchain/build_openssl.sh
# Reproducible static-musl OpenSSL 3.4.0 builder for MyOS (libssl.a, libcrypto.a, openssl CLI).
set -euo pipefail

OUT_DIR="${MYOS_THIRDPARTY_DIR:-/opt/myos-thirdparty}"
SRC_DIR="$OUT_DIR/src"
SSL_DIR="$OUT_DIR/openssl-musl"
REBUILD="${OPENSSL_REBUILD:-0}"
JOBS="$(nproc 2>/dev/null || echo 4)"

OPENSSL_VER="3.4.0"
OPENSSL_FILE="openssl-${OPENSSL_VER}.tar.gz"
OPENSSL_URL="https://github.com/openssl/openssl/releases/download/openssl-${OPENSSL_VER}/${OPENSSL_FILE}"
OPENSSL_SHA256="e15dda82fe2fe8139dc2ac21a36d4ca01d5313c75f99f46c4e8a27709b7294bf"

mkdir -p "$OUT_DIR" "$SRC_DIR"

if [ ! -f "$SRC_DIR/$OPENSSL_FILE" ]; then
    echo "[openssl] Downloading $OPENSSL_FILE..."
    curl -fL --connect-timeout 20 --retry 3 -o "$SRC_DIR/$OPENSSL_FILE" "$OPENSSL_URL"
fi

actual="$(sha256sum "$SRC_DIR/$OPENSSL_FILE" | awk '{print $1}')"
if [ "$actual" != "$OPENSSL_SHA256" ]; then
    echo "[openssl] ERROR: SHA-256 mismatch!" >&2
    echo "  expected: $OPENSSL_SHA256" >&2
    echo "  actual:   $actual" >&2
    exit 1
fi
echo "[openssl] Verified $OPENSSL_FILE ($actual)"

CC="${OUT_DIR}/musl-cpp/bin/x86_64-buildroot-linux-musl-gcc"
if [ ! -x "$CC" ]; then
    CC="musl-gcc"
fi

if [ "$REBUILD" = "1" ] || [ ! -f "$SSL_DIR/lib64/libcrypto.a" ] && [ ! -f "$SSL_DIR/lib/libcrypto.a" ]; then
    BDIR="/tmp/myos_openssl_build_$$"
    rm -rf "$BDIR" "$SSL_DIR" && mkdir -p "$BDIR"
    tar -xzf "$SRC_DIR/$OPENSSL_FILE" -C "$BDIR" --strip-components=1
    (
        cd "$BDIR"
        CC="$CC" ./Configure linux-x86_64 \
            --prefix="$SSL_DIR" \
            --openssldir=/etc/ssl \
            --libdir=lib \
            no-shared no-dso no-tests no-async no-docs no-legacy \
            -static -O2
        make -j"$JOBS" build_libs apps/openssl
        make install_sw >/dev/null
        cp apps/openssl "$OUT_DIR/openssl.elf"
        strip "$OUT_DIR/openssl.elf"
    )
    rm -rf "$BDIR"
fi

echo "=== OpenSSL 3.4.0 Static Musl Ready ==="
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DEPS_DIR="$OUT_DIR/musl-deps"

# Build ssltest.elf and mpkg.elf statically against OpenSSL 3.4.0 + zlib
if [ -f "$REPO_ROOT/userland/ssltest.c" ]; then
    "$CC" -O2 -static -I"$SSL_DIR/include" "$REPO_ROOT/userland/ssltest.c" \
        "$SSL_DIR/lib/libssl.a" "$SSL_DIR/lib/libcrypto.a" -lpthread -o "$OUT_DIR/ssltest.elf"
    strip "$OUT_DIR/ssltest.elf"
fi
if [ -f "$REPO_ROOT/userland/mpkg.c" ] && [ -f "$DEPS_DIR/lib/libz.a" ]; then
    "$CC" -O2 -static -I"$SSL_DIR/include" -I"$DEPS_DIR/include" "$REPO_ROOT/userland/mpkg.c" \
        "$SSL_DIR/lib/libssl.a" "$SSL_DIR/lib/libcrypto.a" "$DEPS_DIR/lib/libz.a" -lpthread -o "$OUT_DIR/mpkg.elf"
    strip "$OUT_DIR/mpkg.elf"
fi

ls -lh "$OUT_DIR/openssl.elf" "$OUT_DIR/ssltest.elf" "$OUT_DIR/mpkg.elf" "$SSL_DIR/lib/libcrypto.a" "$SSL_DIR/lib/libssl.a"
file "$OUT_DIR/openssl.elf" "$OUT_DIR/mpkg.elf"
