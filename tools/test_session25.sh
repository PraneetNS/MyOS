#!/bin/bash
set -e
cd "$(dirname "$0")/.."

echo "=========================================================="
echo "[TEST] Session 25: virtio-blk, virtio-net & Stage B Suite"
echo "=========================================================="

python3 tools/test_session25.py

echo "=========================================================="
echo "ALL SESSION 25 TESTS PASSED SUCCESSFULLY!"
echo "=========================================================="
