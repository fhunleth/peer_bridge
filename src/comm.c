#include "comm.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define COMM_MAX_OVERHEAD 10  // Estimated max overhead for framing

/// The value for the first start of frame byte.
#define MB_FRAME_SOF1 (0x55)
/// The value for the second start of frame nibble.
#define MB_FRAME_SOF2 (0x00)

enum link_state {
    LINK_STATE_SCANNING,
    LINK_STATE_READING_HEADER,
    LINK_STATE_READING_PAYLOAD
};

struct link_data {
    enum link_state state;
    uint8_t rx_buffer[COMM_MAX_PAYLOAD_SIZE];
    uint8_t tx_buffer[COMM_MAX_PAYLOAD_SIZE];
    size_t rx_pos;
    size_t rx_len;
    size_t tx_pos;
    size_t tx_len;
    int next_timeout_ms;
};

enum transport_state {
    TS_CONNECTING = 0x10,
    TS_CONFIRMING = 0x20,
    TS_IDLE = 0x30,
    TS_WAITING_FOR_ACK = 0x40,
    TS_CLOSING = 0x50,
    TS_CLOSED = 0x60
};

enum transport_event {
    TE_RECEIVED_CONNECT = 0x01,
    TE_RECEIVED_CONNECT_ACK = 0x02,
    TE_RECEIVED_CONFIRM = 0x04,
    TE_RECEIVED_DISCONNECT = 0x05,
    TE_RECEIVED_DISCONNECT_ACK = 0x06,
    TE_RECEIVED_DATA_ACK = 0x07,
    TE_RECEIVED_DATA = 0x08,
    TE_CONNECT,
    TE_DISCONNECT,
    TE_TIMEOUT = 0x03
};

struct transport_data {
    enum transport_state state;
    uint8_t next_rx_id;
    uint8_t next_tx_id;
    int next_timeout_ms;
    int retry_count;
};

struct comm {
    struct comm_config config;
    struct link_data link;
    struct transport_data transport;
};

// Calculate CRC16-CCITT checksum
static uint16_t crc16(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i] << 8;
        for (int j = 0; j < 8; j++) {
            if (crc & 0x8000) {
                crc = (crc << 1) ^ 0x1021;
            } else {
                crc <<= 1;
            }
        }
    }
    return crc;
}

