#!/bin/bash
set -e
export PATH="$HOME/.local/bin:$PATH"
cd "$(dirname "$0")/.."

IMAGE_FINAL="disk.img"
IMAGE="/tmp/myos_disk_build_$$.img"
trap 'rm -f "$IMAGE"' EXIT
DISK_SIZE_MB="${DISK_SIZE_MB:-256}"
echo "Creating ${DISK_SIZE_MB}MB disk image..."
rm -f "$IMAGE" "$IMAGE_FINAL"
dd if=/dev/zero of="$IMAGE" bs=1M count="$DISK_SIZE_MB" status=none

echo "Formatting disk image with FAT16..."
mkfs.fat -F 16 -n "MYOS" "$IMAGE"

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
mmd -i "$IMAGE" "::/etc/net-secrets.d" || true
mmd -i "$IMAGE" "::/var" || true
mmd -i "$IMAGE" "::/var/mem" || true
mmd -i "$IMAGE" "::/var/index" || true
mmd -i "$IMAGE" "::/var/log" || true
mmd -i "$IMAGE" "::/var/lib" || true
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
fi

if [ -f "userland/data/keymaps/us.map" ]; then
    echo "Copying US keymap..."
    mcopy -i "$IMAGE" userland/data/keymaps/us.map "::/usr/share/keymaps/us.map"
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

cp "$IMAGE" "$IMAGE_FINAL"
rm -f "$IMAGE"
echo "Disk image built successfully:"
mdir -i "$IMAGE_FINAL" :: | tail -n 15
