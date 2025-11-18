/*
 * comm.h - Communication/logging module for peer_bridge
 *
 * Provides configurable logging functionality with support for:
 * - Disabled logging (default)
 * - Logging to stderr
 * - Logging to a file
 */

#ifndef COMM_H
#define COMM_H

#include <stdio.h>

// Logging destinations
typedef enum {
    LOG_DEST_OFF,     // No logging (default)
    LOG_DEST_STDERR,  // Log to stderr
    LOG_DEST_FILE     // Log to a file
} log_dest_t;

// Initialize the logging system
// dest: Logging destination
// filepath: Path to log file (only used if dest == LOG_DEST_FILE)
// Returns: 0 on success, -1 on error
int comm_init(log_dest_t dest, const char *filepath);

// Close the logging system
void comm_close(void);

// Log a message (printf-style formatting)
// This handles the printf formatting internally
void comm_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#endif // COMM_H
