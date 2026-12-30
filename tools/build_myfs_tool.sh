#!/bin/bash
# The myfs program (userland/myfs.c) for this machine. Usage: build_myfs_tool.sh OUTPUT
set -e
cd "$(dirname "$0")/.."
gcc -D_GNU_SOURCE -DMYFS_HOST -std=gnu11 -O2 -Wall -Wextra userland/myfs.c src/myfs/*.c -o "$1"
