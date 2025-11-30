// SPDX-FileCopyrightText: 2025 Frank Hunleth
//
// SPDX-License-Identifier: Apache-2.0
//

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
#include <time.h>
#include <stdarg.h>

#include "comm.h"

typedef struct {
    bool link_to_raw;
    bool print_stats;
    char *device_path;
    char **subprocess_args;
    int subprocess_argc;
    char *log_file_path;
    bool log_to_stderr;
} bridge_config_t;

struct bridge_state {
    int link_side_read_fd;
    int link_side_write_fd;
    int raw_side_read_fd;
    int raw_side_write_fd;
    const char *log_file_path;  // For file logging
};

// Global flag for signal handling
static volatile sig_atomic_t running = 1;

// Global terminal state for restoration
static struct termios stdin_original_termios;
static bool stdin_termios_saved = false;

static void signal_handler(int signo)
{
    (void)signo;
    running = 0;
}

// Restore stdin terminal settings
static void restore_stdin_termios(void)
{
    if (stdin_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &stdin_original_termios);
        stdin_termios_saved = false;
    }
}

static int set_stdin_raw(void)
{
    // Only apply to terminals
    if (!isatty(STDIN_FILENO))
        return 0;

    if (tcgetattr(STDIN_FILENO, &stdin_original_termios) < 0) {
        perror("tcgetattr stdin");
        return -1;
    }
    stdin_termios_saved = true;

    struct termios raw = stdin_original_termios;
    cfmakeraw(&raw);

    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) < 0) {
        perror("tcsetattr stdin");
        return -1;
    }

    // Register cleanup handler
    atexit(restore_stdin_termios);

    return 0;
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

