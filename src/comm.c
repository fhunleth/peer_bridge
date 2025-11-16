#include "comm.h"

/// The value for the first start of frame byte.
#define MB_FRAME_SOF1 (0x55)
/// The value for the second start of frame nibble.
#define MB_FRAME_SOF2 (0x00)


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

// Encode a control or data frame and return the number of bytes
static int encode_frame(enum frame_type frame_type,
                        uint8_t sequence_number,
                        const uint8_t *data,
                        size_t len,
                        uint8_t *out_buf,
                        size_t out_size) {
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