static uint32_t crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            if (crc & 1) {
                crc = (crc >> 1) ^ 0xEDB88320;
            } else {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

static void default_log(void *cookie, const char *fmt, ...)
{
    (void)cookie;
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
}

// Encode a control or data frame and return the number of bytes
static int encode_frame(enum frame_type frame_type,
                        uint8_t sequence_number,
                        const uint8_t *data,
                        size_t len,
                        uint8_t *out_buf) {
    out_buf[0] = MB_FRAME_SOF1;
    out_buf[1] = MB_FRAME_SOF2;
    out_buf[2] = (frame_type << 4) | (sequence_number & 0x0f);
    out_buf[3] = len;
    uint16_t crc = crc16(&out_buf[2], 2);
    out_buf[4] = (crc >> 8) & 0xFF;
    out_buf[5] = crc & 0xFF;

    if (len > 0) {
        memcpy(out_buf + 6, data, len);
        uint32_t data_crc = crc32(data, len);
        out_buf[6 + len] = (data_crc >> 24) & 0xFF;
        out_buf[7 + len] = (data_crc >> 16) & 0xFF;
        out_buf[8 + len] = (data_crc >> 8) & 0xFF;
        out_buf[9 + len] = data_crc & 0xFF;
        return 10 + len;
    } else {
        return 6;
    }
}

static void queue_frame(struct comm *comm, enum frame_type frame_type, uint8_t sequence_number,
                        const uint8_t *data, size_t len)
{
    size_t max_frame_size = sizeof(comm->link.tx_buffer) - comm->link.tx_len;
    if (len + COMM_MAX_OVERHEAD > max_frame_size) {
        comm->config.log(comm, "Error: Frame too large to queue (%zu bytes)\n", len);
        return;
    }

    int encoded_len = encode_frame(frame_type,
                 sequence_number,
                 data, len,
                 &comm->link.tx_buffer[comm->link.tx_len]);
    comm->link.tx_len += encoded_len;
}


static void handle_transport_event(struct comm *comm, enum transport_event event)
{
    switch (comm->transport.state | event) {
    case TS_CONNECTING | TE_TIMEOUT:
        // TODO: Send connect_req message
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        break;
    case TS_CONNECTING | TE_RECEIVED_CONNECT_ACK:
        // TODO: Send confirm message
        comm->transport.next_tx_id = 0;
        comm->transport.next_rx_id = 0;
        comm->transport.next_timeout_ms = comm->config.keepalive_interval_ms;
        comm->transport.state = TS_IDLE;
        break;
    case TS_CONNECTING | TE_RECEIVED_CONNECT:
        // TODO: Send connect_ack message
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        comm->transport.state = TS_CONFIRMING;
        break;
    case TS_CONNECTING | TE_DISCONNECT:
        // TODO: Send disconnect message
        comm->transport.state = TS_CLOSED;
        comm->transport.next_timeout_ms = -1;
        break;
    case TS_CONNECTING | TE_CONNECT: break;
    case TS_CONNECTING | TE_RECEIVED_DATA: break;
    case TS_CONNECTING | TE_RECEIVED_DATA_ACK: break;

    case TS_CONFIRMING | TE_RECEIVED_CONFIRM:
        comm->transport.next_tx_id = 0;
        comm->transport.next_rx_id = 0;
        comm->transport.next_timeout_ms = comm->config.keepalive_interval_ms;
        comm->transport.state = TS_IDLE;
        break;
    case TS_CONFIRMING | TE_TIMEOUT:
        // TODO: Resend connect_ack message
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        break;
    case TS_CONFIRMING | TE_DISCONNECT:
        // TODO: Send disconnect message
        comm->transport.state = TS_CLOSED;
        comm->transport.next_timeout_ms = -1;
        break;
    case TS_CONFIRMING | TE_CONNECT: break;
    case TS_CONFIRMING | TE_RECEIVED_DATA: break;
    case TS_CONFIRMING | TE_RECEIVED_DATA_ACK: break;

    case TS_IDLE | TE_RECEIVED_DATA:
        // TODO: Process received data
        break;
    case TS_IDLE | TE_DISCONNECT:
        // TODO: Send disconnect message
        comm->transport.state = TS_CLOSING;
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        break;
    case TS_IDLE | TE_CONNECT: break;
    case TS_IDLE | TE_RECEIVED_DATA_ACK: break;

    case TS_WAITING_FOR_ACK | TE_RECEIVED_DATA:
        // TODO: Process received data
        break;
    case TS_WAITING_FOR_ACK | TE_RECEIVED_DATA_ACK:
        comm->transport.state = TS_IDLE;
        comm->transport.next_timeout_ms = comm->config.keepalive_interval_ms;
        break;
    case TS_WAITING_FOR_ACK | TE_TIMEOUT:
        // TODO: Resend data frame
        comm->transport.retry_count++;
        comm->transport.next_timeout_ms = comm->config.keepalive_interval_ms;
        break;
    case TS_WAITING_FOR_ACK | TE_DISCONNECT:
        // TODO: Send disconnect message
        comm->transport.state = TS_CLOSING;
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        break;
    case TS_WAITING_FOR_ACK | TE_CONNECT: break;

    case TS_CLOSING | TE_RECEIVED_DISCONNECT:
        // TODO: Send disconnect_ack message
        comm->transport.state = TS_CLOSED;
        comm->transport.next_timeout_ms = -1;
        break;
    case TS_CLOSING | TE_DISCONNECT: break;
    case TS_CLOSING | TE_CONNECT:
        // TODO: Send connect_req message
        comm->transport.state = TS_CONNECTING;
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        break;
    case TS_CLOSING | TE_RECEIVED_DATA: break;
    case TS_CLOSING | TE_RECEIVED_DATA_ACK: break;

    case TS_CLOSED | TE_CONNECT:
        // TODO: Send connect_req message
        comm->transport.state = TS_CONNECTING;
        comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
        break;
    case TS_CLOSED | TE_RECEIVED_DISCONNECT:
        // TODO: Send disconnect_ack message
        break;
    case TS_CLOSED | TE_DISCONNECT: break;
    case TS_CLOSED | TE_RECEIVED_DATA: break;
    case TS_CLOSED | TE_RECEIVED_DATA_ACK: break;

    default:
        comm->config.log(comm, "Unhandled transport event: state %d, event %d\n", comm->transport.state, event);
        break;
    }
}

struct comm *comm_alloc(const struct comm_config *config)
{
    struct comm *comm = (struct comm *)malloc(sizeof(struct comm));
    if (!comm)
        return NULL;

    memset(comm, 0, sizeof(struct comm));
    memcpy(&comm->config, config, sizeof(struct comm_config));

    if (!comm->config.log)
        comm->config.log = default_log;

    comm->link.state = LINK_STATE_SCANNING;
    comm->transport.state = TS_CLOSED;

    return comm;
}

void comm_free(struct comm *comm)
{
    free(comm);
}

bool comm_ready_to_send(struct comm *comm)
{
    return comm->transport.state == TS_IDLE;
}

static inline int min_int(int a, int b) {
    return a < b ? a : b;
}

int comm_prepare_to_wait(struct comm *comm, bool *wait_for_link_ready, int *timeout_ms)
{
    *wait_for_link_ready = comm->transport.state == TS_IDLE;
    if (comm->transport.next_timeout_ms < 0)
        *timeout_ms = comm->link.next_timeout_ms;
    else if (comm->link.next_timeout_ms < 0)
        *timeout_ms = comm->transport.next_timeout_ms;
    else
        *timeout_ms = min_int(comm->link.next_timeout_ms, comm->transport.next_timeout_ms);
    return 0;
}

int comm_process(struct comm *comm, const uint8_t *input, size_t input_len)
{
    // Process incoming data
    return 0;
}

int comm_send_data(struct comm *comm, enum frame_type type, const uint8_t *data, size_t len)
{
    if (!comm_ready_to_send(comm)) {
        comm->config.log(comm, "Error: Not ready to send data\n");
        return -1;
    }

    queue_frame(comm, type, comm->transport.next_tx_id, data, len);
    comm->transport.next_tx_id = (comm->transport.next_tx_id + 1) & 0x0F;
    comm->transport.state = TS_WAITING_FOR_ACK;
    comm->transport.next_timeout_ms = comm->config.ack_timeout_ms;
    comm->transport.retry_count = 0;

    return 0;
}

int comm_connect(struct comm *comm)
{
    handle_transport_event(comm, TE_CONNECT);
    return 0;
}

int comm_disconnect(struct comm *comm)
{
    handle_transport_event(comm, TE_DISCONNECT);
    return 0;
}
