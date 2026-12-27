#!/bin/bash
# Add a program to the MyOS disk image as a desktop app. MyOS must be shut down.
#   tools/add_app.sh <program> [--name "My App"] [--window] [--network] [--folder /home/dir]
#                    [--glyph X] [--color "#RRGGBB"]
# The program is a static or musl Linux x86-64 ELF, a tools/myos-gcc program, or a #! script.
# It runs in a sandbox. See docs/apps.md.
set -euo pipefail
cd_root="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${MYOS_DISK:-$cd_root/disk.img}"
[ $# -ge 1 ] || { sed -n '2,7p' "$0"; exit 2; }
PROGRAM="$1"; shift
NAME="$(basename "$PROGRAM" .elf)"; TERMINAL=yes; NETWORK=no; FOLDER=""; GLYPH=""; COLOR=""
while [ $# -gt 0 ]; do
    case "$1" in
        --window) TERMINAL=no; shift; continue ;;
        --network) NETWORK=yes; shift; continue ;;
    esac
    [ $# -ge 2 ] || { echo "add_app: $1 needs a value" >&2; exit 2; }
    case "$1" in
        --name) NAME="$2" ;;
        --folder) FOLDER="$2" ;;
        --glyph) GLYPH="$2" ;;
        --color) COLOR="$2" ;;
        *) echo "add_app: unknown option $1" >&2; exit 2 ;;
    esac
    shift 2
done
for v in "$NAME" "$FOLDER" "$GLYPH" "$COLOR"; do
    case "$v" in *$'\n'*|*$'\r'*) echo "add_app: values must be a single line" >&2; exit 2 ;; esac
done
[ -f "$PROGRAM" ] || { echo "add_app: no such file: $PROGRAM" >&2; exit 1; }
[ -f "$IMAGE" ] || { echo "add_app: no disk image at $IMAGE" >&2; exit 1; }
MAGIC="$(head -c 4 "$PROGRAM" | od -An -tx1 | tr -d ' \n')"
case "$MAGIC" in 7f454c46|2321*) ;; *) echo "add_app: $PROGRAM is not an ELF program or #! script" >&2; exit 1 ;; esac
ID="$(printf '%s' "$NAME" | tr 'A-Z' 'a-z' | tr -cs 'a-z0-9' '-' | sed 's/^-*//; s/-*$//' | cut -c1-31)"
[ -n "$ID" ] || { echo "add_app: the name needs a letter or digit" >&2; exit 2; }
if mdir -b -i "$IMAGE" "::/usr/share/apps/$ID.app" >/dev/null 2>&1; then
    echo "add_app: '$ID' is a system app; choose another --name" >&2; exit 1
fi

MANIFEST="$(mktemp)"
trap 'rm -f "$MANIFEST"' EXIT
{
    echo "name=$NAME"
    echo "exec=/home/apps/$ID/program"
    echo "about=Added from $(basename "$PROGRAM")"
    echo "terminal=$TERMINAL"
    echo "network=$NETWORK"
    if [ -n "$FOLDER" ]; then echo "folder=$FOLDER"; fi
    if [ -n "$GLYPH" ]; then echo "glyph=$GLYPH"; fi
    if [ -n "$COLOR" ]; then echo "color=$COLOR"; fi
} > "$MANIFEST"
mmd -D s -i "$IMAGE" ::/home/apps >/dev/null 2>&1 || true
mmd -D s -i "$IMAGE" "::/home/apps/$ID" >/dev/null 2>&1 || true
mcopy -o -i "$IMAGE" "$PROGRAM" "::/home/apps/$ID/program"
mcopy -o -i "$IMAGE" "$MANIFEST" "::/home/apps/$ID.app"
echo "Added '$NAME' ($ID) to $IMAGE"
