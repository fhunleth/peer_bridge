/*
 * peer_bridge - A utility to wrap/unwrap stdin/stdout in data frames
 * 
 * Frame format: [2-byte length][1-byte checksum][payload]
 * - Length: Big-endian 16-bit unsigned integer (includes checksum + payload)
 * - Checksum: Simple XOR checksum of the payload
 * - Payload: Up to 65532 bytes of data
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <termios.h>
#include <signal.h>
#include <stdint.h>

#define MAX_FRAME_SIZE 65535
#define HEADER_SIZE 3  // 2 bytes length + 1 byte checksum
#define MAX_PAYLOAD_SIZE (MAX_FRAME_SIZE - 1)  // Max length minus checksum byte

typedef enum {
    MODE_WRAP_STDIO,    // stdin/stdout use frames, device is raw
    MODE_WRAP_DEVICE    // stdin/stdout are raw, device uses frames
} bridge_mode_t;

typedef struct {
    bridge_mode_t mode;
    char *device_path;
    char **subprocess_args;
    int subprocess_argc;
} bridge_config_t;

// Global flag for signal handling
volatile sig_atomic_t running = 1;

void signal_handler(int signo) {
    (void)signo;
    running = 0;
}

// Calculate XOR checksum of data
uint8_t calculate_checksum(const uint8_t *data, size_t len) {
    uint8_t checksum = 0;
    for (size_t i = 0; i < len; i++) {
        checksum ^= data[i];
    }
    return checksum;
}

// Write all data to fd, handling partial writes
ssize_t write_all(int fd, const uint8_t *buf, size_t count) {
    size_t written = 0;
    while (written < count) {
        ssize_t n = write(fd, buf + written, count - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return written;
        written += n;
    }
    return written;
}

// Read exactly count bytes from fd
ssize_t read_all(int fd, uint8_t *buf, size_t count) {
    size_t total_read = 0;
    while (total_read < count) {
        ssize_t n = read(fd, buf + total_read, count - total_read);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return total_read;  // EOF
        total_read += n;
    }
    return total_read;
}

// Write a frame: [length][checksum][payload]
int write_frame(int fd, const uint8_t *data, size_t len) {
    if (len > MAX_PAYLOAD_SIZE) {
        fprintf(stderr, "Error: Payload too large (%zu > %d)\n", len, MAX_PAYLOAD_SIZE);
        return -1;
    }

    uint8_t frame[HEADER_SIZE + MAX_PAYLOAD_SIZE];
    uint16_t frame_len = len + 1;  // payload + checksum
    
    // Write length (big-endian)
    frame[0] = (frame_len >> 8) & 0xFF;
    frame[1] = frame_len & 0xFF;
    
    // Calculate and write checksum
    frame[2] = calculate_checksum(data, len);
    
    // Copy payload
    memcpy(frame + HEADER_SIZE, data, len);
    
    // Write entire frame
    if (write_all(fd, frame, HEADER_SIZE + len) < 0) {
        return -1;
    }
    
    return 0;
}

// Read a frame: [length][checksum][payload]
ssize_t read_frame(int fd, uint8_t *buf, size_t buf_size) {
    uint8_t header[HEADER_SIZE];
    
    // Read length
    if (read_all(fd, header, 2) != 2) {
        return -1;  // EOF or error
    }
    
    uint16_t frame_len = ((uint16_t)header[0] << 8) | header[1];
    
    if (frame_len == 0) {
        fprintf(stderr, "Error: Invalid frame length: 0\n");
        return -1;
    }
    
    // Read checksum
    if (read_all(fd, &header[2], 1) != 1) {
        return -1;
    }
    
    uint8_t expected_checksum = header[2];
    size_t payload_len = frame_len - 1;  // frame_len includes checksum
    
    if (payload_len > buf_size) {
        fprintf(stderr, "Error: Frame payload too large for buffer\n");
        return -1;
    }
    
    // Read payload
    if (read_all(fd, buf, payload_len) != (ssize_t)payload_len) {
        return -1;
    }
    
    // Verify checksum
    uint8_t actual_checksum = calculate_checksum(buf, payload_len);
    if (actual_checksum != expected_checksum) {
        fprintf(stderr, "Error: Checksum mismatch (expected 0x%02x, got 0x%02x)\n",
                expected_checksum, actual_checksum);
        return -1;
    }
    
    return payload_len;
}

// Open and configure a TTY device
int open_tty(const char *path) {
    int fd = open(path, O_RDWR | O_NOCTTY);
    if (fd < 0) {
        perror("open tty");
        return -1;
    }
    
    struct termios tty;
    if (tcgetattr(fd, &tty) < 0) {
        perror("tcgetattr");
        close(fd);
        return -1;
    }
    
    // Set to raw mode
    cfmakeraw(&tty);
    
    if (tcsetattr(fd, TCSANOW, &tty) < 0) {
        perror("tcsetattr");
        close(fd);
        return -1;
    }
    
    return fd;
}

// Spawn a subprocess and return stdin/stdout fds
int spawn_subprocess(char **args, int *stdin_fd, int *stdout_fd) {
    int stdin_pipe[2], stdout_pipe[2];
    
    if (pipe(stdin_pipe) < 0 || pipe(stdout_pipe) < 0) {
        perror("pipe");
        return -1;
    }
    
    pid_t pid = fork();
    if (pid < 0) {
        perror("fork");
        close(stdin_pipe[0]);
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        close(stdout_pipe[1]);
        return -1;
    }
    
    if (pid == 0) {
        // Child process
        close(stdin_pipe[1]);
        close(stdout_pipe[0]);
        
        dup2(stdin_pipe[0], STDIN_FILENO);
        dup2(stdout_pipe[1], STDOUT_FILENO);
        
        close(stdin_pipe[0]);
        close(stdout_pipe[1]);
        
        execvp(args[0], args);
        perror("execvp");
        exit(1);
    }
    
    // Parent process
    close(stdin_pipe[0]);
    close(stdout_pipe[1]);
    
    *stdin_fd = stdin_pipe[1];
    *stdout_fd = stdout_pipe[0];
    
    return pid;
}

// Main bridge loop
int run_bridge(bridge_config_t *config) {
    int device_read_fd, device_write_fd;
    int pid = -1;
    
    // Open device or spawn subprocess
    if (config->device_path) {
        device_read_fd = device_write_fd = open_tty(config->device_path);
        if (device_read_fd < 0) {
            return -1;
        }
    } else if (config->subprocess_args) {
        pid = spawn_subprocess(config->subprocess_args, &device_write_fd, &device_read_fd);
        if (pid < 0) {
            return -1;
        }
    } else {
        fprintf(stderr, "Error: No device or subprocess specified\n");
        return -1;
    }
    
    // Set up signal handlers
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
    
    // Keep file descriptors in blocking mode for proper frame reading
    // select() will handle the multiplexing
    
    uint8_t buf[MAX_PAYLOAD_SIZE];
    
    while (running) {
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(STDIN_FILENO, &read_fds);
        FD_SET(device_read_fd, &read_fds);
        
        int max_fd = (device_read_fd > STDIN_FILENO) ? device_read_fd : STDIN_FILENO;
        
        struct timeval timeout = {1, 0};  // 1 second timeout
        int ret = select(max_fd + 1, &read_fds, NULL, NULL, &timeout);
        
        if (ret < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }
        
        if (ret == 0) continue;  // Timeout
        
        // Handle stdin -> device
        if (FD_ISSET(STDIN_FILENO, &read_fds)) {
            if (config->mode == MODE_WRAP_STDIO) {
                // Read frame from stdin, write raw to device
                ssize_t n = read_frame(STDIN_FILENO, buf, sizeof(buf));
                if (n < 0) {
                    break;  // Error or EOF
                } else if (n > 0) {
                    if (write_all(device_write_fd, buf, n) < 0) {
                        perror("write to device");
                        break;
                    }
                }
            } else {
                // Read raw from stdin, write frame to device
                ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
                if (n < 0) {
                    perror("read stdin");
                    break;
                } else if (n == 0) {
                    // EOF on stdin
                    break;
                } else {
                    if (write_frame(device_write_fd, buf, n) < 0) {
                        fprintf(stderr, "Error writing frame to device\n");
                        break;
                    }
                }
            }
        }
        
        // Handle device -> stdout
        if (FD_ISSET(device_read_fd, &read_fds)) {
            if (config->mode == MODE_WRAP_STDIO) {
                // Read raw from device, write frame to stdout
                ssize_t n = read(device_read_fd, buf, sizeof(buf));
                if (n < 0) {
                    perror("read device");
                    break;
                } else if (n == 0) {
                    // EOF on device
                    break;
                } else {
                    if (write_frame(STDOUT_FILENO, buf, n) < 0) {
                        fprintf(stderr, "Error writing frame to stdout\n");
                        break;
                    }
                }
            } else {
                // Read frame from device, write raw to stdout  
                ssize_t n = read_frame(device_read_fd, buf, sizeof(buf));
                if (n < 0) {
                    break;  // Error or EOF
                } else if (n > 0) {
                    if (write_all(STDOUT_FILENO, buf, n) < 0) {
                        perror("write stdout");
                        break;
                    }
                }
            }
        }
    }
    
    // Cleanup
    if (config->device_path) {
        close(device_read_fd);
    } else if (config->subprocess_args) {
        close(device_write_fd);
        close(device_read_fd);
        if (pid > 0) {
            kill(pid, SIGTERM);
            waitpid(pid, NULL, 0);
        }
    }
    
    return 0;
}

void print_usage(const char *progname) {
    fprintf(stderr, "Usage: %s [OPTIONS] <device|command...>\n\n", progname);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -m MODE    Bridge mode:\n");
    fprintf(stderr, "             wrap-device  - Wrap device/subprocess, stdin/stdout is raw (default)\n");
    fprintf(stderr, "             wrap-stdio   - Wrap stdin/stdout, device/subprocess is raw\n");
    fprintf(stderr, "  -d DEVICE  Use TTY device instead of subprocess\n");
    fprintf(stderr, "  -h         Show this help message\n\n");
    fprintf(stderr, "Examples:\n");
    fprintf(stderr, "  %s -d /dev/ttyUSB0\n", progname);
    fprintf(stderr, "  %s cat\n", progname);
    fprintf(stderr, "  %s -m wrap-stdio python3 script.py\n", progname);
}

int main(int argc, char *argv[]) {
    bridge_config_t config = {
        .mode = MODE_WRAP_DEVICE,  // Default: raw on stdio, frames on device
        .device_path = NULL,
        .subprocess_args = NULL,
        .subprocess_argc = 0
    };
    
    // Parse options
    int opt;
    while ((opt = getopt(argc, argv, "m:d:h")) != -1) {
        switch (opt) {
            case 'm':
                if (strcmp(optarg, "wrap-stdio") == 0) {
                    config.mode = MODE_WRAP_STDIO;
                } else if (strcmp(optarg, "wrap-device") == 0) {
                    config.mode = MODE_WRAP_DEVICE;
                } else {
                    fprintf(stderr, "Error: Invalid mode '%s'\n", optarg);
                    print_usage(argv[0]);
                    return 1;
                }
                break;
            case 'd':
                config.device_path = optarg;
                break;
            case 'h':
                print_usage(argv[0]);
                return 0;
            default:
                print_usage(argv[0]);
                return 1;
        }
    }
    
    // Remaining arguments are subprocess command
    if (optind < argc && !config.device_path) {
        config.subprocess_args = &argv[optind];
        config.subprocess_argc = argc - optind;
    }
    
    if (!config.device_path && !config.subprocess_args) {
        fprintf(stderr, "Error: Must specify either device (-d) or command\n");
        print_usage(argv[0]);
        return 1;
    }
    
    if (config.device_path && config.subprocess_args) {
        fprintf(stderr, "Error: Cannot specify both device and command\n");
        print_usage(argv[0]);
        return 1;
    }
    
    // Set up signal handlers
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);
    
    int result = run_bridge(&config);
    
    return result == 0 ? 0 : 1;
}
