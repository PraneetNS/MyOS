#!/usr/bin/env bash
# tools/toolchain/build_cpp.sh
# Reproducible static-musl C++17 cross toolchain (Bootlin GCC 13.3 + musl) and
# CPU-only llama.cpp (b5092) builder for MyOS (SSE2 + AVX2 variants + llama-myos worker).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="${MYOS_THIRDPARTY_DIR:-/opt/myos-thirdparty}"
SRC_DIR="$OUT_DIR/src"
REBUILD="${CPP_REBUILD:-0}"
JOBS="$(nproc 2>/dev/null || echo 4)"

BOOTLIN_VER="2024.05-1"
BOOTLIN_FILE="x86-64--musl--stable-${BOOTLIN_VER}.tar.xz"
BOOTLIN_URL="https://toolchains.bootlin.com/downloads/releases/toolchains/x86-64/tarballs/${BOOTLIN_FILE}"
BOOTLIN_SHA256="f3cf417d28e7df95bdab632ff837de66ac03145bd0e1dd78cc89aadfa6e31526"

LLAMA_TAG="b5092"
LLAMA_FILE="llama.cpp-${LLAMA_TAG}.tar.gz"
LLAMA_URL="https://github.com/ggml-org/llama.cpp/archive/refs/tags/${LLAMA_TAG}.tar.gz"
LLAMA_SHA256="d5a49636319a5399a53b2429f06cd6e28032da8af3531a52b8088e4f72dabbf9"

mkdir -p "$OUT_DIR" "$SRC_DIR" "$OUT_DIR/musl-cpp"

fetch_and_verify() {
    local fname="$1" url="$2" expected="$3"
    local path="$SRC_DIR/$fname"
    if [ ! -f "$path" ]; then
        echo "[cpp] Downloading $fname..."
        curl -fL --connect-timeout 20 --retry 3 -o "$path" "$url"
    fi
    local actual
    actual="$(sha256sum "$path" | awk '{print $1}')"
    if [ "$actual" != "$expected" ]; then
        echo "[cpp] ERROR: SHA-256 mismatch for $fname!" >&2
        echo "  expected: $expected" >&2
        echo "  actual:   $actual" >&2
        exit 1
    fi
    echo "[cpp] Verified $fname ($actual)"
}

fetch_and_verify "$BOOTLIN_FILE" "$BOOTLIN_URL" "$BOOTLIN_SHA256"
fetch_and_verify "$LLAMA_FILE" "$LLAMA_URL" "$LLAMA_SHA256"

CC="$OUT_DIR/musl-cpp/bin/x86_64-buildroot-linux-musl-gcc"
CXX="$OUT_DIR/musl-cpp/bin/x86_64-buildroot-linux-musl-g++"

if [ "$REBUILD" = "1" ] || [ ! -x "$CXX" ]; then
    echo "[cpp] Extracting Bootlin x86-64 musl C++ toolchain..."
    rm -rf "$OUT_DIR/musl-cpp" && mkdir -p "$OUT_DIR/musl-cpp"
    tar -xJf "$SRC_DIR/$BOOTLIN_FILE" -C "$OUT_DIR/musl-cpp" --strip-components=1
fi

# 1. C++ smoke test (std::thread, std::mutex, iostream, exceptions, RTTI, std::filesystem)
if [ "$REBUILD" = "1" ] || [ ! -x "$OUT_DIR/cpptest.elf" ] || [ "$REPO_ROOT/userland/cpptest.cpp" -nt "$OUT_DIR/cpptest.elf" ]; then
    echo "[cpp] Building userland/cpptest.cpp..."
    "$CXX" -std=c++17 -O2 -static -pthread "$REPO_ROOT/userland/cpptest.cpp" -o "$OUT_DIR/cpptest.elf"
    strip "$OUT_DIR/cpptest.elf"
fi

# 2. CPUID runtime dispatcher (llama-cli / llama-myos)
if [ "$REBUILD" = "1" ] || [ ! -x "$OUT_DIR/llama-dispatch.elf" ] || [ "$REPO_ROOT/userland/llama_dispatch.c" -nt "$OUT_DIR/llama-dispatch.elf" ]; then
    echo "[cpp] Building userland/llama_dispatch.c..."
    "$CC" -O2 -static "$REPO_ROOT/userland/llama_dispatch.c" -o "$OUT_DIR/llama-dispatch.elf"
    strip "$OUT_DIR/llama-dispatch.elf"
fi

