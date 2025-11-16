#!/bin/bash
#
# run_tests.sh - Comprehensive test suite for peer_bridge
#
# This script runs test_peer_bridge with various parameters to validate
# the framing protocol under different conditions.

set -e

# Change to the directory where the script is located
cd "$(dirname "$0")"

# Colors for output
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
NC='\033[0m' # No Color

# Test counters
TESTS_RUN=0
TESTS_PASSED=0
TESTS_FAILED=0

# Function to run a single test
run_test() {
    local total_size=$1
    local chunk_size=$2
    local description=$3

    TESTS_RUN=$((TESTS_RUN + 1))

    echo -e "${YELLOW}Test $TESTS_RUN:${NC} $description"
    echo "  Parameters: total_size=$total_size, chunk_size=$chunk_size"

    if timeout 10 ./test_peer_bridge --total-size "$total_size" --chunk-size "$chunk_size" > /dev/null 2>&1; then
        echo -e "  ${GREEN}✓ PASSED${NC}"
        TESTS_PASSED=$((TESTS_PASSED + 1))
        return 0
    else
        echo -e "  ${RED}✗ FAILED${NC}"
        TESTS_FAILED=$((TESTS_FAILED + 1))
        return 1
    fi
}

echo "========================================"
echo "  peer_bridge Comprehensive Test Suite"
echo "========================================"
echo ""

# Sanity checks
echo "=== SANITY CHECKS ==="
echo ""

run_test 1 1 "Minimal test: 1 byte total, 1 byte chunks"
run_test 64 64 "Small test: 64 bytes total, 64 byte chunks"
run_test 1024 64 "Default test: 1024 bytes total, 64 byte chunks"
run_test 4096 256 "Medium test: 4KB total, 256 byte chunks"
run_test 10240 1020 "Large test: 10KB total, max payload chunks"

echo ""
echo "=== BOUNDARY TESTS ==="
echo ""

run_test 1020 1020 "Max payload size: 1020 bytes"
run_test 1021 1021 "Just over max payload (should chunk)"
run_test 2040 1020 "Exactly 2x max payload"
run_test 3000 1020 "Non-aligned with max payload"

echo ""
echo "=== CHUNK SIZE SWEEP ==="
echo "Testing various chunk sizes with appropriate data sizes"
echo ""

# Test various practical chunk sizes
run_test 2048 32 "Chunk size: 32 bytes"
run_test 4096 64 "Chunk size: 64 bytes"
run_test 4096 128 "Chunk size: 128 bytes"
run_test 4096 256 "Chunk size: 256 bytes"
run_test 4096 512 "Chunk size: 512 bytes"
run_test 8192 1024 "Chunk size: 1024 bytes"

echo ""
echo "Testing non-power-of-2 chunk sizes"
echo ""

run_test 2048 33 "Chunk size: 33 bytes"
run_test 4096 65 "Chunk size: 65 bytes"
run_test 4096 127 "Chunk size: 127 bytes"
run_test 4096 255 "Chunk size: 255 bytes"
run_test 4096 511 "Chunk size: 511 bytes"
run_test 8192 1023 "Chunk size: 1023 bytes"

echo ""
echo "=== COMPREHENSIVE CHUNK SIZE SWEEP ==="
echo "Testing chunk sizes 50-500 (every 50) with 8192 byte total"
echo ""

for chunk_size in 50 100 150 200 250 300 350 400 450 500; do
    run_test 8192 "$chunk_size" "Chunk size: $chunk_size bytes"
done

echo ""
echo "=== LARGE DATA TESTS ==="
echo ""

run_test 16384 256 "16KB total, 256 byte chunks"
run_test 32768 512 "32KB total, 512 byte chunks"
run_test 65536 1020 "64KB total, max payload chunks"
run_test 65536 65536 "64KB total, all at once"

echo ""
echo "========================================"
echo "  Test Results Summary"
echo "========================================"
echo "Total tests run:    $TESTS_RUN"
echo -e "Tests passed:       ${GREEN}$TESTS_PASSED${NC}"
if [ $TESTS_FAILED -gt 0 ]; then
    echo -e "Tests failed:       ${RED}$TESTS_FAILED${NC}"
    echo ""
    echo "OVERALL: FAILED"
    exit 1
else
    echo -e "Tests failed:       $TESTS_FAILED"
    echo ""
    echo -e "${GREEN}OVERALL: ALL TESTS PASSED${NC}"
    exit 0
fi
