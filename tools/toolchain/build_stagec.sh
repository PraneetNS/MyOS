#!/usr/bin/env bash
# tools/toolchain/build_stagec.sh
# Reproducible static-musl Stage C software builder for MyOS.
# Downloads pinned upstream tarballs, verifies SHA-256 checksums, builds static
# musl binaries + curated CPython 3.12 stdlib/test package under /opt/myos-thirdparty.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="${MYOS_THIRDPARTY_DIR:-/opt/myos-thirdparty}"
SRC_DIR="$OUT_DIR/src"
DEPS_DIR="$OUT_DIR/musl-deps"
REBUILD="${STAGE_C_REBUILD:-0}"
JOBS="$(nproc 2>/dev/null || echo 4)"

PYTHON_VER="3.12.8"
PYTHON_URL="https://www.python.org/ftp/python/${PYTHON_VER}/Python-${PYTHON_VER}.tgz"
PYTHON_SHA256="5978435c479a376648cb02854df3b892ace9ed7d32b1fead652712bee9d03a45"

ZLIB_VER="1.3.1"
ZLIB_URL="https://zlib.net/fossils/zlib-${ZLIB_VER}.tar.gz"
ZLIB_SHA256="9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23"

SQLITE_VER="3470200"
SQLITE_URL="https://www.sqlite.org/2024/sqlite-autoconf-${SQLITE_VER}.tar.gz"
SQLITE_SHA256="f1b2ee412c28d7472bc95ba996368d6f0cdcf00362affdadb27ed286c179540b"

MAKE_VER="4.4.1"
MAKE_URL="https://ftpmirror.gnu.org/gnu/make/make-${MAKE_VER}.tar.gz"
MAKE_FALLBACK_URL="https://ftp.gnu.org/gnu/make/make-${MAKE_VER}.tar.gz"
MAKE_SHA256="dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3"

JQ_VER="1.7.1"
JQ_URL="https://github.com/jqlang/jq/releases/download/jq-${JQ_VER}/jq-${JQ_VER}.tar.gz"
JQ_SHA256="478c9ca129fd2e3443fe27314b455e211e0d8c60bc8ff7df703873deeee580c2"

GIT_VER="2.47.1"
GIT_URL="https://mirrors.edge.kernel.org/pub/software/scm/git/git-${GIT_VER}.tar.xz"
GIT_SHA256="f3d8f9bb23ae392374e91cd9d395970dabc5b9c5ee72f39884613cd84a6ed310"

GO_VER="1.23.6"
GO_URL="https://go.dev/dl/go${GO_VER}.linux-amd64.tar.gz"
RUST_VER="1.83.0"

mkdir -p "$OUT_DIR" "$SRC_DIR" "$DEPS_DIR/include" "$DEPS_DIR/lib"

fetch_and_verify() {
    local fname="$1" url="$2" expected="$3" fallback="${4:-}"
    local path="$SRC_DIR/$fname"
    if [ ! -f "$path" ]; then
        echo "[stagec] Downloading $fname..."
        if ! curl -fL --connect-timeout 20 --retry 3 -o "$path" "$url"; then
            if [ -n "$fallback" ]; then
                curl -fL --connect-timeout 20 --retry 3 -o "$path" "$fallback"
            else
                exit 1
            fi
        fi
    fi
    local actual
    actual="$(sha256sum "$path" | awk '{print $1}')"
    if [ "$actual" != "$expected" ]; then
        echo "[stagec] ERROR: SHA-256 mismatch for $fname!"
        echo "  expected: $expected"
        echo "  actual:   $actual"
        exit 1
    fi
    echo "[stagec] Verified $fname ($actual)"
}

echo "=== MyOS Stage C Toolchain & Userland Build ==="
fetch_and_verify "zlib-${ZLIB_VER}.tar.gz" "$ZLIB_URL" "$ZLIB_SHA256"
fetch_and_verify "sqlite-autoconf-${SQLITE_VER}.tar.gz" "$SQLITE_URL" "$SQLITE_SHA256"
fetch_and_verify "Python-${PYTHON_VER}.tgz" "$PYTHON_URL" "$PYTHON_SHA256"
fetch_and_verify "make-${MAKE_VER}.tar.gz" "$MAKE_URL" "$MAKE_SHA256" "$MAKE_FALLBACK_URL"
fetch_and_verify "jq-${JQ_VER}.tar.gz" "$JQ_URL" "$JQ_SHA256"
fetch_and_verify "git-${GIT_VER}.tar.xz" "$GIT_URL" "$GIT_SHA256"

