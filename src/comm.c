/*
 * comm.c - Communication/logging module for peer_bridge
 */

#include "comm.h"
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static log_dest_t log_destination = LOG_DEST_OFF;
static FILE *log_file = NULL;

// Initialize the logging system
int comm_init(log_dest_t dest, const char *filepath) {
    // Close any existing log file
    comm_close();
    
    log_destination = dest;
    
    if (dest == LOG_DEST_FILE) {
        if (!filepath) {
            fprintf(stderr, "Error: Log file path required for file logging\n");
            return -1;
        }
        
        log_file = fopen(filepath, "a");
        if (!log_file) {
            perror("fopen log file");
            return -1;
        }
    }
    
    return 0;
}

// Close the logging system
void comm_close(void) {
    if (log_file) {
        fclose(log_file);
        log_file = NULL;
    }
    log_destination = LOG_DEST_OFF;
}

// Log a message with printf-style formatting
void comm_log(const char *format, ...) {
    if (log_destination == LOG_DEST_OFF) {
        return;
    }
    
    FILE *output = NULL;
    if (log_destination == LOG_DEST_STDERR) {
        output = stderr;
    } else if (log_destination == LOG_DEST_FILE && log_file) {
        output = log_file;
    }
    
    if (!output) {
        return;
    }
    
    va_list args;
    va_start(args, format);
    vfprintf(output, format, args);
    va_end(args);
    
    // Flush to ensure messages are written immediately
    fflush(output);
}
