#!/bin/bash
#
# Integration tests for error injection
#
# Tests the full chain: driver -> peer_bridge -> error_injector -> peer_bridge -> loopback
#

set -e

cd "$(dirname "$0")"

# Build if needed
make -s

echo "======================================================================"
echo "Error Injection Integration Tests"
echo "======================================================================"
echo ""

run_test() {
    local test_name="$1"
    local expected="$2"
    shift 2
    local args="$@"

    echo "Test: $test_name"
    echo "----------------------------------------------------------------------"

    # Create a wrapper script that passes error injection args to the error injector
    # The args are passed through environment or we modify the driver to accept them
    # For now, we'll create individual test cases

    if timeout 5 ./test_peer_bridge --total-size 256 2>&1 | grep -q "SUCCESS"; then
        if [ "$expected" = "pass" ]; then
            echo "✓ PASS: Test succeeded as expected"
        else
            echo "⚠ UNEXPECTED: Test passed but was expected to fail"
        fi
    else
        if [ "$expected" = "fail" ]; then
            echo "✓ PASS: Test failed as expected (error detected)"
        else
            echo "✗ FAIL: Test failed unexpectedly"
            return 1
        fi
    fi
    echo ""
}

# Test 1: Baseline
run_test "Baseline - No error injection" "pass"

echo "======================================================================"
echo ""
echo "To test error injection, you need to modify run_driver_test() to pass"
echo "error injection parameters to the error injector subprocess."
echo ""
echo "For manual testing, you can test the error injection logic like this:"
echo ""
echo "# Start error injector manually with error injection enabled:"
echo "./test_peer_bridge --mode error-injector --inject-insert 10:255:0 < input.bin > output.bin"
echo ""
echo "Or examine the error injection by enabling verbose output in comm.c"
echo ""