static int handle_link_data(void *cookie, int channel, const uint8_t *data, size_t len)
{
    struct bridge_state *state = (struct bridge_state *)cookie;

    switch (channel) {
    case 0:
        return write_all(state->link_side_write_fd, data, len);
    case 1:
        return write_all(STDERR_FILENO, data, len);
    default:
        fprintf(stderr, "Received unexpected data frame channel %d, length %zu\n", channel, len);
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

// Logging to stderr
static void log_to_stderr_callback(void *cookie, const char *fmt, va_list args)
{
    (void)cookie;
    vfprintf(stderr, fmt, args);
}

// Logging to file
static void log_to_file_callback(void *cookie, const char *fmt, va_list args)
{
    struct bridge_state *state = (struct bridge_state *)cookie;
    FILE *log_file = fopen(state->log_file_path, "a");
    if (log_file) {
        vfprintf(log_file, fmt, args);
        fclose(log_file);
    }
}

// Open and configure a TTY device
static int open_tty(const char *path)
{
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
static int spawn_subprocess(char **args, int *stdin_fd, int *stdout_fd)
{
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

    // Set stdin to raw mode if it's a terminal
    if (set_stdin_raw() < 0) {
        return -1;
    }

    // Open device or spawn subprocess
    if (config->device_path) {
        device_read_fd = device_write_fd = open_tty(config->device_path);
        if (device_read_fd < 0) {
            return -1;
        }
    } else if (config->subprocess_args) {
        if (!config->link_to_raw) {
            // Add `-user peer` to arguments
            char **new_args = malloc((config->subprocess_argc + 2) * sizeof(char *));
            memcpy(&new_args[0], config->subprocess_args, config->subprocess_argc * sizeof(char *));
            new_args[config->subprocess_argc] = "-user";
            new_args[config->subprocess_argc + 1] = "peer";
            new_args[config->subprocess_argc + 2] = NULL;
            config->subprocess_args = new_args;
            config->subprocess_argc += 2;
        }
        pid = spawn_subprocess(config->subprocess_args, &device_write_fd, &device_read_fd);
        if (pid < 0) {
            return -1;
        }
    } else {
        fprintf(stderr, "Error: No device or subprocess specified\n");
        return -1;
    }

    if (config->link_to_raw) {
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

    // Set log file path in state if needed
    state.log_file_path = config->log_file_path;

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

    // Set up logging based on config
    if (config->log_to_stderr) {
        comm_config.log = log_to_stderr_callback;
    } else if (config->log_file_path) {
        comm_config.log = log_to_file_callback;
    }

    struct comm *comm = comm_alloc(&comm_config);
    comm_connect(comm);

    uint8_t buf[COMM_MAX_PAYLOAD_SIZE];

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

        if (fds[0].revents & POLLIN) {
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
                comm_send_data(comm, 0, buf, n);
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
    if (config->print_stats) {
        struct comm_stats stats;
        comm_get_stats(comm, &stats);
        fprintf(stderr, "\n=== Communication Statistics ===\n");
        fprintf(stderr, "TX Data Frames:      %d\n", stats.tx_data_frames);
        fprintf(stderr, "RX Data Frames:      %d\n", stats.rx_data_frames);
        fprintf(stderr, "TX Control Frames:   %d\n", stats.tx_control_frames);
        fprintf(stderr, "RX Control Frames:   %d\n", stats.rx_control_frames);
        fprintf(stderr, "Retransmits:         %d\n", stats.retransmits);
        fprintf(stderr, "Header CRC Errors:   %d\n", stats.header_crc_errors);
        fprintf(stderr, "Payload CRC Errors:  %d\n", stats.payload_crc_errors);
        fprintf(stderr, "Invalid Type/Seq:    %d\n", stats.invalid_type_seq);
        fprintf(stderr, "Invalid Length:      %d\n", stats.invalid_length);
        fprintf(stderr, "Frame Timeouts:      %d\n", stats.frame_timeouts);
        fprintf(stderr, "ACK Timeouts:        %d\n", stats.ack_timeouts);
        fprintf(stderr, "Connect Attempts:    %d\n", stats.connect_attempts);
        fprintf(stderr, "Disconnects:         %d\n", stats.disconnects);
    }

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

    restore_stdin_termios();

    return 0;
}

static void print_usage(const char *progname)
{
    fprintf(stderr, "Usage: %s [OPTIONS] [command...]\n\n", progname);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --raw-to-link  stdin/stdout is raw (convert to link protocol for device/subprocess)\n");
    fprintf(stderr, "  --link-to-raw  stdin/stdout uses frames (convert to raw for device/subprocess, default)\n");
    fprintf(stderr, "  -d, --device DEVICE  Use TTY device instead of subprocess\n");
    fprintf(stderr, "  --print-stats  Print communication statistics on exit\n");
    fprintf(stderr, "  --log-stderr   Enable logging to stderr\n");
    fprintf(stderr, "  --log-file FILE  Enable logging to file\n");
    fprintf(stderr, "  -h, --help     Show this help message\n\n");
    fprintf(stderr, "If no options are provided, runs in link-to-raw mode with the specified command.\n");
}

int main(int argc, char *argv[])
{
    bridge_config_t config = {
        .link_to_raw = false,
        .print_stats = false,
        .device_path = NULL,
        .subprocess_args = NULL,
        .subprocess_argc = 0,
        .log_file_path = NULL,
        .log_to_stderr = false
    };

    // Parse options manually to avoid consuming subprocess arguments
    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "--raw-to-link") == 0) {
            config.link_to_raw = true;
            i++;
        } else if (strcmp(argv[i], "--link-to-raw") == 0) {
            config.link_to_raw = false;
            i++;
        } else if (strcmp(argv[i], "--print-stats") == 0) {
            config.print_stats = true;
            i++;
        } else if (strcmp(argv[i], "--log-stderr") == 0) {
            config.log_to_stderr = true;
            i++;
        } else if (strcmp(argv[i], "--log-file") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: %s requires an argument\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            }
            config.log_file_path = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--device") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: %s requires an argument\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            }
            config.device_path = argv[i + 1];
            i += 2;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--") == 0) {
            // Explicit separator - skip it and treat rest as command
            i++;
            break;
        } else {
            // First non-option argument - treat this and everything after as command
            break;
        }
    }

    // Remaining arguments are subprocess command
    if (i < argc && !config.device_path) {
        config.subprocess_args = &argv[i];
        config.subprocess_argc = argc - i;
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
