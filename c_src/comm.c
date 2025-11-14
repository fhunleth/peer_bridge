// SPDX-FileCopyrightText: 2025 Frank Hunleth
//
// SPDX-License-Identifier: Apache-2.0
//
#include "comm.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

//#define VERBOSE
#ifdef VERBOSE
#include <ctype.h>
#include <unistd.h>
#define DEBUG_LOG(...) \
    do { \
            comm_log(comm, __VA_ARGS__); \
    } while (0)
#else
#define DEBUG_LOG(...) do { } while (0)
#endif

#define COMM_MAX_OVERHEAD 10  // Estimated max overhead for framing
#define COMM_MAX_FRAME_SIZE (COMM_MAX_PAYLOAD_SIZE + COMM_MAX_OVERHEAD)
#define COMM_CTRL_FRAME_SIZE 6  // Size of control frames (no payload)

#define MB_FRAME_SOF1 (0xFF)
#define MB_FRAME_SOF2 (0x00)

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

enum link_state {
    LINK_STATE_SOF1,
    LINK_STATE_SOF2,
    LINK_STATE_TYPE_SEQ,
    LINK_STATE_LENGTH,
    LINK_STATE_CRC1,
    LINK_STATE_CRC2,
    LINK_STATE_PAYLOAD
};

struct link_data {
    enum link_state state;
    uint64_t next_timeout_ms;
    uint8_t buffer[COMM_MAX_PAYLOAD_SIZE + 4]; // Payload + 4-byte CRC32
    size_t len;
    size_t payload_len;
    uint8_t seq_num;
    uint8_t type;
    uint16_t expected_header_crc;
};

