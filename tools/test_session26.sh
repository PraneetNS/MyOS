#!/bin/bash
set -e
cd "$(dirname "$0")/.."

echo "=========================================================="
echo "[TEST] Session 26: Stage C Real Software & Agent Sandboxes"
echo "=========================================================="

python3 tools/test_session26.py

echo "=========================================================="
echo "ALL SESSION 26 TESTS PASSED SUCCESSFULLY!"
echo "=========================================================="
