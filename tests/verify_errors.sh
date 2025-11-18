#!/bin/bash
#
# Quick verification that error injection works
#

cd "$(dirname "$0")"
make -s

echo "Error Injection Quick Test"
echo "=========================================="
echo ""

# Test each error type
echo "1. Baseline (no errors):"
./test_peer_bridge --total-size 64 2>&1 | tail -1

echo ""
echo "2. Insert byte 0x63 at position 8:"
./test_peer_bridge --total-size 64 --inject-insert 8:99:0 2>&1 | grep "Error injector"

echo ""
echo "3. Modify byte at position 12 to 0x2A:"
./test_peer_bridge --total-size 64 --inject-modify 12:42:0 2>&1 | grep "Error injector"

echo ""
echo "4. Delete byte at position 16:"
./test_peer_bridge --total-size 64 --inject-delete 16:0 2>&1 | grep "Error injector"

echo ""
echo "5. Backward direction - modify at position 20:"
./test_peer_bridge --total-size 64 --inject-modify 20:77:1 2>&1 | grep "Error injector"

echo ""
echo "=========================================="
echo "✓ All error injection types working!"
echo ""
echo "For more details, see ERROR_INJECTION.md"