struct in_flight_data {
    size_t len;
    uint8_t seq_num;
    int8_t retries_left;
    uint8_t buf[COMM_MAX_FRAME_SIZE];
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

#ifdef VERBOSE
static const char *link_state_to_string(enum link_state state)
{
    switch (state) {
    case LINK_STATE_SOF1: return "SOF1";
    case LINK_STATE_SOF2: return "SOF2";
    case LINK_STATE_TYPE_SEQ: return "TYPE_SEQ";
    case LINK_STATE_LENGTH: return "LENGTH";
    case LINK_STATE_CRC1: return "CRC1";
    case LINK_STATE_CRC2: return "CRC2";
    case LINK_STATE_PAYLOAD: return "PAYLOAD";
    default: return "UNKNOWN";
    }
}
static const char *transport_state_to_string(enum transport_state state)
{
    switch (state) {
    case TS_CONNECTING: return "CONNECTING";
    case TS_CONFIRMING: return "CONFIRMING";
    case TS_IDLE: return "IDLE";
    case TS_WAITING_FOR_ACK: return "WAITING_FOR_ACK";
    case TS_CLOSING: return "CLOSING";
    case TS_CLOSED: return "CLOSED";
    default: return "UNKNOWN";
    }
}
static const char *transport_event_to_string(enum transport_event event)
{
    switch (event) {
    case TE_RECEIVED_CONNECT: return "RECEIVED_CONNECT";
    case TE_RECEIVED_CONNECT_ACK: return "RECEIVED_CONNECT_ACK";
    case TE_RECEIVED_CONFIRM: return "RECEIVED_CONFIRM";
    case TE_RECEIVED_DISCONNECT: return "RECEIVED_DISCONNECT";
    case TE_RECEIVED_DISCONNECT_ACK: return "RECEIVED_DISCONNECT_ACK";
    case TE_RECEIVED_DATA_ACK: return "RECEIVED_DATA_ACK";
    case TE_RECEIVED_DATA: return "RECEIVED_DATA";
    case TE_CONNECT: return "CONNECT";
    case TE_DISCONNECT: return "DISCONNECT";
    case TE_TIMEOUT: return "TIMEOUT";
    default: return "UNKNOWN";
    }
}
#endif

struct transport_data {
    enum transport_state state;
    uint8_t next_rx_id;
    uint8_t next_tx_id;
    uint64_t next_timeout_ms;
    struct in_flight_data to_send;
};

struct comm {
    struct comm_config config;
    struct link_data link;
    struct transport_data transport;
    struct comm_stats stats;
};

static uint64_t get_time_ms(struct comm *comm)
{
    return comm->config.get_time_ms(comm->config.cookie);
}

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

// Internal logging wrapper that handles varargs formatting
static void comm_log(struct comm *comm, const char *fmt, ...)
{
    if (!comm->config.log)
        return;

    va_list args;
    va_start(args, fmt);
    comm->config.log(comm->config.cookie, fmt, args);
    va_end(args);
}

// Encode a control or data frame and return the number of bytes
static int encode_frame(enum frame_type frame_type,
                        uint8_t sequence_number,
                        const uint8_t *data,
                        size_t len,
                        uint8_t *out_buf)
{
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

static void send_control_frame(struct comm *comm, enum frame_type frame_type)
{
    uint8_t buf[COMM_CTRL_FRAME_SIZE];
    int len = encode_frame(frame_type, 0, NULL, 0, buf);
    comm->config.write_raw_data(comm->config.cookie, buf, len);
    comm->stats.tx_control_frames++;
    // TODO: Handle error
}

static void send_data_ack(struct comm *comm, uint8_t seq_num)
{
    uint8_t buf[COMM_CTRL_FRAME_SIZE];
    int len = encode_frame(FRAME_TYPE_DATA_ACK, seq_num, NULL, 0, buf);
    comm->config.write_raw_data(comm->config.cookie, buf, len);
    comm->stats.tx_control_frames++;
    // TODO: Handle error
}

static void handle_transport_event(struct comm *comm, enum transport_event event)
{
    DEBUG_LOG("%d: Transport event: state=%s, event=%s\n",
              getpid(),
              transport_state_to_string(comm->transport.state),
              transport_event_to_string(event));
    uint64_t now = get_time_ms(comm);
    switch (comm->transport.state | event) {
    case TS_CONNECTING | TE_TIMEOUT:
        send_control_frame(comm, FRAME_TYPE_CTL_CONNECT);
        comm->stats.connect_attempts++;
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_CONNECTING | TE_RECEIVED_CONNECT_ACK:
        send_control_frame(comm, FRAME_TYPE_CTL_CONFIRM);
        comm->transport.next_tx_id = 0;
        comm->transport.next_rx_id = 0;
        comm->transport.next_timeout_ms = now + comm->config.keepalive_interval_ms;
        comm->transport.state = TS_IDLE;
        break;
    case TS_CONNECTING | TE_RECEIVED_CONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_CONNECT_ACK);
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        comm->transport.state = TS_CONFIRMING;
        break;
    case TS_CONNECTING | TE_DISCONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_DISCONNECT);
        comm->stats.disconnects++;
        comm->transport.state = TS_CLOSED;
        comm->transport.next_timeout_ms = UINT64_MAX;
        break;
    case TS_CONNECTING | TE_CONNECT: break;
    case TS_CONNECTING | TE_RECEIVED_DATA: break;
    case TS_CONNECTING | TE_RECEIVED_DATA_ACK: break;

    case TS_CONFIRMING | TE_RECEIVED_CONFIRM:
        comm->transport.next_tx_id = 0;
        comm->transport.next_rx_id = 0;
        comm->transport.next_timeout_ms = now + comm->config.keepalive_interval_ms;
        comm->transport.state = TS_IDLE;
        break;
    case TS_CONFIRMING | TE_RECEIVED_CONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_CONNECT_ACK);
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_CONFIRMING | TE_RECEIVED_CONNECT_ACK:
        send_control_frame(comm, FRAME_TYPE_CTL_CONFIRM);
        comm->transport.next_tx_id = 0;
        comm->transport.next_rx_id = 0;
        comm->transport.next_timeout_ms = now + comm->config.keepalive_interval_ms;
        comm->transport.state = TS_IDLE;
        break;
    case TS_CONFIRMING | TE_TIMEOUT:
        send_control_frame(comm, FRAME_TYPE_CTL_CONNECT_ACK);
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_CONFIRMING | TE_DISCONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_DISCONNECT);
        comm->stats.disconnects++;
        comm->transport.state = TS_CLOSED;
        comm->transport.next_timeout_ms = UINT64_MAX;
        break;
    case TS_CONFIRMING | TE_CONNECT: break;
    case TS_CONFIRMING | TE_RECEIVED_DATA: break;
    case TS_CONFIRMING | TE_RECEIVED_DATA_ACK: break;

    case TS_IDLE | TE_RECEIVED_DATA:
        if (comm->link.seq_num == comm->transport.next_rx_id) {
            comm->transport.next_rx_id = (comm->transport.next_rx_id + 1) & 0x0F;
            comm->config.on_link_data(comm->config.cookie,
                                      comm->link.type - FRAME_TYPE_DATA_0,
                                      comm->link.buffer,
                                      comm->link.payload_len);
        }
        send_data_ack(comm, comm->link.seq_num);
        break;
    case TS_IDLE | TE_TIMEOUT:
        comm_send_data(comm, 0, NULL, 0);
        break;
    case TS_IDLE | TE_DISCONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_DISCONNECT);
        comm->stats.disconnects++;
        comm->transport.state = TS_CLOSING;
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_IDLE | TE_RECEIVED_CONNECT_ACK:
        // CONFIRM message was dropped
        send_control_frame(comm, FRAME_TYPE_CTL_CONFIRM);
        break;
    case TS_IDLE | TE_CONNECT: break;
    case TS_IDLE | TE_RECEIVED_DATA_ACK: break;
    case TS_IDLE | TE_RECEIVED_CONFIRM: break;

    case TS_WAITING_FOR_ACK | TE_RECEIVED_DATA:
        if (comm->link.seq_num == comm->transport.next_rx_id) {
            comm->transport.next_rx_id = (comm->transport.next_rx_id + 1) & 0x0F;
            comm->config.on_link_data(comm->config.cookie,
                                      comm->link.type - FRAME_TYPE_DATA_0,
                                      comm->link.buffer,
                                      comm->link.payload_len);
        }
        send_data_ack(comm, comm->link.seq_num);
        break;
    case TS_WAITING_FOR_ACK | TE_RECEIVED_DATA_ACK:
        comm->transport.state = TS_IDLE;
        comm->transport.next_timeout_ms = now + comm->config.keepalive_interval_ms;
        break;
    case TS_WAITING_FOR_ACK | TE_TIMEOUT:
        comm->transport.to_send.retries_left--;
        comm->stats.ack_timeouts++;
        if (comm->transport.to_send.retries_left < 0) {
            comm_log(comm, "Error: Max retries reached, closing connection\n");
            comm->transport.state = TS_CLOSED;
            comm->transport.next_timeout_ms = UINT64_MAX;
        } else {
            comm->stats.retransmits++;
            comm->config.write_raw_data(comm->config.cookie,
                                        comm->transport.to_send.buf,
                                        comm->transport.to_send.len);
            comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        }
        break;
    case TS_WAITING_FOR_ACK | TE_DISCONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_DISCONNECT);
        comm->stats.disconnects++;
        comm->transport.state = TS_CLOSING;
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_WAITING_FOR_ACK | TE_CONNECT: break;
    case TS_WAITING_FOR_ACK | TE_RECEIVED_CONFIRM: break;

    case TS_CLOSING | TE_RECEIVED_DISCONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_DISCONNECT_ACK);
        comm->transport.state = TS_CLOSED;
        comm->transport.next_timeout_ms = INT64_MAX;
        break;
    case TS_CLOSING | TE_DISCONNECT: break;
    case TS_CLOSING | TE_CONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_CONNECT);
        comm->transport.state = TS_CONNECTING;
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_CLOSING | TE_RECEIVED_DATA: break;
    case TS_CLOSING | TE_RECEIVED_DATA_ACK: break;

    case TS_CLOSED | TE_CONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_CONNECT);
        comm->transport.state = TS_CONNECTING;
        comm->transport.next_timeout_ms = now + comm->config.ack_timeout_ms;
        break;
    case TS_CLOSED | TE_RECEIVED_DISCONNECT:
        send_control_frame(comm, FRAME_TYPE_CTL_DISCONNECT_ACK);
        break;
    case TS_CLOSED | TE_DISCONNECT: break;
    case TS_CLOSED | TE_RECEIVED_DATA: break;
    case TS_CLOSED | TE_RECEIVED_DATA_ACK: break;

    default:
        comm_log(comm, "Unhandled transport event: state 0x%02x, event %d\n", comm->transport.state, event);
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

    // No default logging - it's off by default

    comm->link.state = LINK_STATE_SOF1;
    comm->link.next_timeout_ms = UINT64_MAX;
    comm->transport.state = TS_CLOSED;
    comm->transport.next_timeout_ms = UINT64_MAX;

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

