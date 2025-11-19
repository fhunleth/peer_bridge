#!/bin/bash
#
# Quick exhaustive error injection test
#
# A faster version for testing a smaller range of positions (1-100)
# Good for quick validation before running the full exhaustive test.

set -e

cd "$(dirname "$0")"

# Build if needed
if [ ! -f test_peer_bridge ]; then
    make
fi

# Test configuration (smaller range for quick testing)
MAX_POSITION=100
TOTAL_SIZE=512
CHUNK_SIZE=32

# Error types to test
ERROR_TYPES=("INSERT" "MODIFY" "DELETE")

# Test both directions
DIRECTIONS=("0" "1")
DIRECTION_NAMES=("forward" "backward")

# Results tracking
TOTAL_TESTS=0
PASSED_TESTS=0
FAILED_TESTS=0
RECOVERED_TESTS=0

# Log file
LOG_FILE="quick_test_$(date +%Y%m%d_%H%M%S).log"

echo "======================================================================"
echo "Quick Exhaustive Error Injection Test"
echo "======================================================================"
echo "Testing positions: 1-${MAX_POSITION}"
echo "Error types: ${ERROR_TYPES[*]}"
echo "Directions: forward (0) and backward (1)"
echo "Total tests: $((MAX_POSITION * 3 * 2))"
echo "Log file: ${LOG_FILE}"
echo "======================================================================"
echo ""

# Function to run a single test
run_test() {
    local error_type=$1
    local position=$2
    local direction=$3
    local direction_name=$4

    TOTAL_TESTS=$((TOTAL_TESTS + 1))

    # Build the error injection argument
    local inject_arg=""
    case "$error_type" in
        "INSERT")
            inject_arg="--inject-insert ${position}:170:${direction}"  # Insert 0xAA
            ;;
        "MODIFY")
            inject_arg="--inject-modify ${position}:255:${direction}"  # Modify to 0xFF
            ;;
        "DELETE")
            inject_arg="--inject-delete ${position}:${direction}"
            ;;
    esac

    # Run the test and capture result
    local test_output
    local test_result

    test_output=$(./test_peer_bridge --total-size ${TOTAL_SIZE} --chunk-size ${CHUNK_SIZE} 2>&1 | \
                  ../src/peer_bridge --raw-to-link -- \
                  ./test_peer_bridge --mode error-injector ${inject_arg} 2>&1) || test_result=$?

    # Analyze the result
    if [ -z "${test_result}" ]; then
        # Test succeeded - protocol recovered
        RECOVERED_TESTS=$((RECOVERED_TESTS + 1))
        if [ $((TOTAL_TESTS % 10)) -eq 0 ]; then
            echo "[${TOTAL_TESTS}] ${error_type} pos=${position} dir=${direction_name}: RECOVERED"
        fi
        echo "[${TOTAL_TESTS}] ${error_type} pos=${position} dir=${direction_name}: RECOVERED" >> "${LOG_FILE}"
    else
        # Test failed - error was detected and not recovered
        if echo "$test_output" | grep -q -E "(CRC mismatch|Timeout|Error)"; then
            PASSED_TESTS=$((PASSED_TESTS + 1))
            echo "[${TOTAL_TESTS}] ${error_type} pos=${position} dir=${direction_name}: DETECTED"
            echo "[${TOTAL_TESTS}] ${error_type} pos=${position} dir=${direction_name}: DETECTED" >> "${LOG_FILE}"
        else
            FAILED_TESTS=$((FAILED_TESTS + 1))
            echo "[${TOTAL_TESTS}] ${error_type} pos=${position} dir=${direction_name}: FAILED"
            echo "[${TOTAL_TESTS}] ${error_type} pos=${position} dir=${direction_name}: FAILED" >> "${LOG_FILE}"
            echo "  Output: ${test_output}" >> "${LOG_FILE}"
        fi
    fi
}

# Start time
START_TIME=$(date +%s)

# Run exhaustive tests
for direction_idx in 0 1; do
    direction=${DIRECTIONS[$direction_idx]}
    direction_name=${DIRECTION_NAMES[$direction_idx]}

    echo ""
    echo "Testing direction: ${direction_name} (${direction})"
    echo "----------------------------------------------------------------------"

    for error_type in "${ERROR_TYPES[@]}"; do
        echo "  Testing ${error_type} errors..."

        for position in $(seq 1 ${MAX_POSITION}); do
            run_test "${error_type}" "${position}" "${direction}" "${direction_name}"
        done
    done
done

# End time
END_TIME=$(date +%s)
DURATION=$((END_TIME - START_TIME))

# Summary
echo ""
echo "======================================================================"
echo "Test Summary"
echo "======================================================================"
echo "Total tests:     ${TOTAL_TESTS}"
echo "Detected:        ${PASSED_TESTS} (error detected, not recovered)"
echo "Recovered:       ${RECOVERED_TESTS} (protocol auto-recovered)"
echo "Failed:          ${FAILED_TESTS} (unexpected behavior)"
echo "Duration:        ${DURATION} seconds"
echo "Log file:        ${LOG_FILE}"
echo "======================================================================"

# Success criteria: No unexpected failures
if [ ${FAILED_TESTS} -eq 0 ]; then
    echo ""
    echo "✓ SUCCESS: All tests behaved as expected"
    echo "  The protocol either detected errors or recovered gracefully"
    exit 0
else
    echo ""
    echo "✗ FAILURE: ${FAILED_TESTS} tests had unexpected behavior"
    echo "  Check ${LOG_FILE} for details"
    exit 1
fi
