# Error Injection Testing

This document describes the error injection feature added to `test_peer_bridge` for testing the robustness of the communication protocol.

## Overview

The error injection system allows you to deterministically inject byte-level errors into the communication stream between peer_bridge instances. This helps verify that the protocol correctly detects and recovers from transmission errors.

## Error Types

Three types of errors can be injected:

1. **INSERT** - Insert an extra byte at a specific position
2. **MODIFY** - Change a byte value at a specific position
3. **DELETE** - Remove a byte at a specific position

## Command-Line Options

All error injection options work in both `driver` and `error-injector` modes:

### Insert Byte
```bash
--inject-insert POS:VAL:DIR
```
- `POS` - Byte position where error should be injected (0-based)
- `VAL` - Byte value to insert (0-255)
- `DIR` - Direction: 0=forward (driver→loopback), 1=backward (loopback→driver)

**Example:**
```bash
./test_peer_bridge --inject-insert 10:255:0
```
Inserts byte 0xFF at position 10 in the forward direction.

### Modify Byte
```bash
--inject-modify POS:VAL:DIR
```
- `POS` - Byte position to modify (0-based)
- `VAL` - New byte value (0-255)
- `DIR` - Direction: 0=forward, 1=backward

**Example:**
```bash
./test_peer_bridge --inject-modify 20:171:0
```
Changes the byte at position 20 to 0xAB (171) in the forward direction.

### Delete Byte
```bash
--inject-delete POS:DIR
```
- `POS` - Byte position to delete (0-based)
- `DIR` - Direction: 0=forward, 1=backward

**Example:**
```bash
./test_peer_bridge --inject-delete 30:0
```
Deletes the byte at position 30 in the forward direction.

## Multiple Errors

You can inject multiple errors by specifying multiple options:

```bash
./test_peer_bridge --inject-insert 15:170:0 --inject-delete 100:1
```

This inserts 0xAA at position 15 (forward) and deletes a byte at position 100 (backward).

## Direction

The direction parameter controls which data stream receives the error:

- **Direction 0 (forward)**: Errors are injected in data flowing from driver → error-injector → loopback
- **Direction 1 (backward)**: Errors are injected in data flowing from loopback → error-injector → driver

Since the data is bidirectional, errors in either direction can affect the overall communication.

## How It Works

The test chain architecture is:

```
Driver <-> peer_bridge --raw-to-link <-> error-injector <-> peer_bridge --link-to-raw <-> loopback
```

1. The error-injector sits in the middle of the chain
2. It counts bytes flowing in both directions
3. When the byte counter matches an error position, it applies the configured error
4. Each error is applied exactly once (deterministic)

## Expected Behavior

When errors are injected, you should see:

1. **Error detection messages** in stderr output (e.g., "Payload CRC mismatch")
2. The protocol **recovers automatically** through retransmission
3. The test typically **succeeds** despite the errors (showing robust error recovery)

Example output:
```
Error injector (forward): MODIFY byte at position 20 from 0x80 to 0xab
Error: Payload CRC mismatch. Got 0x24650d57, expected 0x6b49a092
=== SUCCESS: 256 bytes looped back correctly ===
```

## Test Examples

### Test 1: Insert byte early in stream
```bash
./test_peer_bridge --total-size 128 --inject-insert 10:255:0
```
Expected: Protocol detects error, recovers via retransmission

### Test 2: Modify byte in header area
```bash
./test_peer_bridge --total-size 128 --inject-modify 5:0:0
```
Expected: CRC mismatch, frame rejected, retransmission

### Test 3: Delete byte causing desync
```bash
./test_peer_bridge --total-size 128 --inject-delete 30:0
```
Expected: Frame desynchronization, error detection, recovery

### Test 4: Backward path error
```bash
./test_peer_bridge --total-size 128 --inject-modify 50:205:1
```
Expected: Error on return path, retransmission

### Test 5: Multiple errors
```bash
./test_peer_bridge --total-size 256 \
  --inject-insert 15:170:0 \
  --inject-delete 100:1 \
  --inject-modify 200:255:0
```
Expected: Multiple error detections, protocol recovers

## Debugging

To debug issues in the comm.c protocol implementation:

1. **Enable verbose mode**: Uncomment `#define VERBOSE` in `comm.c`
2. **Rebuild**: `make clean && make` in both `src/` and `tests/`
3. **Run test**: The verbose output will show state transitions and frame processing

If you see protocol failures that don't recover, the issue is likely in `comm.c` and should be debugged there.

## Test Scripts

Several test scripts are provided:

- `simple_error_test.sh` - Basic manual tests with examples
- `integration_test.sh` - Integration test harness
- `test_error_injection.sh` - Comprehensive error injection test suite

Run them to verify the error injection functionality:

```bash
./simple_error_test.sh
```

## Implementation Details

### Data Structures

```c
typedef enum {
    ERROR_TYPE_INSERT,
    ERROR_TYPE_MODIFY,
    ERROR_TYPE_DELETE
} error_type_t;

typedef struct {
    error_type_t type;
    size_t position;    // Byte position where error should be injected
    uint8_t value;      // For MODIFY/INSERT: the byte value
    int direction;      // 0 = forward, 1 = backward
} error_spec_t;
```

### Byte Counting

The error injector maintains separate byte counters for forward and backward directions:

- `forward_byte_count` - Counts bytes from stdin (driver → loopback)
- `backward_byte_count` - Counts bytes from subprocess stdout (loopback → driver)

### Error Application

Errors are applied exactly once:
- An `errors_applied[]` array tracks which errors have been applied
- When a byte position matches an error spec, the error is applied and marked as done
- Only one error is applied per byte position

## Limitations

- Maximum of 16 error specifications (`MAX_ERROR_SPECS`)
- Errors are applied exactly once per test run
- Byte positions are absolute from start of stream, not frame-relative
- Error injection works at the byte level, not the frame level

## Future Enhancements

Potential improvements:

1. Frame-relative error positions (e.g., "corrupt byte 5 of frame 3")
2. Probabilistic error injection (e.g., "1% error rate")
3. Burst errors (corrupt multiple consecutive bytes)
4. Error injection in specific frame types only
5. Configurable error patterns from file
