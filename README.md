# peer_bridge

A command-line utility that converts between link protocol frames and raw data on stdin/stdout, passing them to either a TTY device or a subprocess.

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

- `--raw-to-link` - stdin/stdout use raw data, device/subprocess uses frames
- `--link-to-raw` - stdin/stdout use frames, device/subprocess uses raw data (default)
- `-d DEVICE`, `--device DEVICE` - Use TTY device instead of subprocess
- `--print-stats` - Print communication statistics on exit
- `--log-stderr` - Enable logging to stderr
- `--log-file FILE` - Enable logging to file
- `-h`, `--help` - Show help message

**Note:** Logging is disabled by default. Use `--log-stderr` or `--log-file` to enable logging for debugging purposes.

### Examples

#### Basic usage with subprocess
```bash
# Convert raw input to frames and send to cat subprocess
echo "Hello" | peer_bridge --raw-to-link cat
```

#### Using with a TTY device
```bash
# Communicate with a serial device
peer_bridge -d /dev/ttyUSB0
```

#### Frame-based protocol on stdin/stdout
```bash
# Read frames from stdin, send raw to subprocess, output frames
peer_bridge --link-to-raw cat
```

## Operating Systems

Tested on:
- Linux (kernel 6.1+)
- macOS

## License

See LICENSE file for details.
