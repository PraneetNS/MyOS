#!/bin/bash
# Build fshost with sanitizers. Usage: build.sh OUTPUT
set -e
cd "$(dirname "$0")/../.."
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
FLAGS="-g -O1 -std=gnu11 -Wall -Wextra -fno-strict-aliasing -fno-builtin -Isrc -Itools/fshost -fsanitize=address,undefined -fno-sanitize-recover=all"
LIST= DECL= OBJ=
for fs in iso9660 squashfs exfat minix cramfs; do
    [ -f src/fs/$fs.c ] || continue
    # The section of the FILESYSTEM macro has no meaning here, so give out the static object
    name=$(sed -n 's/^FILESYSTEM(\(.*\));.*/\1/p' src/fs/$fs.c)
    printf '#include "%s/src/fs/%s.c"\nfilesystem_t* const get_%s = &%s;\n' "$PWD" $fs $fs $name > $TMP/$fs.c
    DECL="$DECL extern filesystem_t* const get_$fs;"
    LIST="$LIST g_filesystems[n++] = get_$fs;"
    OBJ="$OBJ $TMP/$fs.c"
done
printf '#include "host.h"\nfilesystem_t* g_filesystems[16];\n%s\n__attribute__((constructor)) static void fill(void) { int n = 0; %s }\n' "$DECL" "$LIST" > $TMP/list.c
EXTRA=
[ -f src/fs/inflate.c ] && EXTRA="$EXTRA src/fs/inflate.c"
[ -f src/fs/overlay.c ] && EXTRA="$EXTRA src/fs/overlay.c"
[ -f tools/fshost/model.c ] && EXTRA="$EXTRA tools/fshost/model.c"
gcc $FLAGS -o "$1" $OBJ $TMP/list.c src/sha256.c $EXTRA tools/fshost/host.c
