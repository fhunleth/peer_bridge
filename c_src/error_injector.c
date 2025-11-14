// SPDX-FileCopyrightText: 2025 Frank Hunleth
//
// SPDX-License-Identifier: Apache-2.0
//

// error_injector - Bidirectional error injection proxy for testing
//
// This program sits between two peer_bridge instances and can inject
// transmission errors (insert, modify, delete bytes) to test the protocol's
// error handling and recovery mechanisms.
//
// Architecture:
//   stdin/stdout <-> error_injector <-> subprocess (via pipe)
//
// Data flow:
//   1. Forwards data from stdin to subprocess stdin (optionally injecting errors)
//   2. Forwards data from subprocess stdout to stdout (optionally injecting errors)
//
// Usage:
//   error_injector [OPTIONS] -- <command> [args...]
//
// Options:
//   --inject-insert POS:VAL:DIR   Insert byte VAL at position POS (DIR: 0=fwd, 1=back)
//   --inject-modify POS:VAL:DIR   Modify byte at POS to VAL (DIR: 0=fwd, 1=back)
//   --inject-delete POS:DIR       Delete byte at POS (DIR: 0=fwd, 1=back)
//   -h, --help                    Show this help message
//
// The '--' separator distinguishes error_injector options from the subprocess command.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <err.h>

#define MAX_FRAME_SIZE 1024
#define MAX_ERROR_SPECS 16

// Error injection types
typedef enum {
    ERROR_TYPE_INSERT,
    ERROR_TYPE_MODIFY,
    ERROR_TYPE_DELETE
} error_type_t;

// Error injection specification
typedef struct {
    error_type_t type;
    size_t position;        // Byte position where error should be injected
    uint8_t value;          // For MODIFY: new byte value, for INSERT: byte to insert
    int direction;          // 0 = forward, 1 = backward
} error_spec_t;

// Global error injection configuration
typedef struct {
    error_spec_t specs[MAX_ERROR_SPECS];
    size_t count;
} error_config_t;

// Global flag for signal handling
volatile sig_atomic_t running = 1;

void signal_handler(int signo)
{
    (void)signo;
    running = 0;
}

// Write all data to fd, handling partial writes
ssize_t write_all(int fd, const uint8_t *buf, size_t count)
{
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

// Spawn a subprocess and return stdin/stdout fds
pid_t spawn_process(char **args, int *stdin_fd, int *stdout_fd)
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
        // Create a new process group so we can kill all descendants
        setpgid(0, 0);

        close(stdin_pipe[1]);
        close(stdout_pipe[0]);

        dup2(stdin_pipe[0], STDIN_FILENO);
        dup2(stdout_pipe[1], STDOUT_FILENO);

        close(stdin_pipe[0]);
        close(stdout_pipe[1]);

        execvp(args[0], args);
        err(EXIT_FAILURE, "execvp failed when running '%s'", args[0]);
    }

    // Parent process
    close(stdin_pipe[0]);
    close(stdout_pipe[1]);

    *stdin_fd = stdin_pipe[1];
    *stdout_fd = stdout_pipe[0];

    return pid;
}

