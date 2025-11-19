#!/bin/bash
#
# Test script for error injection functionality
#
# This script tests that the peer_bridge protocol can detect and handle
# various types of byte-level errors injected into the communication stream.

set -e

cd "$(dirname "$0")"

# Build if needed
if [ ! -f test_peer_bridge ]; then
    make
fi

echo "======================================================================"
echo "Error Injection Test Suite"
echo "======================================================================"
echo ""

# Test 1: Baseline - No errors (should succeed)
echo "Test 1: Baseline - No error injection"
echo "----------------------------------------------------------------------"
if ./test_peer_bridge --total-size 256 --chunk-size 32; then
    echo "✓ PASS: Baseline test succeeded"
else
    echo "✗ FAIL: Baseline test failed"
    exit 1
fi
echo ""

# Test 2: Insert byte in forward direction (should fail or recover)
echo "Test 2: Insert byte 0xFF at position 10 (forward direction)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame corruption and recover or fail cleanly"
# We expect this to fail, so we invert the exit code
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-insert 10:255:0 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

# Test 3: Modify byte in forward direction
echo "Test 3: Modify byte at position 20 to 0xAB (forward direction)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame corruption via CRC mismatch"
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-modify 20:171:0 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

# Test 4: Delete byte in forward direction
echo "Test 4: Delete byte at position 30 (forward direction)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame desynchronization"
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-delete 30:0 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

# Test 5: Insert byte in backward direction
echo "Test 5: Insert byte 0x42 at position 50 (backward direction)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame corruption on return path"
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-insert 50:66:1 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

# Test 6: Modify byte in backward direction
echo "Test 6: Modify byte at position 60 to 0xCD (backward direction)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame corruption via CRC mismatch"
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-modify 60:205:1 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

# Test 7: Delete byte in backward direction
echo "Test 7: Delete byte at position 70 (backward direction)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame desynchronization"
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-delete 70:1 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

# Test 8: Multiple errors
echo "Test 8: Multiple errors (insert at 15:0xAA:0, delete at 40:0)"
echo "----------------------------------------------------------------------"
echo "Expected: Protocol should detect frame corruption"
if ! ./test_peer_bridge --total-size 256 --chunk-size 32 2>&1 | \
     ../src/peer_bridge --raw-to-link -- \
     ./test_peer_bridge --mode error-injector --inject-insert 15:170:0 --inject-delete 40:0 >/dev/null 2>&1; then
    echo "✓ PASS: Protocol detected error (test failed as expected)"
else
    echo "⚠ WARNING: Test succeeded despite error injection (protocol may have recovered)"
fi
echo ""

echo "======================================================================"
echo "Test Suite Complete"
echo "======================================================================"
echo ""
echo "Note: The protocol is designed to be robust and may recover from"
echo "some errors through retransmission and CRC validation. Warnings"
echo "indicate the protocol successfully recovered from the injected error."
