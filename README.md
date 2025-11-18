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
- `-l DEST` - Logging destination:
  - `off` - No logging (default)
  - `stderr` - Log to stderr
  - `file` - Log to file (use with `-L`)
- `-L FILE` - Log file path (only used with `-l file`)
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

#### Logging
```bash
# Enable logging to stderr for debugging
peer_bridge -l stderr cat

# Log to a file
peer_bridge -l file -L /tmp/bridge.log cat

# Default: no logging
peer_bridge cat
```

## Operating Systems

Tested on:
- Linux (kernel 6.1+)
- macOS

## License

See LICENSE file for details.
