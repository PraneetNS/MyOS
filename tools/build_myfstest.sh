#!/bin/bash
# Build the tests of the MyFS core. Usage: build_myfstest.sh OUTPUT [fast]
set -e
cd "$(dirname "$0")/.."
OUT=$1; TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
FLAGS="-g -O2 -fsanitize=address,undefined -fno-sanitize-recover=all"
[ "$2" = fast ] && FLAGS="-g -O2"
for f in src/myfs/*.c; do gcc -DMYFS_HOST -std=gnu11 -Wall -Wextra -Werror $FLAGS -c "$f" -o "$TMP/$(basename "$f").o" & done
g++ -std=c++17 -Wall -Wextra $FLAGS -c tools/myfstest.cpp -o "$TMP/test.o" &
for j in $(jobs -p); do wait "$j"; done
g++ $FLAGS -o "$OUT" "$TMP"/*.o