int run_error_injector(const error_config_t *error_config, char **subprocess_args)
{
    // Spawn the subprocess
    int next_stdin_fd, next_stdout_fd;
    pid_t next_pid = spawn_process(subprocess_args, &next_stdin_fd, &next_stdout_fd);
    if (next_pid < 0) {
        fprintf(stderr, "Error injector: Failed to spawn subprocess\n");
        return -1;
    }

    // Set all file descriptors to non-blocking
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    flags = fcntl(next_stdout_fd, F_GETFL, 0);
    fcntl(next_stdout_fd, F_SETFL, flags | O_NONBLOCK);

    // Buffers for bidirectional forwarding
    uint8_t buf_forward[MAX_FRAME_SIZE];   // stdin -> subprocess
    uint8_t buf_backward[MAX_FRAME_SIZE];  // subprocess -> stdout

    // Byte counters for error injection
    size_t forward_byte_count = 0;
    size_t backward_byte_count = 0;

    // Track which errors have been applied
    int errors_applied[MAX_ERROR_SPECS] = {0};

    // Setup poll for bidirectional communication
    struct pollfd fds[2];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;
    fds[1].fd = next_stdout_fd;
    fds[1].events = POLLIN;

    while (running) {
        int ret = poll(fds, 2, 1000);

        if (ret < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        if (ret == 0) continue;  // Timeout

        // Forward direction: stdin -> subprocess stdin
        if (fds[0].revents & POLLIN) {
            ssize_t n = read(STDIN_FILENO, buf_forward, sizeof(buf_forward));
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read stdin");
                    break;
                }
            } else if (n == 0) {
                // EOF on stdin
                break;
            } else {
                // Process buffer with error injection
                uint8_t output_buf[MAX_FRAME_SIZE * 2];  // Allow for insertions
                size_t output_len = 0;

                for (ssize_t i = 0; i < n; i++) {
                    size_t current_pos = forward_byte_count;
                    forward_byte_count++;

                    // Check for error injection at this position
                    int error_injected = 0;
                    for (size_t e = 0; e < error_config->count; e++) {
                        if (errors_applied[e]) continue;
                        if (error_config->specs[e].direction != 0) continue;  // Not forward

                        if (error_config->specs[e].position == current_pos) {
                            errors_applied[e] = 1;
                            fprintf(stderr, "Error injector (forward): ");

                            switch (error_config->specs[e].type) {
                            case ERROR_TYPE_INSERT:
                                fprintf(stderr, "INSERT byte 0x%02x at position %zu\n",
                                        error_config->specs[e].value, current_pos);
                                // Insert the specified byte before the current byte
                                output_buf[output_len++] = error_config->specs[e].value;
                                output_buf[output_len++] = buf_forward[i];
                                error_injected = 1;
                                break;

                            case ERROR_TYPE_MODIFY:
                                fprintf(stderr, "MODIFY byte at position %zu from 0x%02x to 0x%02x\n",
                                        current_pos, buf_forward[i], error_config->specs[e].value);
                                output_buf[output_len++] = error_config->specs[e].value;
                                error_injected = 1;
                                break;

                            case ERROR_TYPE_DELETE:
                                fprintf(stderr, "DELETE byte 0x%02x at position %zu\n",
                                        buf_forward[i], current_pos);
                                // Don't copy this byte
                                error_injected = 1;
                                break;
                            }
                            break;  // Only apply one error per byte
                        }
                    }

                    // If no error was injected, copy byte normally
                    if (!error_injected) {
                        output_buf[output_len++] = buf_forward[i];
                    }
                }

                if (output_len > 0) {
                    if (write_all(next_stdin_fd, output_buf, output_len) < 0) {
                        perror("write to subprocess");
                        break;
                    }
                }
            }
        }

        // Backward direction: subprocess stdout -> stdout
        if (fds[1].revents & POLLIN) {
            ssize_t n = read(next_stdout_fd, buf_backward, sizeof(buf_backward));
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read from subprocess");
                    break;
                }
            } else if (n == 0) {
                // EOF from subprocess
                break;
            } else {
                // Process buffer with error injection
                uint8_t output_buf[MAX_FRAME_SIZE * 2];  // Allow for insertions
                size_t output_len = 0;

                for (ssize_t i = 0; i < n; i++) {
                    size_t current_pos = backward_byte_count;
                    backward_byte_count++;

                    // Check for error injection at this position
                    int error_injected = 0;
                    for (size_t e = 0; e < error_config->count; e++) {
                        if (errors_applied[e]) continue;
                        if (error_config->specs[e].direction != 1) continue;  // Not backward

                        if (error_config->specs[e].position == current_pos) {
                            errors_applied[e] = 1;
                            fprintf(stderr, "Error injector (backward): ");

                            switch (error_config->specs[e].type) {
                            case ERROR_TYPE_INSERT:
                                fprintf(stderr, "INSERT byte 0x%02x at position %zu\n",
                                        error_config->specs[e].value, current_pos);
                                output_buf[output_len++] = error_config->specs[e].value;
                                output_buf[output_len++] = buf_backward[i];
                                error_injected = 1;
                                break;

                            case ERROR_TYPE_MODIFY:
                                fprintf(stderr, "MODIFY byte at position %zu from 0x%02x to 0x%02x\n",
                                        current_pos, buf_backward[i], error_config->specs[e].value);
                                output_buf[output_len++] = error_config->specs[e].value;
                                error_injected = 1;
                                break;

                            case ERROR_TYPE_DELETE:
                                fprintf(stderr, "DELETE byte 0x%02x at position %zu\n",
                                        buf_backward[i], current_pos);
                                error_injected = 1;
                                break;
                            }
                            break;  // Only apply one error per byte
                        }
                    }

                    // If no error was injected, copy byte normally
                    if (!error_injected) {
                        output_buf[output_len++] = buf_backward[i];
                    }
                }

                if (output_len > 0) {
                    if (write_all(STDOUT_FILENO, output_buf, output_len) < 0) {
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
    close(next_stdin_fd);
    close(next_stdout_fd);
    // Kill the entire process group
    kill(-next_pid, SIGTERM);
    waitpid(next_pid, NULL, 0);

    return 0;
}

void print_usage(const char *progname)
{
    fprintf(stderr, "Usage: %s [OPTIONS] -- <command> [args...]\n\n", progname);
    fprintf(stderr, "Bidirectional error injection proxy for testing.\n\n");
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --inject-insert POS:VAL:DIR   Insert byte VAL at position POS\n");
    fprintf(stderr, "  --inject-modify POS:VAL:DIR   Modify byte at POS to VAL\n");
    fprintf(stderr, "  --inject-delete POS:DIR       Delete byte at POS\n");
    fprintf(stderr, "                                DIR: 0=forward, 1=backward\n");
    fprintf(stderr, "  -h, --help                    Show this help message\n\n");
    fprintf(stderr, "The '--' separator is required and distinguishes error_injector options\n");
    fprintf(stderr, "from the subprocess command.\n\n");
    fprintf(stderr, "Examples:\n");
    fprintf(stderr, "  # Pass through without errors\n");
    fprintf(stderr, "  %s -- cat\n\n", progname);
    fprintf(stderr, "  # Inject a byte 0xFF at position 10 in forward direction\n");
    fprintf(stderr, "  %s --inject-insert 10:255:0 -- cat\n\n", progname);
    fprintf(stderr, "  # Chain with peer_bridge\n");
    fprintf(stderr, "  %s --inject-modify 50:171:1 -- peer_bridge --link-to-raw -- cat\n", progname);
}

int main(int argc, char *argv[])
{
    error_config_t error_config = {0};
    char **subprocess_args = NULL;

    // Parse arguments looking for '--' separator
    int separator_idx = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            separator_idx = i;
            break;
        }
    }

    if (separator_idx < 0) {
        fprintf(stderr, "Error: Missing '--' separator before subprocess command\n\n");
        print_usage(argv[0]);
        return 1;
    }

    if (separator_idx + 1 >= argc) {
        fprintf(stderr, "Error: No subprocess command specified after '--'\n\n");
        print_usage(argv[0]);
        return 1;
    }

    // Parse error injection options (before '--')
    for (int i = 1; i < separator_idx; i++) {
        if (strcmp(argv[i], "--inject-insert") == 0) {
            if (i + 1 >= separator_idx) {
                fprintf(stderr, "Error: --inject-insert requires an argument\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
            if (error_config.count >= MAX_ERROR_SPECS) {
                fprintf(stderr, "Error: Too many error specs (max %d)\n", MAX_ERROR_SPECS);
                return 1;
            }
            unsigned long pos, val, dir;
            if (sscanf(argv[i], "%lu:%lu:%lu", &pos, &val, &dir) != 3) {
                fprintf(stderr, "Error: Invalid format for --inject-insert (expected POS:VAL:DIR)\n");
                return 1;
            }
            error_config.specs[error_config.count].type = ERROR_TYPE_INSERT;
            error_config.specs[error_config.count].position = (size_t)pos;
            error_config.specs[error_config.count].value = (uint8_t)val;
            error_config.specs[error_config.count].direction = (int)dir;
            error_config.count++;
        } else if (strcmp(argv[i], "--inject-modify") == 0) {
            if (i + 1 >= separator_idx) {
                fprintf(stderr, "Error: --inject-modify requires an argument\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
            if (error_config.count >= MAX_ERROR_SPECS) {
                fprintf(stderr, "Error: Too many error specs (max %d)\n", MAX_ERROR_SPECS);
                return 1;
            }
            unsigned long pos, val, dir;
            if (sscanf(argv[i], "%lu:%lu:%lu", &pos, &val, &dir) != 3) {
                fprintf(stderr, "Error: Invalid format for --inject-modify (expected POS:VAL:DIR)\n");
                return 1;
            }
            error_config.specs[error_config.count].type = ERROR_TYPE_MODIFY;
            error_config.specs[error_config.count].position = (size_t)pos;
            error_config.specs[error_config.count].value = (uint8_t)val;
            error_config.specs[error_config.count].direction = (int)dir;
            error_config.count++;
        } else if (strcmp(argv[i], "--inject-delete") == 0) {
            if (i + 1 >= separator_idx) {
                fprintf(stderr, "Error: --inject-delete requires an argument\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
            if (error_config.count >= MAX_ERROR_SPECS) {
                fprintf(stderr, "Error: Too many error specs (max %d)\n", MAX_ERROR_SPECS);
                return 1;
            }
            unsigned long pos, dir;
            if (sscanf(argv[i], "%lu:%lu", &pos, &dir) != 2) {
                fprintf(stderr, "Error: Invalid format for --inject-delete (expected POS:DIR)\n");
                return 1;
            }
            error_config.specs[error_config.count].type = ERROR_TYPE_DELETE;
            error_config.specs[error_config.count].position = (size_t)pos;
            error_config.specs[error_config.count].value = 0;
            error_config.specs[error_config.count].direction = (int)dir;
            error_config.count++;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Error: Unknown option '%s'\n\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    // Get subprocess command (after '--')
    subprocess_args = &argv[separator_idx + 1];

    // Set up signal handlers
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    if (error_config.count > 0) {
        fprintf(stderr, "Error injection enabled with %zu error(s):\n", error_config.count);
        for (size_t i = 0; i < error_config.count; i++) {
            const char *type_str = error_config.specs[i].type == ERROR_TYPE_INSERT ? "INSERT" :
                                   error_config.specs[i].type == ERROR_TYPE_MODIFY ? "MODIFY" : "DELETE";
            const char *dir_str = error_config.specs[i].direction == 0 ? "forward" : "backward";
            fprintf(stderr, "  %zu: %s at position %zu (%s)", i + 1, type_str,
                    error_config.specs[i].position, dir_str);
            if (error_config.specs[i].type != ERROR_TYPE_DELETE) {
                fprintf(stderr, ", value=0x%02x", error_config.specs[i].value);
            }
            fprintf(stderr, "\n");
        }
    }

    int result = run_error_injector(&error_config, subprocess_args);
    return result == 0 ? 0 : 1;
}