static inline uint64_t min_uint64(uint64_t a, uint64_t b)
{
    return a < b ? a : b;
}

static int safe_delta(uint16_t a, uint16_t b)
{
    if (a < b)
        return 0;

    uint64_t diff = a - b;
    if (diff > INT32_MAX)
        return -1;
    else
        return (int) diff;
}

int comm_prepare_to_wait(struct comm *comm, bool *wait_for_link_ready, int *timeout_ms)
{
    *wait_for_link_ready = comm->transport.state == TS_IDLE;

    uint64_t next_timeout = min_uint64(comm->link.next_timeout_ms, comm->transport.next_timeout_ms);
    *timeout_ms = safe_delta(next_timeout, get_time_ms(comm));

    return 0;
}

static bool is_type_and_seq_ok(enum frame_type type, uint8_t seq_num)
{
    switch (type) {
    case FRAME_TYPE_CTL_CONFIRM:
    case FRAME_TYPE_CTL_CONNECT:
    case FRAME_TYPE_CTL_CONNECT_ACK:
    case FRAME_TYPE_CTL_DISCONNECT:
    case FRAME_TYPE_CTL_DISCONNECT_ACK:
        return seq_num == 0;

    case FRAME_TYPE_DATA_ACK:
    case FRAME_TYPE_DATA_0:
    case FRAME_TYPE_DATA_1:
        return true;

    default:
        return false;
    }
}

