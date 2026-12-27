#!/bin/bash
# Boot the MyOS desktop in a window. Set ANTHROPIC_API_KEY, or OPENAI_BASE_URL and
# OPENAI_MODEL, to connect a model; the key stays in the bridge on this computer.
set -e
cd "$(dirname "$0")/.."
PORT="${MYOS_BRIDGE_PORT:-4445}"
ARGS=(-m "${MYOS_MEM:-1024}" -vga std -cdrom myos-desktop.iso -boot d
      -drive "if=none,id=d0,file=${MYOS_DISK:-disk.img},format=raw" -device virtio-blk-pci,drive=d0
      -netdev user,id=n0 -device virtio-net-pci,netdev=n0 -serial stdio)
[ -r /dev/kvm ] && [ -w /dev/kvm ] && ARGS+=(-enable-kvm -cpu host)

BACKEND=""
if [ -n "${ANTHROPIC_API_KEY:-}${ANTHROPIC_AUTH_TOKEN:-}" ]; then BACKEND=anthropic
elif [ -n "${OPENAI_BASE_URL:-}${OPENAI_API_KEY:-}" ]; then BACKEND=openai_compat
fi
if [ -n "$BACKEND" ]; then
    python3 tools/hostbridge.py --port "$PORT" --backend "$BACKEND" > hostbridge.log 2>&1 &
    BRIDGE=$!
    trap 'kill "$BRIDGE" 2>/dev/null' EXIT
    python3 tools/vm_expect.py --wait-port "127.0.0.1:$PORT"
    ARGS+=(-serial "tcp:127.0.0.1:$PORT")
    echo "Model bridge: $BACKEND (log in hostbridge.log)"
else
    echo "No model configured. The desktop works, the assistant will say how to connect one."
fi
qemu-system-x86_64 "${ARGS[@]}"
