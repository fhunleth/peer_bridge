// SPDX-FileCopyrightText: 2025 Frank Hunleth
//
// SPDX-License-Identifier: Apache-2.0
//
#ifndef SRC_COMM_H
#define SRC_COMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>

#define COMM_MAX_PAYLOAD_SIZE 254 // Can't be SOF1 (0xff)

struct comm;

struct comm_stats {
    int tx_data_frames;
    int rx_data_frames;
    int tx_control_frames;
    int rx_control_frames;
    int retransmits;
    int header_crc_errors;
    int payload_crc_errors;
    int invalid_type_seq;
    int invalid_length;
    int frame_timeouts;
    int ack_timeouts;
    int connect_attempts;
    int disconnects;
};

struct comm_config {
    int frame_timeout_ms;
    int ack_timeout_ms;
    int keepalive_interval_ms;
    int max_retries;

    // User-defined cookie passed to callbacks
    void *cookie;

    // Callback when the communication link is established
    void (*on_connected)(void *cookie);

    // Callback when application data is received. Return <0 on error.
    int (*on_link_data)(void *cookie, int channel, const uint8_t *data, size_t len);

    // Callback when the connection is closed either intentionally or due to error
    void (*on_disconnected)(void *cookie);

    // Write bytes to the raw side. All bytes should be written. Return <0 on error.
    // Note that the number of bytes written are throttled by waiting for acknowledgements
    // and retransmission times.
    int (*write_raw_data)(void *cookie, const uint8_t *data, size_t len);

    // Return the current time in milliseconds. Must be monotonic.
    uint64_t (*get_time_ms)(void *cookie);

    // Custom logging function. Defaults to NULL (disabled).
    // The fmt string and va_list args are passed to this function for formatting.
    void (*log)(void *cookie, const char *fmt, va_list args);
};

// Initialize the communication structure.
struct comm *comm_alloc(const struct comm_config *config);
void comm_free(struct comm *comm);

// True if it's ok to call comm_send_data.
// If false, then the caller should either buffer data, apply backpressure, or drop.
bool comm_ready_to_send(struct comm *comm);

// Send data over the communication link.
int comm_send_data(struct comm *comm, int channel, const uint8_t *data, size_t len);

// Return conditions for setting up poll() or select()
int comm_prepare_to_wait(struct comm *comm, bool *wait_for_link_ready, int *timeout_ms);

// Process incoming data. If a timeout occurred, input_len should be zero.
int comm_process(struct comm *comm, const uint8_t *input, size_t input_len);

// Start trying to connect. Connection proceeds asynchronously and is reported via on_connected callback
// or by polling comm_ready_to_send().
int comm_connect(struct comm *comm);

// Gracefully disconnect from the peer.
int comm_disconnect(struct comm *comm);

// Get communication statistics.
void comm_get_stats(struct comm *comm, struct comm_stats *stats);

#endif // SRC_COMM_H