static bool is_length_ok(enum frame_type type, size_t len)
{
    switch (type) {
    case FRAME_TYPE_CTL_CONFIRM:
    case FRAME_TYPE_CTL_CONNECT:
    case FRAME_TYPE_CTL_CONNECT_ACK:
    case FRAME_TYPE_CTL_DISCONNECT:
    case FRAME_TYPE_CTL_DISCONNECT_ACK:
    case FRAME_TYPE_DATA_ACK:
        return len == 0;

    case FRAME_TYPE_DATA_0:
    case FRAME_TYPE_DATA_1:
        return len <= COMM_MAX_PAYLOAD_SIZE;

    default:
        return false;
    }
}

static void dispatch_transport_event(struct comm *comm)
{
    switch (comm->link.type) {
    case FRAME_TYPE_CTL_CONNECT:
        comm->stats.rx_control_frames++;
        handle_transport_event(comm, TE_RECEIVED_CONNECT);
        break;
    case FRAME_TYPE_CTL_CONNECT_ACK:
        comm->stats.rx_control_frames++;
        handle_transport_event(comm, TE_RECEIVED_CONNECT_ACK);
        break;
    case FRAME_TYPE_CTL_CONFIRM:
        comm->stats.rx_control_frames++;
        handle_transport_event(comm, TE_RECEIVED_CONFIRM);
        break;
    case FRAME_TYPE_CTL_DISCONNECT:
        comm->stats.rx_control_frames++;
        handle_transport_event(comm, TE_RECEIVED_DISCONNECT);
        break;
    case FRAME_TYPE_CTL_DISCONNECT_ACK:
        comm->stats.rx_control_frames++;
        handle_transport_event(comm, TE_RECEIVED_DISCONNECT_ACK);
        break;
    case FRAME_TYPE_DATA_ACK:
        comm->stats.rx_control_frames++;
        handle_transport_event(comm, TE_RECEIVED_DATA_ACK);
        break;
    case FRAME_TYPE_DATA_0:
    case FRAME_TYPE_DATA_1:
        comm->stats.rx_data_frames++;
        handle_transport_event(comm, TE_RECEIVED_DATA);
        break;
    default:
        assert(0 && "Invalid frame type received");
    }
}

static void reset_link_state(struct comm *comm)
{
    comm->link.state = LINK_STATE_SOF1;
    comm->link.next_timeout_ms = UINT64_MAX;
}

