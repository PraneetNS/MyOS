#!/bin/bash
set -e
export PATH="$HOME/.local/bin:$PATH"
cd "$(dirname "$0")/.."

IMAGE_FINAL="disk.img"
IMAGE="/tmp/myos_disk_build_$$.img"
trap 'rm -f "$IMAGE"' EXIT
MYOS_FS="${MYOS_FS:-fat32}"
if [ -z "${DISK_SIZE_MB:-}" ]; then
    if [ "$MYOS_FS" = "fat16" ]; then
        DISK_SIZE_MB=256
    else
        DISK_SIZE_MB=4096
    fi
fi
echo "Creating ${DISK_SIZE_MB}MB sparse disk image (fs=${MYOS_FS})..."
rm -f "$IMAGE" "$IMAGE_FINAL"
truncate -s "${DISK_SIZE_MB}M" "$IMAGE"

if [ "$MYOS_FS" = "fat16" ]; then
    echo "Formatting disk image with FAT16..."
    mkfs.fat -F 16 -n "MYOS" "$IMAGE"
elif [ "$MYOS_FS" = "fat32" ]; then
    CLUSTER_SECTORS="${MYOS_CLUSTER_SECTORS:-8}"
    echo "Formatting disk image with FAT32 (${CLUSTER_SECTORS} sectors/cluster)..."
    mkfs.fat -F 32 -s "$CLUSTER_SECTORS" -n "MYOS" "$IMAGE"
else
    echo "ERROR: Unsupported MYOS_FS='$MYOS_FS' (expected fat32 or fat16)" >&2
    exit 1
fi

echo "Creating /bin, /tmp, /dev, /etc, /proc, and /home directories..."
mmd -i "$IMAGE" "::/bin"
mmd -i "$IMAGE" "::/tmp"
mmd -i "$IMAGE" "::/dev"
mmd -i "$IMAGE" "::/etc"
mmd -i "$IMAGE" "::/proc"
mmd -i "$IMAGE" "::/home"
mmd -i "$IMAGE" "::/home/out" || true
mmd -i "$IMAGE" "::/sbin" || true
mmd -i "$IMAGE" "::/dev/shm" || true
mmd -i "$IMAGE" "::/run" || true
mmd -i "$IMAGE" "::/share" || true
mmd -i "$IMAGE" "::/share/fonts" || true
mmd -i "$IMAGE" "::/usr" || true
mmd -i "$IMAGE" "::/usr/share" || true
mmd -i "$IMAGE" "::/usr/share/keymaps" || true

mmd -i "$IMAGE" "::/etc/myos" || true
mmd -i "$IMAGE" "::/etc/ssl" || true
mmd -i "$IMAGE" "::/etc/ssl/certs" || true
if [ -f "/etc/ssl/certs/ca-certificates.crt" ]; then
    echo "Installing Mozilla CA bundle (/etc/ssl/certs/ca-bundle.crt)..."
    mcopy -o -i "$IMAGE" /etc/ssl/certs/ca-certificates.crt "::/etc/ssl/certs/ca-bundle.crt"
