/*
 * peer_bridge - A utility to wrap/unwrap stdin/stdout in data frames
 *
 * Frame format: [2-byte length][1-byte checksum][payload]
 * - Length: Big-endian 16-bit unsigned integer (includes checksum + payload)
 * - Checksum: Simple XOR checksum of the payload
 * - Payload: Up to 1021 bytes of data
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <poll.h>
#include <termios.h>
#include <signal.h>
#include <stdint.h>
#include "comm.h"

#define MAX_FRAME_SIZE 1024
#define HEADER_SIZE 3  // 2 bytes length + 1 byte checksum
#define MAX_PAYLOAD_SIZE (MAX_FRAME_SIZE - HEADER_SIZE)  // Max payload size

// Frame buffer for buffering partial frames
typedef struct {
    uint8_t buf[MAX_FRAME_SIZE];
    size_t pos;           // Current position in buffer
    size_t frame_len;     // Expected frame length (0 if header not read yet)
    int state;            // 0 = reading header, 1 = reading payload
} frame_buffer_t;

typedef enum {
    MODE_LINK_TO_RAW,   // stdin/stdout use frames, device is raw
    MODE_RAW_TO_LINK    // stdin/stdout are raw, device uses frames
} bridge_mode_t;

typedef struct {
    bridge_mode_t mode;
    char *device_path;
    char **subprocess_args;
    int subprocess_argc;
    log_dest_t log_dest;
    char *log_file;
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
        comm_log("Error: Payload too large (%zu > %d)\n", len, MAX_PAYLOAD_SIZE);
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

// Initialize frame buffer
void init_frame_buffer(frame_buffer_t *fb) {
    fb->pos = 0;
    fb->frame_len = 0;
    fb->state = 0;
}

// Try to read and parse a frame from the buffer
// Returns:
//   > 0: Complete frame read, returns payload length
//   0: Need more data
//   -1: Error or EOF
ssize_t try_read_frame(int fd, frame_buffer_t *fb, uint8_t *out_buf, size_t out_size) {
    // Try to read more data into buffer
    ssize_t n = read(fd, fb->buf + fb->pos, MAX_FRAME_SIZE - fb->pos);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;  // No data available
        }
        return -1;  // Error
    }
    if (n == 0) {
        return -1;  // EOF
    }

    fb->pos += n;

    // Try to parse header if we haven't yet
    if (fb->state == 0 && fb->pos >= HEADER_SIZE) {
        uint16_t frame_len = ((uint16_t)fb->buf[0] << 8) | fb->buf[1];

        if (frame_len == 0 || frame_len > MAX_FRAME_SIZE - 2) {
            comm_log("Error: Invalid frame length: %u\n", frame_len);
            return -1;
        }

        fb->frame_len = frame_len;
        fb->state = 1;  // Now reading payload
    }

    // Check if we have complete frame
    if (fb->state == 1 && fb->pos >= HEADER_SIZE + fb->frame_len - 1) {
        uint8_t expected_checksum = fb->buf[2];
        size_t payload_len = fb->frame_len - 1;  // frame_len includes checksum

        if (payload_len > out_size) {
            comm_log("Error: Frame payload too large for buffer\n");
            return -1;
        }

        // Copy payload
        memcpy(out_buf, fb->buf + HEADER_SIZE, payload_len);

        // Verify checksum
        uint8_t actual_checksum = calculate_checksum(out_buf, payload_len);
        if (actual_checksum != expected_checksum) {
            comm_log("Error: Checksum mismatch (expected 0x%02x, got 0x%02x)\n",
                    expected_checksum, actual_checksum);
            return -1;
        }

        // Frame complete - reset buffer for next frame
        size_t frame_total_size = HEADER_SIZE + payload_len;
        if (fb->pos > frame_total_size) {
            // Have leftover data, move it to beginning
            memmove(fb->buf, fb->buf + frame_total_size, fb->pos - frame_total_size);
            fb->pos -= frame_total_size;
        } else {
            fb->pos = 0;
        }
        fb->frame_len = 0;
        fb->state = 0;

        return payload_len;
    }

    return 0;  // Need more data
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

    // Set file descriptors to non-blocking mode
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    flags = fcntl(device_read_fd, F_GETFL, 0);
    fcntl(device_read_fd, F_SETFL, flags | O_NONBLOCK);

    // Initialize frame buffers
    frame_buffer_t stdin_fb, device_fb;
    init_frame_buffer(&stdin_fb);
    init_frame_buffer(&device_fb);

    uint8_t buf[MAX_PAYLOAD_SIZE];

    // Setup poll structures
    struct pollfd fds[2];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;
    fds[1].fd = device_read_fd;
    fds[1].events = POLLIN;

    while (running) {
        int ret = poll(fds, 2, 1000);  // 1 second timeout

        if (ret < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (ret == 0) continue;  // Timeout

        // Handle stdin -> device
        if (fds[0].revents & POLLIN) {
            if (config->mode == MODE_LINK_TO_RAW) {
                // Read frame from stdin, write raw to device
                ssize_t n = try_read_frame(STDIN_FILENO, &stdin_fb, buf, sizeof(buf));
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
                    if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        perror("read stdin");
                        break;
                    }
                } else if (n == 0) {
                    // EOF on stdin
                    break;
                } else {
                    if (write_frame(device_write_fd, buf, n) < 0) {
                        comm_log("Error writing frame to device\n");
                        break;
                    }
                }
            }
        }

        // Handle device -> stdout
        if (fds[1].revents & POLLIN) {
            if (config->mode == MODE_LINK_TO_RAW) {
                // Read raw from device, write frame to stdout
                ssize_t n = read(device_read_fd, buf, sizeof(buf));
                if (n < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        perror("read device");
                        break;
                    }
                } else if (n == 0) {
                    // EOF on device
                    break;
                } else {
                    if (write_frame(STDOUT_FILENO, buf, n) < 0) {
                        comm_log("Error writing frame to stdout\n");
                        break;
                    }
                }
            } else {
                // Read frame from device, write raw to stdout
                ssize_t n = try_read_frame(device_read_fd, &device_fb, buf, sizeof(buf));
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

        // Check for errors
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            break;
        }
        if (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            break;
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
    fprintf(stderr, "             raw-to-link  - stdin/stdout is raw, device/subprocess uses frames (default)\n");
    fprintf(stderr, "             link-to-raw  - stdin/stdout uses frames, device/subprocess is raw\n");
    fprintf(stderr, "  -d DEVICE  Use TTY device instead of subprocess\n");
    fprintf(stderr, "  -l DEST    Logging destination:\n");
    fprintf(stderr, "             off          - No logging (default)\n");
    fprintf(stderr, "             stderr       - Log to stderr\n");
    fprintf(stderr, "             file         - Log to file (use with -L)\n");
    fprintf(stderr, "  -L FILE    Log file path (only used with -l file)\n");
    fprintf(stderr, "  -h         Show this help message\n\n");
    fprintf(stderr, "Examples:\n");
    fprintf(stderr, "  %s -d /dev/ttyUSB0\n", progname);
    fprintf(stderr, "  %s cat\n", progname);
    fprintf(stderr, "  %s -m link-to-raw python3 script.py\n", progname);
    fprintf(stderr, "  %s -l stderr cat\n", progname);
    fprintf(stderr, "  %s -l file -L /tmp/bridge.log cat\n", progname);
}

int main(int argc, char *argv[]) {
    bridge_config_t config = {
        .mode = MODE_RAW_TO_LINK,  // Default: raw on stdio, frames on device
        .device_path = NULL,
        .subprocess_args = NULL,
        .subprocess_argc = 0,
        .log_dest = LOG_DEST_OFF,  // Default: no logging
        .log_file = NULL
    };

    // Parse options
    int opt;
    while ((opt = getopt(argc, argv, "m:d:l:L:h")) != -1) {
        switch (opt) {
            case 'm':
                if (strcmp(optarg, "link-to-raw") == 0) {
                    config.mode = MODE_LINK_TO_RAW;
                } else if (strcmp(optarg, "raw-to-link") == 0) {
                    config.mode = MODE_RAW_TO_LINK;
                } else {
                    fprintf(stderr, "Error: Invalid mode '%s'\n", optarg);
                    print_usage(argv[0]);
                    return 1;
                }
                break;
            case 'd':
                config.device_path = optarg;
                break;
            case 'l':
                if (strcmp(optarg, "off") == 0) {
                    config.log_dest = LOG_DEST_OFF;
                } else if (strcmp(optarg, "stderr") == 0) {
                    config.log_dest = LOG_DEST_STDERR;
                } else if (strcmp(optarg, "file") == 0) {
                    config.log_dest = LOG_DEST_FILE;
                } else {
                    fprintf(stderr, "Error: Invalid log destination '%s'\n", optarg);
                    print_usage(argv[0]);
                    return 1;
                }
                break;
            case 'L':
                config.log_file = optarg;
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

    // Validate logging configuration
    if (config.log_dest == LOG_DEST_FILE && !config.log_file) {
        fprintf(stderr, "Error: Log file path required when using -l file\n");
        print_usage(argv[0]);
        return 1;
    }

    // Initialize logging
    if (comm_init(config.log_dest, config.log_file) < 0) {
        fprintf(stderr, "Error: Failed to initialize logging\n");
        return 1;
    }

    // Set up signal handlers
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    // Ignore SIGPIPE to prevent the program from terminating when writing to a
    // closed pipe. Instead, write() will return -1 with errno set to EPIPE,
    // allowing us to handle the error gracefully.
    signal(SIGPIPE, SIG_IGN);

    int result = run_bridge(&config);

    // Cleanup logging
    comm_close();

    return result == 0 ? 0 : 1;
}