static void handle_byte(struct comm *comm, const uint8_t data)
{
    DEBUG_LOG("%d: Handle byte: 0x%02x (%c), link state: %s\n", getpid(), data,
              isprint(data) ? data : '?', link_state_to_string(comm->link.state));
    switch (comm->link.state) {
    case LINK_STATE_SOF1:
        if (data == MB_FRAME_SOF1) {
            comm->link.state = LINK_STATE_SOF2;
            comm->link.next_timeout_ms = get_time_ms(comm) + comm->config.frame_timeout_ms;
        }
        break;

    case LINK_STATE_SOF2:
        if (data == MB_FRAME_SOF2)
            comm->link.state = LINK_STATE_TYPE_SEQ;
        else if (data != MB_FRAME_SOF1)
            reset_link_state(comm);

        break;

    case LINK_STATE_TYPE_SEQ:
        comm->link.buffer[0] = data;
        comm->link.type = data >> 4;
        comm->link.seq_num = data & 0x0F;

        if (is_type_and_seq_ok(comm->link.type, comm->link.seq_num))
            comm->link.state = LINK_STATE_LENGTH;
        else if (data == MB_FRAME_SOF1)
            comm->link.state = LINK_STATE_SOF2;
        else {
            comm->stats.invalid_type_seq++;
            reset_link_state(comm);
        }
        break;

    case LINK_STATE_LENGTH:
        comm->link.buffer[1] = data;
        comm->link.payload_len = data;

        if (is_length_ok(comm->link.type, data)) {
            comm->link.expected_header_crc = crc16(comm->link.buffer, 2);
            comm->link.state = LINK_STATE_CRC1;
        } else if (data == MB_FRAME_SOF1)
            comm->link.state = LINK_STATE_SOF2;
        else {
            comm->stats.invalid_length++;
            reset_link_state(comm);
        }
        break;

    case LINK_STATE_CRC1:
        if (data == (comm->link.expected_header_crc >> 8))
            comm->link.state = LINK_STATE_CRC2;
        else if (data == MB_FRAME_SOF1)
            comm->link.state = LINK_STATE_SOF2;
        else {
            comm->stats.header_crc_errors++;
            reset_link_state(comm);
        }
        break;

    case LINK_STATE_CRC2:
        if (data == (comm->link.expected_header_crc & 0xFF)) {
            if (comm->link.payload_len == 0) {
                dispatch_transport_event(comm);
                comm->link.state = LINK_STATE_SOF1;
            } else {
                comm->link.len = 0;
                comm->link.state = LINK_STATE_PAYLOAD;
            }
        } else {
            comm->stats.header_crc_errors++;
            reset_link_state(comm);

            // Reprocess the CRC bytes in case they are SOF bytes
            handle_byte(comm, comm->link.expected_header_crc >> 8);
            handle_byte(comm, data);
        }
        break;

    case LINK_STATE_PAYLOAD:
        comm->link.buffer[comm->link.len] = data;
        comm->link.len++;
        if (comm->link.len >= comm->link.payload_len + 4) {
            uint32_t received_crc = (comm->link.buffer[comm->link.payload_len] << 24) |
                                    (comm->link.buffer[comm->link.payload_len + 1] << 16) |
                                    (comm->link.buffer[comm->link.payload_len + 2] << 8) |
                                    (comm->link.buffer[comm->link.payload_len + 3]);
            uint32_t computed_crc = crc32(comm->link.buffer, comm->link.payload_len);
            if (received_crc == computed_crc) {
                dispatch_transport_event(comm);
                reset_link_state(comm);
            } else {
                comm->stats.payload_crc_errors++;
                comm_log(comm, "Error: Payload CRC mismatch. Got 0x%08x, expected 0x%08x\n",
                         received_crc, computed_crc);

                // Reprocess the entire payload in case it contains SOF bytes
                // TODO: It seems like we could skip processing some bytes since how many bytes
                //       could be dropped from a valid data frame header?
                size_t prev_len = comm->link.len;
                reset_link_state(comm);
                for (size_t i = 0; i < prev_len; i++)
                    handle_byte(comm, comm->link.buffer[i]);
            }
        }
        break;
    }
}

int comm_process(struct comm *comm, const uint8_t *input, size_t input_len)
{
    for (size_t i = 0; i < input_len; i++) {
        handle_byte(comm, input[i]);
    }

    uint64_t now = get_time_ms(comm);
    if (now >= comm->link.next_timeout_ms) {
        comm->stats.frame_timeouts++;
        reset_link_state(comm);
    }
    if (now >= comm->transport.next_timeout_ms) {
        handle_transport_event(comm, TE_TIMEOUT);
    }
    return 0;
}


int comm_send_data(struct comm *comm, int channel, const uint8_t *data, size_t len)
{
    if (!comm_ready_to_send(comm)) {
        comm_log(comm, "Error: Not ready to send data\n");
        return -1;
    }
    if (channel < 0 || channel > 1) {
        comm_log(comm, "Error: Invalid channel: %d\n", channel);
        return -1;
    }
    if (len > COMM_MAX_PAYLOAD_SIZE) {
        comm_log(comm, "Error: Frame too large to queue (%zu bytes)\n", len);
        return -1;
    }

    uint8_t sequence_number = comm->transport.next_tx_id;
    comm->transport.next_tx_id = (comm->transport.next_tx_id + 1) & 0x0F;
    comm->transport.next_timeout_ms = get_time_ms(comm) + comm->config.ack_timeout_ms;

    comm->transport.to_send.seq_num = sequence_number;
    comm->transport.to_send.retries_left = comm->config.max_retries;

    comm->transport.to_send.len = encode_frame(FRAME_TYPE_DATA_0 + channel,
                                  sequence_number,
                                  data, len,
                                  comm->transport.to_send.buf);

    comm->transport.state = TS_WAITING_FOR_ACK;
    comm->stats.tx_data_frames++;
    comm->config.write_raw_data(comm->config.cookie,
                                comm->transport.to_send.buf,
                                comm->transport.to_send.len);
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

void comm_get_stats(struct comm *comm, struct comm_stats *stats)
{
    memcpy(stats, &comm->stats, sizeof(struct comm_stats));
}

