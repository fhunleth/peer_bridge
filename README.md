# peer_bridge

A command-line utility that wraps or unwraps stdin/stdout in data frames and passes them to either a TTY device or a subprocess.

## Overview

`peer_bridge` implements a simple framing protocol for serial communication or process pipelines:
- **Frame format**: `[2-byte length][1-byte checksum][payload]`
  - Length: Big-endian 16-bit integer (includes checksum + payload bytes)
  - Checksum: XOR of all payload bytes
  - Payload: Up to 1021 bytes
  - Maximum frame size: 1024 bytes

## Building

```bash
make
```

## Usage

```bash
peer_bridge [OPTIONS] <device|command...>
```

### Options

- `-m MODE` - Bridge mode:
  - `wrap-stdio` - stdin/stdout use frames, device/subprocess uses raw data
  - `wrap-device` - stdin/stdout use raw data, device/subprocess uses frames (default)
- `-d DEVICE` - Use TTY device instead of subprocess
- `-s` - Print statistics on exit (frames sent/received, bytes, errors)
- `-h` - Show help message

### Examples

#### Basic usage with subprocess
```bash
# Wrap raw input and send frames to cat subprocess
echo "Hello" | peer_bridge -m wrap-device cat
```

#### Using with a TTY device
```bash
# Communicate with a serial device
peer_bridge -d /dev/ttyUSB0
```

#### Frame-based protocol on stdin/stdout
```bash
# Read frames from stdin, send raw to subprocess, output frames
peer_bridge -m wrap-stdio cat
```

#### Enable statistics
```bash
# Print statistics on exit
echo "Hello" | peer_bridge -s cat

# Example output:
# === Statistics ===
# Frames sent:     1
# Frames received: 0
# Bytes sent:      5
# Bytes received:  0
# CRC errors:      0
# Frame errors:    0
```

## Statistics

When the `-s` flag is used, `peer_bridge` prints statistics to stderr on exit:

- **Frames sent/received**: Number of frames transmitted/received
- **Bytes sent/received**: Total payload bytes (excluding frame headers)
- **CRC errors**: Number of frames with checksum mismatches
- **Frame errors**: Number of frames with invalid length or format

## Operating Systems

Tested on:
- Linux (kernel 6.1+)
- macOS

## License

See LICENSE file for details.