fi
mmd -i "$IMAGE" "::/etc/mpkg" || true
mmd -i "$IMAGE" "::/etc/mpkg/keys" || true
mmd -i "$IMAGE" "::/usr/bin" || true
mmd -i "$IMAGE" "::/etc/net-secrets.d" || true
mmd -i "$IMAGE" "::/var" || true
mmd -i "$IMAGE" "::/var/cache" || true
mmd -i "$IMAGE" "::/var/cache/mpkg" || true
mmd -i "$IMAGE" "::/var/cache/mpkg/repo" || true
mmd -i "$IMAGE" "::/var/mem" || true
mmd -i "$IMAGE" "::/var/index" || true
mmd -i "$IMAGE" "::/var/log" || true
mmd -i "$IMAGE" "::/var/lib" || true
mmd -i "$IMAGE" "::/var/lib/mpkg" || true
mmd -i "$IMAGE" "::/var/lib/undo" || true
mmd -i "$IMAGE" "::/var/lib/agentd" || true
mmd -i "$IMAGE" "::/var/models" || true
mmd -i "$IMAGE" "::/home/agents" || true
mmd -i "$IMAGE" "::/etc/models.d" || true
if [ -d "userland/data/models.d" ]; then
    echo "Copying /etc/models.d/*.conf..."
    for f in userland/data/models.d/*.conf; do
        if [ -f "$f" ]; then
            mcopy -o -i "$IMAGE" "$f" "::/etc/models.d/$(basename "$f")"
        fi
    done
fi
mmd -i "$IMAGE" "::/share/docs" || true

echo "Installing /etc/memory.conf, /etc/index.conf and sample docs..."
cat << 'EOF' > /tmp/myos_memory_conf
# /etc/memory.conf - shared memory namespaces
# shared:<name> read=<principals,*> write=<principals>
shared:team read=* write=organizer,termhelp
EOF
mcopy -o -i "$IMAGE" /tmp/myos_memory_conf "::/etc/memory.conf"
printf "/home\n/share/docs\n" > /tmp/myos_index_conf
mcopy -o -i "$IMAGE" /tmp/myos_index_conf "::/etc/index.conf"
printf "MyOS semantic index sample: the quarterly budget report lives in the finance folder.\n" > /tmp/myos_sample_doc
mcopy -o -i "$IMAGE" /tmp/myos_sample_doc "::/share/docs/sample.txt"
rm -f /tmp/myos_memory_conf /tmp/myos_index_conf /tmp/myos_sample_doc

echo "Setting /etc/timezone to 330..."
printf "330\n" > /tmp/myos_timezone
mcopy -i "$IMAGE" /tmp/myos_timezone "::/etc/timezone"
rm -f /tmp/myos_timezone

echo "Setting up /etc/init.conf..."
cat << 'EOF' > /tmp/myos_init_conf
# /etc/init.conf - MyOS init configuration
respawn /dev/null /bin/intentd.elf
respawn /dev/null /bin/modeld.elf
respawn /dev/null /bin/uibridge.elf
respawn /dev/null /bin/memd.elf
respawn /dev/null /bin/indexd.elf
respawn /dev/null /bin/netd.elf
respawn /dev/null /bin/agentd.elf --daemon
respawn /dev/null /bin/skilld.elf
respawn /dev/console /bin/sh.elf
EOF
mcopy -i "$IMAGE" /tmp/myos_init_conf "::/etc/init.conf"
rm -f /tmp/myos_init_conf

if [ -f "userland/data/netd.conf" ]; then
    echo "Copying /etc/netd.conf..."
    mcopy -o -i "$IMAGE" userland/data/netd.conf "::/etc/netd.conf"
fi

if [ -d "userland/data/net-secrets.d" ]; then
    echo "Copying /etc/net-secrets.d/*.conf..."
    for f in userland/data/net-secrets.d/*.conf; do
        if [ -f "$f" ]; then
            mcopy -o -i "$IMAGE" "$f" "::/etc/net-secrets.d/$(basename "$f")"
        fi
    done
fi

if [ -f "build/ssl/test_ca.crt" ]; then
    echo "Installing SSL CA anchors..."
    mcopy -o -i "$IMAGE" build/ssl/test_ca.crt "::/etc/ssl/anchors.pem"
fi

echo "Generating random seed..."
dd if=/dev/urandom of=/tmp/myos_random_seed bs=32 count=1 status=none
mcopy -o -i "$IMAGE" /tmp/myos_random_seed "::/var/lib/random-seed"
rm -f /tmp/myos_random_seed

mmd -i "$IMAGE" "::/etc/agents.d" || true
if [ -d "userland/data/agents.d" ]; then
    echo "Copying /etc/agents.d/*.conf..."
    for f in userland/data/agents.d/*.conf; do
        if [ -f "$f" ]; then
            mcopy -o -i "$IMAGE" "$f" "::/etc/agents.d/$(basename "$f")"
        fi
    done
fi

if [ -f "userland/data/desktop.conf" ]; then
    echo "Copying /etc/myos/desktop.conf..."
    mcopy -i "$IMAGE" userland/data/desktop.conf "::/etc/myos/desktop.conf"
fi

echo "Building userland..."
bash userland/build.sh

if [ -f isodir/boot/myos.bin ] && command -v grub-mkimage >/dev/null 2>&1 && [ -f /usr/lib/grub/i386-pc/boot.img ]; then
    echo "Kernel and boot loader for myos-install (/boot)..."
    BOOTDIR="$(mktemp -d)"
    bash tools/build_boot.sh "$BOOTDIR"
    mmd -i "$IMAGE" "::/boot" || true
    mcopy -o -i "$IMAGE" "$BOOTDIR"/* "::/boot/"
    rm -rf "$BOOTDIR"
fi

echo "Copying userland executables..."
for elf in userland/*.elf; do
    if [ -f "$elf" ]; then
        name=$(basename "$elf")
        base="${name%.elf}"
        mcopy -o -i "$IMAGE" "$elf" "::/$name"
        mcopy -o -i "$IMAGE" "$elf" "::/bin/$name"
        if [ "$base" != "$name" ]; then
            mcopy -o -i "$IMAGE" "$elf" "::/$base"
            mcopy -o -i "$IMAGE" "$elf" "::/bin/$base"
        fi
    fi
done

if [ -f "userland/init.elf" ]; then
    mcopy -o -i "$IMAGE" userland/init.elf "::/sbin/init"
    mcopy -o -i "$IMAGE" userland/init.elf "::/bin/init"
fi

if [ -f "userland/busybox.elf" ]; then
    mcopy -o -i "$IMAGE" userland/busybox.elf "::/bin/ash"
    mcopy -o -i "$IMAGE" userland/busybox.elf "::/bin/sh"

    # Make every BusyBox command available. /bin comes first on PATH, so MyOS tools keep their names.
    if command -v musl-gcc >/dev/null 2>&1; then
        BBDIR="$(mktemp -d)"
        musl-gcc -static -Os -s tools/bbwrap.c -o "$BBDIR/wrap"
        mkdir "$BBDIR/bin"
        for cmd in $(userland/busybox.elf --list); do
            case "$cmd" in sh|ash|hush|busybox|init|linuxrc|halt|poweroff|reboot|'['*) continue ;; esac
            cp "$BBDIR/wrap" "$BBDIR/bin/$cmd"
        done
        mcopy -o -i "$IMAGE" "$BBDIR"/bin/* "::/usr/bin/"
        echo "Installed $(ls "$BBDIR/bin" | wc -l) BusyBox commands in /usr/bin"
        rm -rf "$BBDIR"
    fi
fi

if [ -f "userland/micropython.elf" ]; then
    mcopy -o -i "$IMAGE" userland/micropython.elf "::/bin/python"
    mcopy -o -i "$IMAGE" userland/micropython.elf "::/python"
fi

echo "Installing dynamic musl loader (/lib/ld-musl-x86_64.so.1), busybox_dyn, hello_dyn, and test .so libs..."
mmd -i "$IMAGE" "::/lib" || true
if [ -f "/usr/lib/x86_64-linux-musl/libc.so" ]; then
    mcopy -o -i "$IMAGE" /usr/lib/x86_64-linux-musl/libc.so "::/lib/ld-musl-x86_64.so.1"
    mcopy -o -i "$IMAGE" /usr/lib/x86_64-linux-musl/libc.so "::/lib/libc.so"
fi
if [ -f "/root/bb/busybox-dyn/busybox" ]; then
    mcopy -o -i "$IMAGE" /root/bb/busybox-dyn/busybox "::/bin/busybox_dyn"
fi
if command -v musl-gcc >/dev/null 2>&1; then
    cat << 'EOF' > /tmp/myos_hello_dyn.c
#include <stdio.h>
int main(void) {
    printf("HELLO_DYN_OK\n");
    return 0;
}
EOF
    musl-gcc -O2 -fPIE -pie -Wl,-z,relro,-z,now /tmp/myos_hello_dyn.c -o /tmp/myos_hello_dyn
    mcopy -o -i "$IMAGE" /tmp/myos_hello_dyn "::/bin/hello_dyn"

    cat << 'EOF' > /tmp/myos_libhello.c
int myos_dyn_add(int a, int b) { return a + b; }
EOF
    musl-gcc -O2 -shared -fPIC -Wl,-z,relro,-z,now /tmp/myos_libhello.c -o /tmp/myos_libhello.so
    mcopy -o -i "$IMAGE" /tmp/myos_libhello.so "::/lib/libhello.so"

    cat << 'EOF' > /tmp/myos_preload_marker.c
#include <unistd.h>
__attribute__((constructor))
static void preload_ctor(void) {
    const char msg[] = "PRELOAD_MARKER_TRIGGERED\n";
    write(1, msg, sizeof(msg) - 1);
}
int preload_sym(void) { return 42; }
EOF
    musl-gcc -O2 -shared -fPIC -Wl,-z,relro,-z,now /tmp/myos_preload_marker.c -o /tmp/myos_preload_marker.so
    mcopy -o -i "$IMAGE" /tmp/myos_preload_marker.so "::/lib/libpreload_marker.so"
    rm -f /tmp/myos_hello_dyn.c /tmp/myos_hello_dyn /tmp/myos_libhello.c /tmp/myos_libhello.so /tmp/myos_preload_marker.c /tmp/myos_preload_marker.so
fi

if [ -f "tools/hello.c" ]; then
    mcopy -o -i "$IMAGE" tools/hello.c "::/hello.c"
    mcopy -o -i "$IMAGE" tools/hello.c "::/home/hello.c"
fi

echo "Installing TCC toolchain and musl headers/libs on disk..."
mmd -i "$IMAGE" "::/usr/lib" || true
mmd -i "$IMAGE" "::/usr/lib/tcc" || true
mmd -i "$IMAGE" "::/usr/lib/tcc/include" || true
mmd -i "$IMAGE" "::/usr/include" || true
mmd -i "$IMAGE" "::/usr/include/bits" || true
mmd -i "$IMAGE" "::/usr/include/sys" || true

if [ -f "/root/tinycc/libtcc1.a" ]; then
    mcopy -o -i "$IMAGE" /root/tinycc/libtcc1.a "::/usr/lib/tcc/libtcc1.a"
    mcopy -o -i "$IMAGE" /root/tinycc/libtcc1.a "::/usr/lib/libtcc1.a"
    mmd -D s -i "$IMAGE" "::/lib" || true
    mcopy -o -i "$IMAGE" /root/tinycc/libtcc1.a "::/lib/libtcc1.a"
fi
if [ -d "/root/tinycc/include" ]; then
    for f in /root/tinycc/include/*.h; do
        [ -f "$f" ] && mcopy -o -i "$IMAGE" "$f" "::/usr/lib/tcc/include/$(basename "$f")"
    done
fi
if [ -f "/usr/lib/x86_64-linux-musl/libc.a" ]; then
    mcopy -o -i "$IMAGE" /usr/lib/x86_64-linux-musl/libc.a "::/usr/lib/libc.a"
    mcopy -o -i "$IMAGE" /usr/lib/x86_64-linux-musl/crt1.o "::/usr/lib/crt1.o"
    mcopy -o -i "$IMAGE" /usr/lib/x86_64-linux-musl/crti.o "::/usr/lib/crti.o"
    mcopy -o -i "$IMAGE" /usr/lib/x86_64-linux-musl/crtn.o "::/usr/lib/crtn.o"
fi
if [ -d "/usr/include/x86_64-linux-musl" ]; then
    for f in /usr/include/x86_64-linux-musl/*.h; do
        [ -f "$f" ] && mcopy -o -i "$IMAGE" "$f" "::/usr/include/$(basename "$f")"
    done
    for f in /usr/include/x86_64-linux-musl/bits/*.h; do
        [ -f "$f" ] && mcopy -o -i "$IMAGE" "$f" "::/usr/include/bits/$(basename "$f")"
    done
    for f in /usr/include/x86_64-linux-musl/sys/*.h; do
        [ -f "$f" ] && mcopy -o -i "$IMAGE" "$f" "::/usr/include/sys/$(basename "$f")"
    done
fi

echo "Copying data files..."
if [ ! -f "tools/stories.bin" ] || [ ! -f "tools/tokenizer.bin" ]; then
    python3 tools/create_tiny_checkpoint.py tools/stories.bin tools/tokenizer.bin
fi
mcopy -i "$IMAGE" tools/stories.bin "::/share/stories.bin"
mcopy -i "$IMAGE" tools/tokenizer.bin "::/share/tokenizer.bin"

if [ -f "tools/hello.txt" ]; then
    mcopy -i "$IMAGE" tools/hello.txt "::/hello.txt"
fi

if [ -f "userland/demo.lua" ]; then
    mcopy -i "$IMAGE" userland/demo.lua "::/home/demo.lua"
fi

if [ -f "userland/lua/agent.lua" ]; then
    mcopy -i "$IMAGE" userland/lua/agent.lua "::/home/agent.lua"
    mcopy -i "$IMAGE" userland/lua/agent.lua "::/share/agent.lua"
fi

if [ -f "userland/alloc.lua" ]; then
    mcopy -i "$IMAGE" userland/alloc.lua "::/home/alloc.lua"
fi

if [ -f "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf" ]; then
    echo "Copying DejaVuSans font..."
    mcopy -i "$IMAGE" /usr/share/fonts/truetype/dejavu/DejaVuSans.ttf "::/share/fonts/dejavu.ttf"
    if [ -f "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf" ]; then
        mcopy -i "$IMAGE" /usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf "::/share/fonts/dejavu-bold.ttf"
    fi
fi

echo "Installing app manifests..."
mmd -i "$IMAGE" "::/usr/share/apps" || true
mmd -i "$IMAGE" "::/home/apps" || true
for f in userland/data/apps/*.app; do
    mcopy -o -i "$IMAGE" "$f" "::/usr/share/apps/$(basename "$f")"
done

if [ -f "userland/data/keymaps/us.map" ]; then
    echo "Copying US keymap..."
    mcopy -i "$IMAGE" userland/data/keymaps/us.map "::/usr/share/keymaps/us.map"
fi

printf '127.0.0.1\tlocalhost\n::1\t\tlocalhost\n' > /tmp/myos_hosts
mcopy -o -i "$IMAGE" /tmp/myos_hosts "::/etc/hosts"
rm -f /tmp/myos_hosts
printf '[core]\n\tpager = cat\n' > /tmp/myos_gitconfig
mcopy -o -i "$IMAGE" /tmp/myos_gitconfig "::/etc/gitconfig"
rm -f /tmp/myos_gitconfig

STAGEC_DIR="${MYOS_THIRDPARTY_DIR:-/opt/myos-thirdparty}"
if [ "${MYOS_INCLUDE_STAGEC:-1}" = "1" ] && [ -d "$STAGEC_DIR" ]; then
    echo "Installing Stage C real software tools from $STAGEC_DIR..."
    for pair in \
        "python3.elf::/bin/python3" \
        "gotest.elf::/bin/gotest.elf" \
        "rusttest.elf::/bin/rusttest.elf" \
        "sqlite3.elf::/bin/sqlite3" \
        "git.elf::/bin/git" \
        "make.elf::/bin/make" \
        "jq.elf::/bin/jq" \
        "cpptest.elf::/bin/cpptest" \
        "llama-dispatch.elf::/bin/llama-cli" \
        "llama-dispatch.elf::/bin/llama-myos" \
        "llama-cli-sse2.elf::/bin/llama-cli-sse2" \
        "llama-cli-avx2.elf::/bin/llama-cli-avx2" \
        "llama-myos-sse2.elf::/bin/llama-myos-sse2" \
        "llama-myos-avx2.elf::/bin/llama-myos-avx2" \
        "openssl.elf::/bin/openssl" \
        "ssltest.elf::/bin/ssltest" \
        "mpkg.elf::/bin/mpkg" \
        "python312.zip::/usr/lib/python312.zip"; do
        src="$STAGEC_DIR/${pair%%::*}"
        dst="::${pair#*::}"
        if [ -f "$src" ]; then
            mcopy -o -i "$IMAGE" "$src" "$dst"
        fi
    done

    if [ -d "$STAGEC_DIR/py312_home/lib/python3.12" ]; then
        mdir -i "$IMAGE" "::/usr/lib/python3.12" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/usr/lib/python3.12" < /dev/null
        mdir -i "$IMAGE" "::/usr/lib/python3.12/lib-dynload" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/usr/lib/python3.12/lib-dynload" < /dev/null
        [ -f "$STAGEC_DIR/py312_home/lib/python3.12/os.py" ] && mcopy -o -i "$IMAGE" "$STAGEC_DIR/py312_home/lib/python3.12/os.py" "::/usr/lib/python3.12/os.py"
        if [ -d "$STAGEC_DIR/py312_home/lib/python3.12/test" ]; then
            mcopy -o -s -i "$IMAGE" "$STAGEC_DIR/py312_home/lib/python3.12/test" "::/usr/lib/python3.12/"
        fi
    fi

    if [ -f "tools/stagec/run_cpython_subset.py" ]; then
        mcopy -o -i "$IMAGE" "tools/stagec/run_cpython_subset.py" "::/usr/lib/python3.12/run_cpython_subset.py"
    fi

    if [ -d "tools/stagec/cproj" ]; then
        mdir -i "$IMAGE" "::/home/cproj" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/home/cproj" < /dev/null
        mcopy -o -i "$IMAGE" tools/stagec/cproj/* "::/home/cproj/"
    fi

    mdir -i "$IMAGE" "::/home/data" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/home/data" < /dev/null
    mdir -i "$IMAGE" "::/home/out" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/home/out" < /dev/null
    printf 'item,qty,price\nGPU-A100,4,12500\nSwitch-100G,8,3200\nNVMe-Rack,12,1850\n' > /tmp/myos_sales.csv
    mcopy -o -i "$IMAGE" /tmp/myos_sales.csv "::/home/data/sales.csv"
    rm -f /tmp/myos_sales.csv

    TCC_SRC_DIR="/root/tinycc"
    [ -d "$STAGEC_DIR/tinycc" ] && TCC_SRC_DIR="$STAGEC_DIR/tinycc"
    if [ -f "$TCC_SRC_DIR/tcc.c" ] && [ -f "$TCC_SRC_DIR/config.h" ]; then
        mdir -i "$IMAGE" "::/usr/src" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/usr/src" < /dev/null
        mdir -i "$IMAGE" "::/usr/src/tcc" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/usr/src/tcc" < /dev/null
        mdir -i "$IMAGE" "::/usr/src/tcc/include" >/dev/null 2>&1 || mmd -i "$IMAGE" "::/usr/src/tcc/include" < /dev/null
        for tf in tcc.c libtcc.c tccpp.c tccgen.c tccasm.c tccelf.c tccrun.c tccdbg.c tcctools.c \
                  x86_64-gen.c x86_64-link.c i386-asm.c tcccoff.c tccmacho.c tccpe.c \
                  tcc.h libtcc.h config.h tcctok.h i386-tok.h elf.h dwarf.h stab.h stab.def tcclib.h coff.h \
                  i386-asm.h x86_64-asm.h tccdefs_.h il-opcodes.h; do
            [ -f "$TCC_SRC_DIR/$tf" ] && mcopy -o -i "$IMAGE" "$TCC_SRC_DIR/$tf" "::/usr/src/tcc/$tf"
        done
        if [ -d "$TCC_SRC_DIR/include" ]; then
            for ih in "$TCC_SRC_DIR/include"/*.h; do
                [ -f "$ih" ] && mcopy -o -i "$IMAGE" "$ih" "::/usr/src/tcc/include/$(basename "$ih")"
            done
        fi
    fi
    if [ -d "$STAGEC_DIR/mpkg-repo" ]; then
        echo "Installing signed mpkg repository & Ed25519 public key..."
        [ -f "$STAGEC_DIR/mpkg-repo/repo.pub" ] && mcopy -o -i "$IMAGE" "$STAGEC_DIR/mpkg-repo/repo.pub" "::/etc/mpkg/keys/repo.pub"
        for rf in "$STAGEC_DIR/mpkg-repo"/*; do
            [ -f "$rf" ] && mcopy -o -i "$IMAGE" "$rf" "::/var/cache/mpkg/repo/$(basename "$rf")"
        done
    fi
fi

python3 -c "
import struct
w, h = 128, 128
row_padded = (w * 3 + 3) & ~3
img_size = row_padded * h
file_size = 54 + img_size
header = struct.pack('<2sIHHI', b'BM', file_size, 0, 0, 54)
dib = struct.pack('<IIIHHIIIIII', 40, w, h, 1, 24, 0, img_size, 2835, 2835, 0, 0)
pixels = bytearray(img_size)
for y in range(h):
    row_offset = (h - 1 - y) * row_padded
    for x in range(w):
        b = int(255 * x / w)
        g = int(255 * y / h)
        r = int(255 * (w - x) / w)
        pixels[row_offset + x*3 : row_offset + x*3 + 3] = bytes([b, g, r])
with open('/tmp/sample.bmp', 'wb') as f:
    f.write(header + dib + pixels)
"
mcopy -i "$IMAGE" /tmp/sample.bmp "::/share/sample.bmp"
rm -f /tmp/sample.bmp

echo "Hello from FAT16 on MyOS!" > /tmp/fat_hello.txt
mcopy -i "$IMAGE" /tmp/fat_hello.txt "::/fat.txt"
rm -f /tmp/fat_hello.txt

python3 -c "print('LARGE_FILE_START_' + 'X'*4000 + '_LARGE_FILE_END')" > /tmp/large.txt
mcopy -i "$IMAGE" /tmp/large.txt "::/large.txt"
rm -f /tmp/large.txt

python3 -c "import sys; sys.stdout.write('A'*70000)" > /tmp/big.txt
mcopy -i "$IMAGE" /tmp/big.txt "::/big.txt"
mcopy -i "$IMAGE" /tmp/big.txt "::/big"
rm -f /tmp/big.txt

cp --sparse=always "$IMAGE" "$IMAGE_FINAL"
rm -f "$IMAGE"
echo "Disk image built successfully (fs=${MYOS_FS}, logical=${DISK_SIZE_MB}MB, on-disk=$(du -h "$IMAGE_FINAL" | cut -f1)):"
mdir -i "$IMAGE_FINAL" :: | tail -n 15
