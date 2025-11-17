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
#include <getopt.h>
#include <time.h>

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

typedef struct {
    bool wrap;
    char *device_path;
    char **subprocess_args;
    int subprocess_argc;
} bridge_config_t;

struct bridge_state {
    int link_side_read_fd;
    int link_side_write_fd;
    int raw_side_read_fd;
    int raw_side_write_fd;
};

// Global flag for signal handling
volatile sig_atomic_t running = 1;

static void signal_handler(int signo)
{
    (void)signo;
    running = 0;
}

static int write_all(int fd, const uint8_t *buf, size_t count)
{
    size_t written = 0;
    while (written < count) {
        ssize_t n = write(fd, buf + written, count - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        written += n;
    }
    return written;
}

static void handle_connected(void *cookie)
{
    (void)cookie;
    fprintf(stderr, "Connected!\n");
}

static void handle_disconnected(void *cookie)
{
    (void)cookie;
    fprintf(stderr, "Disconnected!\n");
}

static int handle_link_data(void *cookie, enum frame_type type, const uint8_t *data, size_t len)
{
    struct bridge_state *state = (struct bridge_state *)cookie;

    switch (type) {
    case FRAME_TYPE_DATA_0:
        return write_all(state->link_side_write_fd, data, len);
    case FRAME_TYPE_DATA_1:
        return write_all(STDERR_FILENO, data, len);
    default:
        fprintf(stderr, "Received unexpected data frame type %d, length %zu\n", type, len);
        return -1;
    }
}

static int write_raw_data(void *cookie, const uint8_t *data, size_t len)
{
    struct bridge_state *state = (struct bridge_state *)cookie;
    return write_all(state->raw_side_write_fd, data, len);
}

static uint64_t monotonic_ms(void *cookie)
{
    (void)cookie;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t) ts.tv_sec * 1000 +
           (uint64_t) ts.tv_nsec / 1000000;
}

// Calculate XOR checksum of data
uint8_t calculate_checksum(const uint8_t *data, size_t len) {
    uint8_t checksum = 0;
    for (size_t i = 0; i < len; i++) {
        checksum ^= data[i];
    }
    return checksum;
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
            fprintf(stderr, "Error: Invalid frame length: %u\n", frame_len);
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
            fprintf(stderr, "Error: Frame payload too large for buffer\n");
            return -1;
        }

        // Copy payload
        memcpy(out_buf, fb->buf + HEADER_SIZE, payload_len);

        // Verify checksum
        uint8_t actual_checksum = calculate_checksum(out_buf, payload_len);
        if (actual_checksum != expected_checksum) {
            fprintf(stderr, "Error: Checksum mismatch (expected 0x%02x, got 0x%02x)\n",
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


int run_bridge(bridge_config_t *config)
{
    struct bridge_state state;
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

    if (config->wrap) {
        // stdin/stdout are raw, device uses frames
        state.raw_side_read_fd = device_read_fd;
        state.raw_side_write_fd = device_write_fd;
        state.link_side_read_fd = STDIN_FILENO;
        state.link_side_write_fd = STDOUT_FILENO;
    } else {
        // stdin/stdout use frames, device is raw
        state.raw_side_read_fd = STDIN_FILENO;
        state.raw_side_write_fd = STDOUT_FILENO;
        state.link_side_read_fd = device_read_fd;
        state.link_side_write_fd = device_write_fd;
    }

    // Set file descriptors to non-blocking mode
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    flags = fcntl(device_read_fd, F_GETFL, 0);
    fcntl(device_read_fd, F_SETFL, flags | O_NONBLOCK);

    // Initialize frame buffers
    struct comm_config comm_config = {
        .frame_timeout_ms = 1000,
        .ack_timeout_ms = 500,
        .keepalive_interval_ms = 2000,
        .max_retries = 5,
        .cookie = &state,
        .on_connected = handle_connected,
        .on_link_data = handle_link_data,
        .on_disconnected = handle_disconnected,
        .write_raw_data = write_raw_data,
        .get_time_ms = monotonic_ms,
        .log = NULL
    };
    struct comm *comm = comm_alloc(&comm_config);
    comm_connect(comm);

    // Sides

    uint8_t buf[MAX_PAYLOAD_SIZE];

    // Setup poll structures
    struct pollfd fds[2];
    fds[0].fd = state.raw_side_read_fd;
    fds[0].events = POLLIN;
    fds[1].fd = state.link_side_read_fd;

    while (running) {
        bool wait_for_link_ready;
        int timeout_ms;
        comm_prepare_to_wait(comm, &wait_for_link_ready, &timeout_ms);
        fds[1].events = wait_for_link_ready ? POLLIN : 0;
        int ret = poll(fds, 2, timeout_ms);

        if (ret < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (ret == 0) {
            // Timeout
            comm_process(comm, NULL, 0);
            continue;
        }

        if (fds[1].revents & POLLIN) {
            ssize_t n = read(state.raw_side_read_fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read raw");
                    break;
                }
            } else if (n == 0) {
                // EOF
                break;
            } else {
                comm_process(comm, buf, n);
            }
        }

        if (fds[1].revents & POLLIN) {
            ssize_t n = read(state.link_side_read_fd, buf, sizeof(buf));
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read link");
                    break;
                }
            } else if (n == 0) {
                // EOF
                break;
            } else {
                comm_send_data(comm, FRAME_TYPE_DATA_0, buf, n);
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
    comm_free(comm);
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

void print_usage(const char *progname)
{
    fprintf(stderr, "Usage: %s [OPTIONS] [command...]\n\n", progname);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --wrap         stdin/stdout is raw\n");
    fprintf(stderr, "  --unwrap       stdin/stdout uses frames\n");
    fprintf(stderr, "  -d, --device DEVICE  Use TTY device instead of subprocess\n");
    fprintf(stderr, "  -h, --help     Show this help message\n\n");
}

int main(int argc, char *argv[]) {
    bridge_config_t config = {
        .wrap = true,
        .device_path = NULL,
        .subprocess_args = NULL,
        .subprocess_argc = 0
    };

    static struct option long_options[] = {
        {"wrap",    no_argument,       0, 'w'},
        {"unwrap",  no_argument,       0, 'u'},
        {"device",  required_argument, 0, 'd'},
        {"help",    no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    // Parse options
    int opt;
    int option_index = 0;
    while ((opt = getopt_long(argc, argv, "d:h", long_options, &option_index)) != -1) {
        switch (opt) {
            case 'w':
                config.wrap = true;
                break;
            case 'u':
                config.wrap = false;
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
    // Ignore SIGPIPE to prevent the program from terminating when writing to a
    // closed pipe. Instead, write() will return -1 with errno set to EPIPE,
    // allowing us to handle the error gracefully.
    signal(SIGPIPE, SIG_IGN);

    int result = run_bridge(&config);

    return result == 0 ? 0 : 1;
}