BUILD_TMP="/tmp/myos_stagec_build"
mkdir -p "$BUILD_TMP"

# 1. zlib (static musl dependency for CPython & Git)
if [ "$REBUILD" = "1" ] || [ ! -f "$DEPS_DIR/lib/libz.a" ]; then
    rm -rf "$BUILD_TMP/zlib" && mkdir -p "$BUILD_TMP/zlib"
    tar -xzf "$SRC_DIR/zlib-${ZLIB_VER}.tar.gz" -C "$BUILD_TMP/zlib" --strip-components=1
    (
        cd "$BUILD_TMP/zlib"
        CC=musl-gcc CFLAGS="-static -O2 -std=gnu11" ./configure --prefix="$DEPS_DIR" --static
        make -j"$JOBS" install
    )
fi

# 2. SQLite 3.47.2 CLI + static libsqlite3.a
if [ "$REBUILD" = "1" ] || [ ! -f "$OUT_DIR/sqlite3.elf" ] || [ ! -f "$DEPS_DIR/lib/libsqlite3.a" ]; then
    rm -rf "$BUILD_TMP/sqlite" && mkdir -p "$BUILD_TMP/sqlite"
    tar -xzf "$SRC_DIR/sqlite-autoconf-${SQLITE_VER}.tar.gz" -C "$BUILD_TMP/sqlite" --strip-components=1
    (
        cd "$BUILD_TMP/sqlite"
        CC=musl-gcc CFLAGS="-static -O2 -std=gnu11" LDFLAGS="-static" \
            ./configure --prefix="$DEPS_DIR" --disable-shared --enable-static
        make -j"$JOBS"
        make install
        cp sqlite3 "$OUT_DIR/sqlite3.elf"
        strip "$OUT_DIR/sqlite3.elf"
    )
fi

# 3. GNU Make 4.4.1 (static musl)
if [ "$REBUILD" = "1" ] || [ ! -f "$OUT_DIR/make.elf" ]; then
    rm -rf "$BUILD_TMP/make" && mkdir -p "$BUILD_TMP/make"
    tar -xzf "$SRC_DIR/make-${MAKE_VER}.tar.gz" -C "$BUILD_TMP/make" --strip-components=1
    (
        cd "$BUILD_TMP/make"
        CC=musl-gcc CFLAGS="-static -O2 -std=gnu11" LDFLAGS="-static" \
            ./configure --prefix=/usr --disable-nls --without-guile
        make -j"$JOBS"
        cp make "$OUT_DIR/make.elf"
        strip "$OUT_DIR/make.elf"
    )
fi

# 4. jq 1.7.1 (static musl, no oniguruma)
if [ "$REBUILD" = "1" ] || [ ! -f "$OUT_DIR/jq.elf" ]; then
    rm -rf "$BUILD_TMP/jq" && mkdir -p "$BUILD_TMP/jq"
    tar -xzf "$SRC_DIR/jq-${JQ_VER}.tar.gz" -C "$BUILD_TMP/jq" --strip-components=1
    (
        cd "$BUILD_TMP/jq"
        CC=musl-gcc CFLAGS="-static -O2 -std=gnu11" LDFLAGS="-static" \
            ./configure --prefix=/usr --disable-shared --enable-static --disable-maintainer-mode --with-oniguruma=no
        make -j"$JOBS" LDFLAGS="-static -all-static"
        cp jq "$OUT_DIR/jq.elf"
        strip "$OUT_DIR/jq.elf"
    )
fi

