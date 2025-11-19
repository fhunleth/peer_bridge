/*
 * test_peer_bridge - Test program for peer_bridge
 *
 * This program exercises the peer_bridge subprocess feature by creating
 * a chain of processes that send data through the framing protocol and
 * verify that data comes back intact.
 *
 * Architecture:
 *   Driver <-> peer_bridge (raw-to-link) <-> error-injector <-> peer_bridge (link-to-raw) <-> loopback
 *
 * Data flow:
 *   1. Driver writes raw test data
 *   2. First peer_bridge converts it to frames (raw-to-link mode)
 *   3. Error injector forwards frames bidirectionally (can inject errors both ways)
 *   4. Error injector spawns second peer_bridge which converts frames to raw data (link-to-raw mode)
 *   5. Loopback echoes raw data back
 *   6. Data flows back through the chain bidirectionally
 *   7. Driver verifies received data matches sent data (with 100ms timeout)
 *
 * Modes:
 *   driver (default)   - Run the full test by spawning the bridge chain
 *   error-injector     - Bidirectional passthrough for framed data (no error injection yet)
 *   loopback           - Echo raw data back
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
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <err.h>

#define MAX_FRAME_SIZE 1024
#define HEADER_SIZE 3
#define MAX_PAYLOAD_SIZE (MAX_FRAME_SIZE - HEADER_SIZE)
#define TEST_TIMEOUT_MS 1000
#define MAX_TEST_DATA_SIZE 256
#define DEFAULT_TOTAL_SIZE 1024
#define DEFAULT_CHUNK_SIZE 64

// Mode enumeration
typedef enum {
    MODE_DRIVER,
    MODE_ERROR_INJECTOR,
    MODE_LOOPBACK
} test_mode_t;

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

#define MAX_ERROR_SPECS 16

// Global error injection configuration
typedef struct {
    error_spec_t specs[MAX_ERROR_SPECS];
    size_t count;
} error_config_t;

// Global flag for signal handling
volatile sig_atomic_t running = 1;

void signal_handler(int signo) {
    (void)signo;
    running = 0;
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

// Forward declaration
pid_t spawn_process(char **args, int *stdin_fd, int *stdout_fd);

// Read with timeout (in milliseconds)
ssize_t read_with_timeout(int fd, uint8_t *buf, size_t count, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;

    int ret = poll(&pfd, 1, timeout_ms);
    if (ret < 0) {
        if (errno == EINTR) return 0;
        return -1;
    }
    if (ret == 0) {
        // Timeout
        errno = ETIMEDOUT;
        return -1;
    }

    return read(fd, buf, count);
}

// ============================================================================
// LOOPBACK MODE
// ============================================================================

int run_loopback(void) {
    uint8_t buf[MAX_PAYLOAD_SIZE];

    // Set stdin to non-blocking
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    struct pollfd fds[1];
    fds[0].fd = STDIN_FILENO;
    fds[0].events = POLLIN;

    while (running) {
        int ret = poll(fds, 1, 1000);

        if (ret < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            return -1;
        }

        if (ret == 0) continue;  // Timeout

        if (fds[0].revents & POLLIN) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read");
                    return -1;
                }
            } else if (n == 0) {
                // EOF
                break;
            } else {
                // Echo back
                if (write_all(STDOUT_FILENO, buf, n) < 0) {
                    perror("write");
                    return -1;
                }
            }
        }

        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            break;
        }
    }

    return 0;
}

// ============================================================================
// ERROR INJECTOR MODE
// ============================================================================

int run_error_injector(const error_config_t *error_config) {
    // The error injector needs to be bidirectional, so it spawns the next
    // stage in the chain and forwards data both ways

    // Spawn the next stage: peer_bridge --link-to-raw loopback
    char *next_args[] = {
        "../src/peer_bridge", "--link-to-raw", "--",
        "./test_peer_bridge", "--mode", "loopback",
        NULL
    };

    int next_stdin_fd, next_stdout_fd;
    pid_t next_pid = spawn_process(next_args, &next_stdin_fd, &next_stdout_fd);
    if (next_pid < 0) {
        fprintf(stderr, "Error injector: Failed to spawn next stage\n");
        return -1;
    }

    // Set all file descriptors to non-blocking
    int flags = fcntl(STDIN_FILENO, F_GETFL, 0);
    fcntl(STDIN_FILENO, F_SETFL, flags | O_NONBLOCK);

    flags = fcntl(next_stdout_fd, F_GETFL, 0);
    fcntl(next_stdout_fd, F_SETFL, flags | O_NONBLOCK);

    // Buffers for bidirectional forwarding
    uint8_t buf_forward[MAX_FRAME_SIZE];   // stdin -> next process
    uint8_t buf_backward[MAX_FRAME_SIZE];  // next process -> stdout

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

        // Forward direction: stdin -> next process stdin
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
                        perror("write to next stage");
                        break;
                    }
                }
            }
        }

        // Backward direction: next process stdout -> stdout
        if (fds[1].revents & POLLIN) {
            ssize_t n = read(next_stdout_fd, buf_backward, sizeof(buf_backward));
            if (n < 0) {
                if (errno != EAGAIN && errno != EWOULDBLOCK) {
                    perror("read from next stage");
                    break;
                }
            } else if (n == 0) {
                // EOF from next stage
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

// ============================================================================
// DRIVER MODE
// ============================================================================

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

// Get current time in milliseconds
uint64_t get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int run_driver_test(size_t total_size, size_t chunk_size, const error_config_t *error_config) {
    int ret = 0;
    pid_t bridge_pid = -1;
    int bridge_stdin_fd = -1;
    int bridge_stdout_fd = -1;

    fprintf(stderr, "Setting up test chain...\n");

    // Build the chain using peer_bridge subprocess feature:
    // driver <-> peer_bridge --raw-to-link [error-injector [peer_bridge --link-to-raw loopback]]
    //
    // The chain works as follows:
    // 1. Driver writes raw data to peer_bridge via stdio
    // 2. peer_bridge converts it to frames and sends to error_injector subprocess
    // 3. error_injector forwards frames to second peer_bridge (optionally injecting errors)
    // 4. Second peer_bridge converts frames to raw and sends raw to loopback via stdio
    // 5. loopback echoes raw data back via stdio
    // 6. Second peer_bridge converts returned raw data to frames and sends back to error_injector
    // 7. error_injector forwards frames back to first peer_bridge (optionally injecting errors)
    // 8. First peer_bridge converts frames to raw and sends raw data back to driver via stdio
    // 9. Driver verifies received data matches sent data

    // Build command line arguments for error injector
    char *bridge_args[64];  // Increase size to accommodate error injection args
    int arg_idx = 0;
    bridge_args[arg_idx++] = "../src/peer_bridge";
    bridge_args[arg_idx++] = "--raw-to-link";
    bridge_args[arg_idx++] = "--";
    bridge_args[arg_idx++] = "./test_peer_bridge";
    bridge_args[arg_idx++] = "--mode";
    bridge_args[arg_idx++] = "error-injector";

    // Add error injection parameters
    char inject_args[MAX_ERROR_SPECS][64];
    for (size_t i = 0; i < error_config->count && i < MAX_ERROR_SPECS; i++) {
        const error_spec_t *spec = &error_config->specs[i];
        switch (spec->type) {
        case ERROR_TYPE_INSERT:
            bridge_args[arg_idx++] = "--inject-insert";
            snprintf(inject_args[i], sizeof(inject_args[i]), "%zu:%u:%d",
                     spec->position, spec->value, spec->direction);
            bridge_args[arg_idx++] = inject_args[i];
            break;
        case ERROR_TYPE_MODIFY:
            bridge_args[arg_idx++] = "--inject-modify";
            snprintf(inject_args[i], sizeof(inject_args[i]), "%zu:%u:%d",
                     spec->position, spec->value, spec->direction);
            bridge_args[arg_idx++] = inject_args[i];
            break;
        case ERROR_TYPE_DELETE:
            bridge_args[arg_idx++] = "--inject-delete";
            snprintf(inject_args[i], sizeof(inject_args[i]), "%zu:%d",
                     spec->position, spec->direction);
            bridge_args[arg_idx++] = inject_args[i];
            break;
        }
    }
    bridge_args[arg_idx] = NULL;

    bridge_pid = spawn_process(bridge_args, &bridge_stdin_fd, &bridge_stdout_fd);
    if (bridge_pid < 0) {
        fprintf(stderr, "Failed to spawn peer_bridge chain\n");
        return -1;
    }
    fprintf(stderr, "Spawned peer_bridge chain (pid %d)\n", bridge_pid);

    // Give the chain a moment to fully initialize
    usleep(50000);  // 50ms

    // Allocate buffers for test
    uint8_t *test_data = malloc(total_size);
    uint8_t *recv_data = malloc(total_size);
    if (!test_data || !recv_data) {
        fprintf(stderr, "Failed to allocate test buffers\n");
        ret = -1;
        goto cleanup;
    }

    // Generate test pattern
    for (size_t i = 0; i < total_size; i++) {
        test_data[i] = (uint8_t)(i & 0xFF);
    }

    fprintf(stderr, "Testing with total_size=%zu, chunk_size=%zu (for reference only)...\n",
            total_size, chunk_size);

    // Set both stdin and stdout to non-blocking for concurrent I/O
    int flags = fcntl(bridge_stdin_fd, F_GETFL, 0);
    fcntl(bridge_stdin_fd, F_SETFL, flags | O_NONBLOCK);

    flags = fcntl(bridge_stdout_fd, F_GETFL, 0);
    fcntl(bridge_stdout_fd, F_SETFL, flags | O_NONBLOCK);

    // Use poll to handle bidirectional I/O concurrently
    // This prevents deadlock from pipe buffer exhaustion
    size_t sent = 0;
    size_t recv_len = 0;
    uint64_t start_time = get_time_ms();

    while ((sent < total_size || recv_len < total_size) && running) {
        struct pollfd fds[2];
        int nfds = 0;

        // Poll for write if we have more to send
        if (sent < total_size) {
            fds[nfds].fd = bridge_stdin_fd;
            fds[nfds].events = POLLOUT;
            nfds++;
        }

        // Poll for read if we expect more data
        if (recv_len < total_size) {
            fds[nfds].fd = bridge_stdout_fd;
            fds[nfds].events = POLLIN;
            nfds++;
        }

        uint64_t elapsed = get_time_ms() - start_time;
        int timeout = TEST_TIMEOUT_MS - (int)elapsed;
        if (timeout < 0) timeout = 0;

        int ret_poll = poll(fds, nfds, timeout);
        if (ret_poll < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            free(test_data);
            free(recv_data);
            ret = -1;
            goto cleanup;
        }

        if (ret_poll == 0) {
            fprintf(stderr, "timeout=%d ms\n", timeout);
            fprintf(stderr, "ERROR: Timeout (sent %zu/%zu, received %zu/%zu bytes)\n",
                    sent, total_size, recv_len, total_size);
            free(test_data);
            free(recv_data);
            ret = -1;
            goto cleanup;
        }

        // Check for write readiness
        if (sent < total_size) {
            if ((nfds >= 1 && fds[0].fd == bridge_stdin_fd && (fds[0].revents & POLLOUT)) ||
                (nfds >= 2 && fds[1].fd == bridge_stdin_fd && (fds[1].revents & POLLOUT))) {
                // Ready to write - write as much as we can
                // Note: chunk_size parameter only affects test reporting, not actual write size
                // The kernel/pipe buffer will naturally limit how much we can write
                ssize_t n = write(bridge_stdin_fd, test_data + sent, total_size - sent);
                if (n < 0) {
                    if (errno != EAGAIN && errno != EWOULDBLOCK) {
                        perror("write test data");
                        free(test_data);
                        free(recv_data);
                        ret = -1;
                        goto cleanup;
                    }
                    // Pipe full, continue to read
                } else if (n > 0) {
                    sent += n;
                }
            }
        }

        // Check for read readiness
        if (recv_len < total_size) {
            if ((nfds >= 1 && fds[0].fd == bridge_stdout_fd && (fds[0].revents & POLLIN)) ||
                (nfds >= 2 && fds[1].fd == bridge_stdout_fd && (fds[1].revents & POLLIN))) {
                // Ready to read
                ssize_t n = read(bridge_stdout_fd, recv_data + recv_len,
                                 total_size - recv_len);
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        // Continue
                    } else {
                        perror("read response");
                        free(test_data);
                        free(recv_data);
                        ret = -1;
                        goto cleanup;
                    }
                } else if (n == 0) {
                    fprintf(stderr, "ERROR: Unexpected EOF (sent %zu/%zu, received %zu/%zu bytes)\n",
                            sent, total_size, recv_len, total_size);
                    free(test_data);
                    free(recv_data);
                    ret = -1;
                    goto cleanup;
                } else {
                    recv_len += n;
                }
            }
        }
    }

    fprintf(stderr, "Sent %zu bytes, received %zu bytes\n", sent, recv_len);

    // Verify data
    if (recv_len != total_size) {
        fprintf(stderr, "ERROR: Length mismatch (sent %zu, received %zu)\n",
                total_size, recv_len);
        free(test_data);
        free(recv_data);
        ret = -1;
        goto cleanup;
    }

    if (memcmp(test_data, recv_data, total_size) != 0) {
        fprintf(stderr, "ERROR: Data mismatch!\n");
        fprintf(stderr, "First 16 bytes sent:     ");
        for (size_t i = 0; i < total_size && i < 16; i++) {
            fprintf(stderr, "%02x ", test_data[i]);
        }
        fprintf(stderr, "\nFirst 16 bytes received: ");
        for (size_t i = 0; i < recv_len && i < 16; i++) {
            fprintf(stderr, "%02x ", recv_data[i]);
        }
        fprintf(stderr, "\n");
        free(test_data);
        free(recv_data);
        ret = -1;
        goto cleanup;
    }

    fprintf(stderr, "\n=== SUCCESS: %zu bytes looped back correctly ===\n", total_size);
    free(test_data);
    free(recv_data);
    ret = 0;

cleanup:
    // Close file descriptors
    if (bridge_stdin_fd >= 0) close(bridge_stdin_fd);
    if (bridge_stdout_fd >= 0) close(bridge_stdout_fd);

    // Terminate child process and all its descendants
    if (bridge_pid > 0) {
        // Kill the entire process group
        kill(-bridge_pid, SIGTERM);
        waitpid(bridge_pid, NULL, 0);
    }

    return ret;
}

// ============================================================================
// MAIN
// ============================================================================

void print_usage(const char *progname) {
    fprintf(stderr, "Usage: %s [OPTIONS]\n\n", progname);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --mode MODE          Test mode (default: driver)\n");
    fprintf(stderr, "  --total-size SIZE    Total bytes to send (default: %d)\n", DEFAULT_TOTAL_SIZE);
    fprintf(stderr, "  --chunk-size SIZE    Bytes per write_all call (default: %d)\n", DEFAULT_CHUNK_SIZE);
    fprintf(stderr, "\nError injection (error-injector mode only):\n");
    fprintf(stderr, "  --inject-insert POS:VAL:DIR   Insert byte VAL at position POS (DIR: 0=fwd, 1=back)\n");
    fprintf(stderr, "  --inject-modify POS:VAL:DIR   Modify byte at POS to VAL (DIR: 0=fwd, 1=back)\n");
    fprintf(stderr, "  --inject-delete POS:DIR       Delete byte at POS (DIR: 0=fwd, 1=back)\n");
    fprintf(stderr, "\n  -h, --help           Show this help message\n\n");
    fprintf(stderr, "Modes:\n");
    fprintf(stderr, "  driver          - Run full test (default)\n");
    fprintf(stderr, "  error-injector  - Pass through framed data (with optional error injection)\n");
    fprintf(stderr, "  loopback        - Echo raw data back\n\n");
    fprintf(stderr, "Examples:\n");
    fprintf(stderr, "  # Inject a byte 0xFF at position 10 in forward direction\n");
    fprintf(stderr, "  %s --mode error-injector --inject-insert 10:255:0\n\n", progname);
    fprintf(stderr, "  # Modify byte at position 50 to 0xAB in backward direction\n");
    fprintf(stderr, "  %s --mode error-injector --inject-modify 50:171:1\n\n", progname);
    fprintf(stderr, "  # Delete byte at position 100 in forward direction\n");
    fprintf(stderr, "  %s --mode error-injector --inject-delete 100:0\n", progname);
}

int main(int argc, char *argv[]) {
    test_mode_t mode = MODE_DRIVER;
    size_t total_size = DEFAULT_TOTAL_SIZE;
    size_t chunk_size = DEFAULT_CHUNK_SIZE;
    error_config_t error_config = {0};

    // Parse arguments
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--mode") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --mode requires an argument\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
            if (strcmp(argv[i], "driver") == 0) {
                mode = MODE_DRIVER;
            } else if (strcmp(argv[i], "error-injector") == 0) {
                mode = MODE_ERROR_INJECTOR;
            } else if (strcmp(argv[i], "loopback") == 0) {
                mode = MODE_LOOPBACK;
            } else {
                fprintf(stderr, "Error: Unknown mode '%s'\n", argv[i]);
                print_usage(argv[0]);
                return 1;
            }
        } else if (strcmp(argv[i], "--total-size") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --total-size requires an argument\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
            char *endptr;
            long val = strtol(argv[i], &endptr, 10);
            if (*endptr != '\0' || val <= 0) {
                fprintf(stderr, "Error: Invalid total-size '%s'\n", argv[i]);
                return 1;
            }
            total_size = (size_t)val;
        } else if (strcmp(argv[i], "--chunk-size") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Error: --chunk-size requires an argument\n");
                print_usage(argv[0]);
                return 1;
            }
            i++;
            char *endptr;
            long val = strtol(argv[i], &endptr, 10);
            if (*endptr != '\0' || val <= 0) {
                fprintf(stderr, "Error: Invalid chunk-size '%s'\n", argv[i]);
                return 1;
            }
            chunk_size = (size_t)val;
        } else if (strcmp(argv[i], "--inject-insert") == 0) {
            if (i + 1 >= argc) {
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
            if (i + 1 >= argc) {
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
            if (i + 1 >= argc) {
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
            fprintf(stderr, "Error: Unknown option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    // Set up signal handlers
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGPIPE, SIG_IGN);

    int result;
    switch (mode) {
        case MODE_DRIVER:
            fprintf(stderr, "Running in DRIVER mode\n");
            fprintf(stderr, "Configuration: total_size=%zu, chunk_size=%zu\n",
                    total_size, chunk_size);
            if (error_config.count > 0) {
                fprintf(stderr, "Error injection will be applied by error-injector subprocess:\n");
                for (size_t i = 0; i < error_config.count; i++) {
                    const char *type_str = error_config.specs[i].type == ERROR_TYPE_INSERT ? "INSERT" :
                                          error_config.specs[i].type == ERROR_TYPE_MODIFY ? "MODIFY" : "DELETE";
                    const char *dir_str = error_config.specs[i].direction == 0 ? "forward" : "backward";
                    fprintf(stderr, "  %zu: %s at position %zu (%s)", i+1, type_str,
                            error_config.specs[i].position, dir_str);
                    if (error_config.specs[i].type != ERROR_TYPE_DELETE) {
                        fprintf(stderr, ", value=0x%02x", error_config.specs[i].value);
                    }
                    fprintf(stderr, "\n");
                }
            }
            result = run_driver_test(total_size, chunk_size, &error_config);
            break;
        case MODE_ERROR_INJECTOR:
            fprintf(stderr, "Running in ERROR-INJECTOR mode\n");
            if (error_config.count > 0) {
                fprintf(stderr, "Error injection enabled with %zu error(s):\n", error_config.count);
                for (size_t i = 0; i < error_config.count; i++) {
                    const char *type_str = error_config.specs[i].type == ERROR_TYPE_INSERT ? "INSERT" :
                                          error_config.specs[i].type == ERROR_TYPE_MODIFY ? "MODIFY" : "DELETE";
                    const char *dir_str = error_config.specs[i].direction == 0 ? "forward" : "backward";
                    fprintf(stderr, "  %zu: %s at position %zu (%s)", i+1, type_str,
                            error_config.specs[i].position, dir_str);
                    if (error_config.specs[i].type != ERROR_TYPE_DELETE) {
                        fprintf(stderr, ", value=0x%02x", error_config.specs[i].value);
                    }
                    fprintf(stderr, "\n");
                }
            }
            result = run_error_injector(&error_config);
            break;
        case MODE_LOOPBACK:
            fprintf(stderr, "Running in LOOPBACK mode\n");
            result = run_loopback();
            break;
        default:
            fprintf(stderr, "Error: Invalid mode\n");
            return 1;
    }

    return result == 0 ? 0 : 1;
}
