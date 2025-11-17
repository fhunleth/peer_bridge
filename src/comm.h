#ifndef SRC_COMM_H
#define SRC_COMM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define COMM_MAX_PAYLOAD_SIZE 1024

enum frame_type {
    FRAME_TYPE_CTL_INVALID = 0x00,
    FRAME_TYPE_CTL_CONNECT = 0x01,
    FRAME_TYPE_CTL_CONNECT_ACK = 0x02,
    FRAME_TYPE_CTL_CONFIRM = 0x03,
    FRAME_TYPE_CTL_DISCONNECT = 0x04,
    FRAME_TYPE_CTL_DISCONNECT_ACK = 0x05,
    FRAME_TYPE_DATA_ACK = 0x06,
    FRAME_TYPE_RESERVED = 0x07,
    FRAME_TYPE_DATA_0 = 0x08, // User data channel 0
    FRAME_TYPE_DATA_1 = 0x09, // User data channel 1
    FRAME_TYPE_COUNT
};

struct comm;

// Initialize the communication structure.
int comm_init(struct comm *comm);

// True if it's ok to call comm_send_data.
// If false, then the caller should either buffer data, apply backpressure, or drop.
bool comm_ready_to_send(struct comm *comm);

// True if it's ok to call comm_process to receive data.
// If false, then caller should either buffer incoming data, apply backpressure, or drop.
// This will normally be true unless the application hasn't processed incoming data.
bool comm_ready_to_receive(struct comm *comm);

// Send data over the communication link.
int comm_send_data(struct comm *comm, const uint8_t *data, size_t len);

// Get the timeout (in milliseconds) until comm_process must be called.
int comm_next_timeout_ms(struct comm *comm);

// Process incoming data. If a timeout occurred, input_len should be zero.
int comm_process(struct comm *comm, int time_ms, const uint8_t *input, size_t input_len);

// Start trying to connect. Connection proceeds asynchronously and is reported via on_connected callback
// or by polling comm_ready_to_send().
int comm_connect(struct comm *comm);

// Gracefully disconnect from the peer.
int comm_disconnect(struct comm *comm);

#endif // SRC_COMM_H