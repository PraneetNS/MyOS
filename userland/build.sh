#!/bin/bash
# Builds every userland/*.c program using tools/myos-gcc and Newlib libc.
set -e
cd "$(dirname "$0")"

MYOS_GCC="../tools/myos-gcc"
if [ -z "$MYOS_PREFIX" ]; then
    if [ -d "/root/opt/myos-cross" ]; then
        PREFIX="/root/opt/myos-cross"
    else
        PREFIX="$HOME/opt/myos-cross"
    fi
else
    PREFIX="$MYOS_PREFIX"
fi
STRIP="$PREFIX/bin/x86_64-elf-strip"

if [ -x "$PREFIX/bin/x86_64-elf-gcc" ]; then
    make -C ../libmyos all
    make -C libjson all
    make -C libintent all
    make -C libtls all
    make -C llm all
    make -C libgfx all
    make -C libwin all
    make -C libui all
fi

for src in *.c; do
    name="${src%.c}"
    if [ "$name" = "myfs" ]; then # together with the core that the kernel uses
        if [ -x "$PREFIX/bin/x86_64-elf-gcc" ] && { [ ! -f myfs.elf ] || [ -n "$(find myfs.c ../src/myfs ../libmyos/libmyos.a -newer myfs.elf)" ]; }; then
            "$MYOS_GCC" -O2 -DMYFS_HOST myfs.c ../src/myfs/*.c -o myfs.elf
            echo "Built userland/myfs.elf"
        fi
        continue
    fi
    if [ "$name" = "myos-install" ]; then
        if command -v musl-gcc >/dev/null 2>&1 && { [ ! -f "$name.elf" ] || [ -n "$(find "$src" ../src/myfs -newer "$name.elf")" ]; }; then
            musl-gcc -static -O2 -D_GNU_SOURCE -DMYFS_HOST "$src" ../src/myfs/*.c -o "$name.elf"
            echo "Built userland/$name.elf (musl-gcc -static)"
        fi
        continue
    fi
    if [ "$name" = "mpkg" ] || [ "$name" = "ssltest" ] || [ "$name" = "llama_dispatch" ]; then
        continue
    fi
    if [ "$name" = "musltest" ] || [ "$name" = "threadtest" ] || [ "$name" = "epolltest" ] || [ "$name" = "limittest" ] || [ "$name" = "leak_stageb" ] || [ "$name" = "dyn_sandbox_test" ] || [ "$name" = "bugfix_regress" ] || [ "$name" = "unint_test" ] || [ "$name" = "scallow_test" ] || [ "$name" = "fat32test" ] || [ "$name" = "modelctl" ] || [ "$name" = "xsavetest" ] || [ "$name" = "membudgettest" ] || [ "$name" = "clocktest" ] || [ "$name" = "cachetest" ] || [ "$name" = "maptest" ]; then
        if [ ! -f "$name.elf" ] || [ "$src" -nt "$name.elf" ] || [ "../libmyos/include/agent.h" -nt "$name.elf" ]; then
            if command -v musl-gcc >/dev/null 2>&1; then
                musl-gcc -static -O2 -pthread "$src" -o "$name.elf"
                echo "Built userland/$name.elf (musl-gcc -static)"
            fi
        fi
        continue
    fi
    if [ "$name" = "dynsandbox" ]; then
        if [ ! -f "$name.elf" ] || [ "$src" -nt "$name.elf" ]; then
            if command -v musl-gcc >/dev/null 2>&1; then
                musl-gcc -O2 -fPIE -pie -Wl,-z,relro,-z,now "$src" -ldl -o "$name.elf"
                echo "Built userland/$name.elf (musl-gcc dynamic PIE RELRO+NOW)"
            fi
        fi
        continue
    fi
    if [ ! -f "$name.elf" ] || [ "$src" -nt "$name.elf" ] || [ "../libmyos/include/agent.h" -nt "$name.elf" ] || [ "../libmyos/libmyos.a" -nt "$name.elf" ] || [ "../libmyos/crt0.o" -nt "$name.elf" ] || [ "libintent/libintent.a" -nt "$name.elf" ] || [ "libtls/libtls.a" -nt "$name.elf" ] || [ "llm/libllm.a" -nt "$name.elf" ] || [ "libui/libui.a" -nt "$name.elf" ]; then
        if [ -x "$PREFIX/bin/x86_64-elf-gcc" ]; then
            "$MYOS_GCC" -O2 "$src" -o "$name.elf"
            echo "Built userland/$name.elf"
        elif [ ! -f "$name.elf" ]; then
            echo "Error: $PREFIX/bin/x86_64-elf-gcc not found and $name.elf does not exist" >&2
            exit 1
        fi
    fi
done

if [ -f "kilo.elf" ]; then
    cp kilo.elf edit.elf
fi

# Build Lua if present
if [ -d "lua/src" ] && [ -x "$PREFIX/bin/x86_64-elf-gcc" ]; then
    make -C lua/src posix CC="../../../tools/myos-gcc" AR="$PREFIX/bin/x86_64-elf-ar rcu" RANLIB="$PREFIX/bin/x86_64-elf-ranlib"
    cp lua/src/lua lua.elf
    cp lua/src/luac luac.elf
fi

# Strip all ELFs to minimize disk footprint
for elf in *.elf; do
    if [ -f "$elf" ] && [ -x "$STRIP" ]; then
        "$STRIP" -s "$elf" || true
    fi
done