# 3. llama.cpp b5092 static musl SSE2 + AVX2 variants
build_llama_variant() {
    local name="$1" cflags="$2" avx_flags="$3"
    if [ "$REBUILD" != "1" ] && [ -x "$OUT_DIR/llama-cli-${name}.elf" ] && [ -f "$OUT_DIR/llama-sdk-${name}/lib/libllama.a" ] && [ -f "$OUT_DIR/llama-sdk-${name}/include/json-schema-to-grammar.h" ]; then
        return 0
    fi
    local src="/tmp/myos_llama_src_$$"
    local bdir="/tmp/myos_llama_build_${name}_$$"
    rm -rf "$src" "$bdir" && mkdir -p "$src"
    tar -xzf "$SRC_DIR/$LLAMA_FILE" -C "$src" --strip-components=1
    echo "[llama] Configuring ${name}..."
    cmake -S "$src" -B "$bdir" \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER="$CC" \
        -DCMAKE_CXX_COMPILER="$CXX" \
        -DCMAKE_C_FLAGS="-static ${cflags}" \
        -DCMAKE_CXX_FLAGS="-static ${cflags}" \
        -DCMAKE_EXE_LINKER_FLAGS="-static" \
        -DBUILD_SHARED_LIBS=OFF \
        -DLLAMA_BUILD_TESTS=OFF \
        -DLLAMA_BUILD_EXAMPLES=ON \
        -DLLAMA_BUILD_SERVER=OFF \
        -DLLAMA_CURL=OFF \
        -DGGML_NATIVE=OFF \
        -DGGML_OPENMP=OFF \
        -DGGML_LLAMAFILE=OFF \
        ${avx_flags} >/dev/null
    echo "[llama] Building llama-cli (${name}) with -j${JOBS}..."
    cmake --build "$bdir" --target llama-cli -j"$JOBS"
    cp "$bdir/bin/llama-cli" "$OUT_DIR/llama-cli-${name}.elf"
    strip "$OUT_DIR/llama-cli-${name}.elf"
    mkdir -p "$OUT_DIR/llama-sdk-${name}/lib" "$OUT_DIR/llama-sdk-${name}/include"
    cp -f "$src/include/"*.h "$OUT_DIR/llama-sdk-${name}/include/"
    cp -f "$src/ggml/include/"*.h "$OUT_DIR/llama-sdk-${name}/include/"
    cp -f "$src/common/json-schema-to-grammar.h" "$OUT_DIR/llama-sdk-${name}/include/"
    cp -f "$src/common/json.hpp" "$OUT_DIR/llama-sdk-${name}/include/"
    find "$bdir" -name "lib*.a" -exec cp -f {} "$OUT_DIR/llama-sdk-${name}/lib/" \;
    rm -rf "$src" "$bdir"
}

build_llama_variant "sse2" "-O3 -march=x86-64 -msse2 -mno-avx -mno-avx2 -mno-fma -mno-f16c" \
    "-DGGML_AVX=OFF -DGGML_AVX2=OFF -DGGML_FMA=OFF -DGGML_F16C=OFF -DGGML_AVX512=OFF"

build_llama_variant "avx2" "-O3 -march=x86-64 -mavx -mavx2 -mfma -mf16c" \
    "-DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON -DGGML_AVX512=OFF"

# 4. llama-myos persistent worker (SSE2 + AVX2)
for v in sse2 avx2; do
    SDK="$OUT_DIR/llama-sdk-${v}"
    TARGET="$OUT_DIR/llama-myos-${v}.elf"
    if [ "$REBUILD" = "1" ] || [ ! -x "$TARGET" ] || [ "$REPO_ROOT/userland/llama_myos.cpp" -nt "$TARGET" ]; then
        echo "[llama] Building llama-myos-${v}.elf..."
        if [ "$v" = "avx2" ]; then
            AFLAGS='-O3 -march=x86-64 -mavx -mavx2 -mfma -mf16c -DLLAMA_VARIANT_NAME="avx2"'
        else
            AFLAGS='-O3 -march=x86-64 -msse2 -mno-avx -mno-avx2 -mno-fma -mno-f16c -DLLAMA_VARIANT_NAME="sse2"'
        fi
        "$CXX" -std=c++17 -static -pthread $AFLAGS -I"$SDK/include" \
            "$REPO_ROOT/userland/llama_myos.cpp" \
            "$SDK/lib/libcommon.a" "$SDK/lib/libllama.a" "$SDK/lib/libggml.a" "$SDK/lib/libggml-cpu.a" "$SDK/lib/libggml-base.a" \
            -lm -lpthread -o "$TARGET"
        strip "$TARGET"
    fi
done

echo "=== MyOS C++ & llama.cpp Artifacts Ready ==="
ls -lh "$OUT_DIR/cpptest.elf" "$OUT_DIR/llama-dispatch.elf" \
       "$OUT_DIR/llama-cli-sse2.elf" "$OUT_DIR/llama-cli-avx2.elf" \
       "$OUT_DIR/llama-myos-sse2.elf" "$OUT_DIR/llama-myos-avx2.elf"
