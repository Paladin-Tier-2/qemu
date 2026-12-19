/* SPDX-License-Identifier: GPL-2.0-or-later
 * PTP1 transport and HID input report, independent of QEMU internals.
 */
#ifndef VQT_PTP_PROTOCOL_H
#define VQT_PTP_PROTOCOL_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define PTP_WIRE_SIZE 36
#define PTP_REPORT_SIZE 30
#define PTP_MAX_CONTACTS 5
#define PTP_CONFIG_SIZE 12
#define PTP_DEFAULT_WIDTH 400
#define PTP_DEFAULT_HEIGHT 300
#define PTP_DEFAULT_RESOLUTION 20

static inline uint16_t ptp_read16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void ptp_write16(uint8_t *p, uint16_t n)
{
    p[0] = n & 255;
    p[1] = n >> 8;
}

static inline bool ptp_geometry_valid(uint32_t width, uint32_t height,
                                      uint32_t resolution)
{
    /* Leave room for the proven 52 mm pinch radius and 6 mm margins. */
    return width >= 120 && width <= 1600 &&
           height >= 120 && height <= 1600 &&
           resolution >= 1 && resolution <= 100 &&
           width * resolution <= 32767 && height * resolution <= 32767;
}

/* The device is authoritative about geometry: PTPC v1, little endian. */
static inline void ptp_config(uint8_t out[PTP_CONFIG_SIZE], uint16_t width,
                              uint16_t height, uint16_t resolution)
{
    memcpy(out, "PTPC\1\0", 6);
    ptp_write16(out + 6, width);
    ptp_write16(out + 8, height);
    ptp_write16(out + 10, resolution);
}

/* Strictly validate the prototype's gesture-only frames. Stamp on delivery. */
static inline bool ptp_decode(const uint8_t in[PTP_WIRE_SIZE],
                              uint16_t max_x, uint16_t max_y,
                              uint8_t out[PTP_REPORT_SIZE])
{
    unsigned count = in[5], ids = 0;
    if (memcmp(in, "PTP1\1", 5) || count > PTP_MAX_CONTACTS ||
        in[6] != 0 || (in[7] & ~1u) || in[35] != 0) {
        return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *c = in + 10 + i * 5;
        unsigned bit = 1u << ((c[0] >> 2) & 15);
        if ((c[0] & 0xc0) || (ids & bit) ||
            ptp_read16(c + 1) > max_x || ptp_read16(c + 3) > max_y) {
            return false;
        }
        ids |= bit;
    }
    for (unsigned i = 10 + count * 5; i < 35; ++i) {
        if (in[i]) {
            return false;
        }
    }
    memset(out, 0, PTP_REPORT_SIZE);
    out[0] = 1;
    memcpy(out + 1, in + 10, count * 5);
    out[28] = count;
    return true;
}

/* Cancel only contacts the guest actually received, never queued contacts. */
static inline bool ptp_cancel_report(const uint8_t last[PTP_REPORT_SIZE],
                                      uint8_t out[PTP_REPORT_SIZE], bool tip)
{
    unsigned count = 0;
    memset(out, 0, PTP_REPORT_SIZE);
    out[0] = 1;
    for (unsigned i = 0; i < last[28] && i < PTP_MAX_CONTACTS; ++i) {
        const uint8_t *c = last + 1 + i * 5;
        if (c[0] & 2) {
            uint8_t *dst = out + 1 + count++ * 5;
            memcpy(dst, c, 5);
            dst[0] = (c[0] & ~3u) | (tip ? 2 : 0);
        }
    }
    out[28] = count;
    return count != 0;
}

static inline bool ptp_has_contacts(const uint8_t report[PTP_REPORT_SIZE])
{
    for (unsigned i = 0; i < report[28] && i < PTP_MAX_CONTACTS; ++i) {
        if (report[1 + i * 5] & 2) {
            return true;
        }
    }
    return false;
}

#endif