# 5. Git 2.47.1 (static musl; single binary + minimal templates)
if [ "$REBUILD" = "1" ] || [ ! -f "$OUT_DIR/git.elf" ]; then
    rm -rf "$BUILD_TMP/git" && mkdir -p "$BUILD_TMP/git"
    tar -xJf "$SRC_DIR/git-${GIT_VER}.tar.xz" -C "$BUILD_TMP/git" --strip-components=1
    (
        cd "$BUILD_TMP/git"
        make -j"$JOBS" CC=musl-gcc \
            CFLAGS="-static -O2 -std=gnu11 -I$DEPS_DIR/include" \
            LDFLAGS="-static -L$DEPS_DIR/lib" \
            ETC_GITCONFIG=/etc/gitconfig \
            NO_CURL=1 NO_OPENSSL=1 NO_EXPAT=1 NO_TCLTK=1 NO_GETTEXT=1 \
            NO_ICONV=1 NO_REGEX=NeedsStartEnd NO_PERL=1 NO_PYTHON=1 git
        cp git "$OUT_DIR/git.elf"
        strip "$OUT_DIR/git.elf"
    )
fi

# 6. CPython 3.12.8 (static musl with threading & static sqlite3/zlib/crypto builtins)
if [ "$REBUILD" = "1" ] || [ ! -f "$OUT_DIR/python3.elf" ] || [ ! -f "$OUT_DIR/python312.zip" ]; then
    rm -rf "$BUILD_TMP/cpython" && mkdir -p "$BUILD_TMP/cpython"
    tar -xzf "$SRC_DIR/Python-${PYTHON_VER}.tgz" -C "$BUILD_TMP/cpython" --strip-components=1
    (
        cd "$BUILD_TMP/cpython"
        # musl-gcc wraps host gcc whose --print-multiarch leaks x86_64-linux-gnu while triplet is x86_64-linux-musl
        sed -i 's/--print-multiarch/--print-nonexistent/g' configure
        CC=musl-gcc \
        CFLAGS="-O2 -I$DEPS_DIR/include" \
        CPPFLAGS="-I$DEPS_DIR/include" \
        LDFLAGS="-static -L$DEPS_DIR/lib" \
        ac_cv_file__dev_ptmx=yes ac_cv_file__dev_ptc=no \
        ./configure --prefix=/usr --disable-shared \
            --without-ensurepip --with-system-expat=no --with-system-libmpdec=no \
            --disable-test-modules
        sed -e 's/^\*shared\*/\*static\*/g' \
            -e 's/^audioop /#audioop /' \
            -e 's/^_codecs_cn /#_codecs_cn /' \
            -e 's/^_codecs_hk /#_codecs_hk /' \
            -e 's/^_codecs_iso2022 /#_codecs_iso2022 /' \
            -e 's/^_codecs_jp /#_codecs_jp /' \
            -e 's/^_codecs_kr /#_codecs_kr /' \
            -e 's/^_codecs_tw /#_codecs_tw /' \
            -e 's/^ossaudiodev /#ossaudiodev /' \
            -e 's/^spwd /#spwd /' \
            -e 's/^xxlimited /#xxlimited /' \
            -e 's/^xxlimited_35 /#xxlimited_35 /' \
            -e 's/^_ctypes /#_ctypes /' \
            Modules/Setup.stdlib > Modules/Setup.local
        make -j"$JOBS"
        make install DESTDIR="$OUT_DIR/cpython"
        cp python "$OUT_DIR/python3.elf"
        strip "$OUT_DIR/python3.elf"
        (
            cd "$OUT_DIR/cpython/usr/lib/python3.12"
            zip -qr "$OUT_DIR/python312.zip" . \
                -x "test/*" "idlelib/*" "tkinter/*" "turtledemo/*" "ensurepip/*" \
                "pydoc_data/*" "lib2to3/*" "__pycache__/*" "*/*/__pycache__/*"
        )
    )
fi

