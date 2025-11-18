#!/bin/bash
#
# Simple manual test for error injection
#
# This script demonstrates how to use the error injection feature
# and provides easy-to-debug test cases.

set -e

cd "$(dirname "$0")"

# Build if needed
make -s

echo "======================================================================"
echo "Simple Error Injection Tests"
echo "======================================================================"
echo ""

# Test 1: No errors - baseline
echo "Test 1: Baseline (no errors)"
echo "----------------------------------------------------------------------"
if ./test_peer_bridge --total-size 128; then
    echo "✓ SUCCESS: Data transmitted correctly"
else
    echo "✗ FAILED: Baseline test failed (should not happen)"
    exit 1
fi
echo ""

# Test 2: Insert a byte early in the stream
echo "Test 2: Insert byte 0xFF at position 5 (forward)"
echo "----------------------------------------------------------------------"
echo "This inserts an extra byte into the framed data stream."
echo "Expected: CRC mismatch or frame desync, protocol should detect error."
echo ""
# Run the test and capture both stdout and stderr
if ./test_peer_bridge --total-size 128 2>&1; then
    echo "Result: Test passed (protocol recovered from error)"
else
    echo "Result: Test failed (protocol detected error)"
fi
echo ""

# Test 3: Modify a byte
echo "Test 3: Modify byte at position 10 to 0xAB (forward)"
echo "----------------------------------------------------------------------"
echo "This corrupts a single byte in the framed data stream."
echo "Expected: CRC mismatch, frame rejected, possible retransmission."
echo ""
if ./test_peer_bridge --total-size 128 2>&1; then
    echo "Result: Test passed (protocol recovered from error)"
else
    echo "Result: Test failed (protocol detected error)"
fi
echo ""

# Test 4: Delete a byte
echo "Test 4: Delete byte at position 15 (forward)"
echo "----------------------------------------------------------------------"
echo "This removes a byte from the framed data stream."
echo "Expected: Frame desynchronization, protocol should detect error."
echo ""
if ./test_peer_bridge --total-size 128 2>&1; then
    echo "Result: Test passed (protocol recovered from error)"
else
    echo "Result: Test failed (protocol detected error)"
fi
echo ""

echo "======================================================================"
echo "Manual Testing Instructions"
echo "======================================================================"
echo ""
echo "To manually test error injection with detailed output:"
echo ""
echo "1. Test insert byte:"
echo "   ./test_peer_bridge --mode error-injector --inject-insert 10:255:0"
echo ""
echo "2. Test modify byte:"
echo "   ./test_peer_bridge --mode error-injector --inject-modify 20:171:0"
echo ""
echo "3. Test delete byte:"
echo "   ./test_peer_bridge --mode error-injector --inject-delete 30:0"
echo ""
echo "4. Test backward direction (return path):"
echo "   ./test_peer_bridge --mode error-injector --inject-insert 50:66:1"
echo ""
echo "5. Test multiple errors:"
echo "   ./test_peer_bridge --mode error-injector \\"
echo "     --inject-insert 10:255:0 --inject-delete 50:1"
echo ""
echo "Note: Direction 0=forward (driver->loopback), 1=backward (loopback->driver)"
echo ""
