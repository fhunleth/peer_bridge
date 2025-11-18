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
static volatile sig_atomic_t running = 1;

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

// Open and configure a TTY device
static int open_tty(const char *path) {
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
static int spawn_subprocess(char **args, int *stdin_fd, int *stdout_fd) {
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

static int run_bridge(bridge_config_t *config)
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

static void print_usage(const char *progname)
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