# 7. Curated CPython 3.12 test subset + minimal py312_home layout
if [ "$REBUILD" = "1" ] || [ ! -d "$OUT_DIR/py312_home/lib/python3.12/test" ]; then
    rm -rf "$OUT_DIR/py312_home"
    mkdir -p "$OUT_DIR/py312_home/lib/python3.12/lib-dynload"
    cp "$OUT_DIR/python312.zip" "$OUT_DIR/py312_home/lib/python312.zip"
    if [ -f "$OUT_DIR/cpython/usr/lib/python3.12/os.py" ]; then
        cp "$OUT_DIR/cpython/usr/lib/python3.12/os.py" "$OUT_DIR/py312_home/lib/python3.12/os.py"
    else
        tar -xzf "$SRC_DIR/Python-${PYTHON_VER}.tgz" -C "$OUT_DIR/py312_home/lib/python3.12/" --strip-components=2 "Python-${PYTHON_VER}/Lib/os.py"
    fi
    tar -xzf "$SRC_DIR/Python-${PYTHON_VER}.tgz" -C "$OUT_DIR/py312_home/lib/python3.12/" --strip-components=2 \
        "Python-${PYTHON_VER}/Lib/test/__init__.py" \
        "Python-${PYTHON_VER}/Lib/test/__main__.py" \
        "Python-${PYTHON_VER}/Lib/test/support" \
        "Python-${PYTHON_VER}/Lib/test/libregrtest" \
        "Python-${PYTHON_VER}/Lib/test/subprocessdata" \
        "Python-${PYTHON_VER}/Lib/test/math_testcases.txt" \
        "Python-${PYTHON_VER}/Lib/test/cmath_testcases.txt" \
        "Python-${PYTHON_VER}/Lib/test/ieee754.txt" \
        "Python-${PYTHON_VER}/Lib/test/lock_tests.py" \
        "Python-${PYTHON_VER}/Lib/test/re_tests.py" \
        "Python-${PYTHON_VER}/Lib/test/tf_inherit_check.py" \
        "Python-${PYTHON_VER}/Lib/test/mapping_tests.py" \
        "Python-${PYTHON_VER}/Lib/test/seq_tests.py" \
        "Python-${PYTHON_VER}/Lib/test/string_tests.py" \
        "Python-${PYTHON_VER}/Lib/test/test_iter.py" \
        "Python-${PYTHON_VER}/Lib/test/test_json" \
        "Python-${PYTHON_VER}/Lib/test/test_re.py" \
        "Python-${PYTHON_VER}/Lib/test/test_math.py" \
        "Python-${PYTHON_VER}/Lib/test/test_struct.py" \
        "Python-${PYTHON_VER}/Lib/test/test_hashlib.py" \
        "Python-${PYTHON_VER}/Lib/test/test_itertools.py" \
        "Python-${PYTHON_VER}/Lib/test/test_collections.py" \
        "Python-${PYTHON_VER}/Lib/test/test_threading.py" \
        "Python-${PYTHON_VER}/Lib/test/test_subprocess.py" \
        "Python-${PYTHON_VER}/Lib/test/test_socket.py" \
        "Python-${PYTHON_VER}/Lib/test/test_tempfile.py" \
        "Python-${PYTHON_VER}/Lib/test/test_sqlite3" \
        "Python-${PYTHON_VER}/Lib/test/test_os.py"
fi

# 8. Go 1.23.6 static CGO_ENABLED=0 linux/amd64 binaries
GO_BIN="$OUT_DIR/go/bin/go"
if [ ! -x "$GO_BIN" ]; then
    echo "[stagec] Installing pinned Go ${GO_VER}..."
    curl -fL --connect-timeout 20 --retry 3 -o "$SRC_DIR/go${GO_VER}.linux-amd64.tar.gz" "$GO_URL"
    rm -rf "$OUT_DIR/go"
    tar -C "$OUT_DIR" -xzf "$SRC_DIR/go${GO_VER}.linux-amd64.tar.gz"
fi
(
    cd "$REPO_ROOT/tools/stagec/go"
    CGO_ENABLED=0 GOOS=linux GOARCH=amd64 "$GO_BIN" build -o "$OUT_DIR/gotest.elf" .
    strip "$OUT_DIR/gotest.elf" || true
)

# 9. Rust 1.83.0 static x86_64-unknown-linux-musl binary
export PATH="$HOME/.cargo/bin:$PATH"
if ! command -v rustc >/dev/null 2>&1; then
    curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y --default-toolchain "$RUST_VER" --profile minimal
    export PATH="$HOME/.cargo/bin:$PATH"
fi
rustup target add x86_64-unknown-linux-musl >/dev/null 2>&1 || true
(
    cd "$REPO_ROOT/tools/stagec/rust"
    cargo build --release --target x86_64-unknown-linux-musl
    cp target/x86_64-unknown-linux-musl/release/rusttest "$OUT_DIR/rusttest.elf"
    strip "$OUT_DIR/rusttest.elf" || true
)

echo "[stagec] Built Stage C artifacts:"
ls -lh "$OUT_DIR"/{python3.elf,python312.zip,gotest.elf,rusttest.elf,sqlite3.elf,git.elf,make.elf,jq.elf}
