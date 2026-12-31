/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Dual 160x68 nice!view format, wire-compatible with Velvet Studio (studio.html / device.js). */
#define SF_SCREEN_W 160u
#define SF_SCREEN_H 68u
#define SF_SCREEN_BYTES 1360u /* 160 * 68 / 8 */
#define SF_ART_W 96u
#define SF_ART_H 68u
#define SF_FRAME_BYTES 816u /* 96 * 68 / 8 */
#define SF_HEADER_BYTES 16u
#define SF_MAX_FRAMES 4u
#define SF_THEME_MAX_BYTES (SF_HEADER_BYTES + SF_MAX_FRAMES * SF_FRAME_BYTES)
#define SF_THEME_MAGIC 0x53465431u /* "SFT1" */

#define SF_KEYS 64u
#define SF_DAYS 14u
#define SF_STATS_HEADER_BYTES 60u
#define SF_STATS_ROW_BYTES (12u + SF_KEYS * 4u) /* 268 bytes */
#define SF_STATS_MAX_BYTES 280u

#define SF_VT_HEADER 11u
#define SF_VT_CHUNK 40u
#define SF_VLINK_SIZE 20u

enum sf_vt_op {
    SF_VT_INFO = 0,
    SF_VT_BEGIN = 1,
    SF_VT_DATA = 2,
    SF_VT_CHECK = 3,
    SF_VT_COMMIT = 4,
    SF_VT_APPLY = 5,
    SF_VT_PICK = 6,
};

enum sf_vt_err {
    SF_VT_OK = 0,
    SF_VT_INVALID = 1,
    SF_VT_SEQ = 2,
    SF_VT_CRC = 3,
    SF_VT_STORAGE = 4,
    SF_VT_TIMEOUT = 5,
    SF_VT_SETTING = 7,
    SF_VT_MISSING = 9,
};

struct sf_vlink_rx {
    uint8_t next, size, buf[SF_VT_HEADER + SF_VT_CHUNK];
};

static inline uint32_t sf_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return ~crc;
}

static inline int sf_vlink_feed(struct sf_vlink_rx *rx, const void *src, size_t len) {
    const uint8_t *p = (const uint8_t *)src;
    if (len < 2u || len > SF_VLINK_SIZE) return -1;
    uint8_t hdr = p[0], seq = hdr & 0x3Fu;
    bool first = (hdr & 0x80u) != 0, last = (hdr & 0x40u) != 0;
    size_t pay = len - 1u;
    if (first) {
        if (seq != 0) return -1;
        rx->size = 0;
        rx->next = 0;
    } else if (!rx->size || seq != rx->next) {
        rx->size = 0;
        return -1;
    }
    if (rx->size + pay > sizeof(rx->buf)) {
        rx->size = 0;
        return -1;
    }
    memcpy(rx->buf + rx->size, p + 1, pay);
    rx->size += (uint8_t)pay;
    rx->next = seq + 1u;
    if (!last) return 0;
    int n = rx->size;
    rx->size = 0;
    if (n < (int)SF_VT_HEADER || rx->buf[0] != 'V' || rx->buf[1] != 'T' || rx->buf[2] != 1u ||
        rx->buf[3] > SF_VT_PICK) {
        return -1;
    }
    return n;
}

static inline bool sf_clock_ok(uint16_t day, uint32_t seconds) {
    return day >= 19000u && day < 47000u && seconds < 86400u;
}

struct sf_theme_data {
    bool valid;
    uint32_t crc;
    uint8_t header[SF_HEADER_BYTES];
    uint8_t frames[SF_MAX_FRAMES][SF_FRAME_BYTES];
};

struct sf_status_msg {
    uint8_t version;
    uint8_t theme;
    uint8_t layer;
    uint8_t wpm;
    uint8_t output_usb;
    uint8_t ble_profile;
    uint8_t left_bat;
    uint8_t right_bat;
    char layer_name[12];
};

void sofle_phone_open(uint32_t held_ms);
void sofle_theme_call(const uint8_t *req, size_t len, uint8_t out[SF_VLINK_SIZE]);
unsigned sofle_usage_call(const uint8_t *req, uint8_t *out);
bool sofle_theme_ready(void);
bool sofle_theme_copy(struct sf_theme_data *dst);
int32_t sofle_theme_selected(void);
int sofle_theme_set_selected(int32_t theme);
void sofle_screen_refresh(void);
void sofle_screen_apply_remote_status(const struct sf_status_msg *msg);
