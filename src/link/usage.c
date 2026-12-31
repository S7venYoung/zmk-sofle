/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/byteorder.h>
#if IS_ENABLED(CONFIG_HWINFO)
#include <zephyr/drivers/hwinfo.h>
#endif
#include <zmk/battery.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/position_state_changed.h>
#include <zmk/usb.h>
#include "sofle_link.h"

#ifndef SOFLE_FW_REV
#define SOFLE_FW_REV "sofle001"
#endif

struct sf_day_bucket {
    uint16_t day;
    uint16_t estimated;
    uint32_t count[SF_KEYS];
};

struct sf_power_track {
    bool seen;
    uint8_t level;
    uint8_t start_level;
    uint32_t first_ms;
};

static K_MUTEX_DEFINE(usage_mutex);
static struct sf_day_bucket days[SF_DAYS];
static uint32_t pending_counts[SF_KEYS];
static uint16_t synced_day;
static uint32_t synced_sec;
static uint32_t synced_uptime_ms;
static bool clock_synced;
static uint32_t dirty_mask;
static uint32_t unsaved_presses;
static struct sf_power_track power[2]; /* 0 = Left (Central), 1 = Right (Peripheral) */

static uint32_t source_id(void) {
    static uint32_t cached;
    if (cached) return cached;
#if IS_ENABLED(CONFIG_HWINFO)
    uint8_t raw[8] = {0};
    ssize_t n = hwinfo_get_device_id(raw, sizeof(raw));
    if (n > 0) cached = sf_crc32(raw, (size_t)n);
#endif
    if (!cached) cached = 0x53460001u;
    return cached;
}

static uint16_t current_day_locked(void) {
    if (!clock_synced) return 0;
    uint32_t elapsed_s = (k_uptime_get_32() - synced_uptime_ms) / 1000u;
    uint32_t total_s = synced_sec + elapsed_s;
    return (uint16_t)(synced_day + total_s / 86400u);
}

static struct sf_day_bucket *bucket_locked(uint16_t day) {
    struct sf_day_bucket *b = &days[day % SF_DAYS];
    if (b->day != day) {
        memset(b, 0, sizeof(*b));
        b->day = day;
    }
    return b;
}

static void merge_pending_locked(uint16_t day, bool estimated) {
    struct sf_day_bucket *b = NULL;
    for (unsigned k = 0; k < SF_KEYS; k++) {
        if (!pending_counts[k]) continue;
        if (!b) b = bucket_locked(day);
        uint32_t add = pending_counts[k];
        b->count[k] = add > UINT32_MAX - b->count[k] ? UINT32_MAX : b->count[k] + add;
        if (estimated) b->estimated = 1;
        pending_counts[k] = 0;
        dirty_mask |= 1u << (day % SF_DAYS);
    }
}

static void save_work_handler(struct k_work *work) {
    ARG_UNUSED(work);
    for (unsigned i = 0; i < SF_DAYS; i++) {
        struct sf_day_bucket copy;
        k_mutex_lock(&usage_mutex, K_FOREVER);
        bool save = (dirty_mask & (1u << i)) != 0;
        if (save) {
            copy = days[i];
            dirty_mask &= ~(1u << i);
        }
        k_mutex_unlock(&usage_mutex);
        if (!save || !copy.day) continue;
        char key[16];
        snprintf(key, sizeof(key), "sf_usage/d%u", i);
        (void)settings_save_one(key, &copy, sizeof(copy));
    }
}
static K_WORK_DELAYABLE_DEFINE(save_work, save_work_handler);

static int usage_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                              void *cb_arg) {
    if (name[0] != 'd') return 0;
    unsigned idx = 0;
    for (const char *p = name + 1; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        idx = idx * 10u + (unsigned)(*p - '0');
    }
    if (idx >= SF_DAYS || len != sizeof(struct sf_day_bucket)) return 0;
    struct sf_day_bucket tmp;
    int rc = read_cb(cb_arg, &tmp, sizeof(tmp));
    if (rc != (int)sizeof(tmp)) return -EIO;
    k_mutex_lock(&usage_mutex, K_FOREVER);
    days[idx] = tmp;
    k_mutex_unlock(&usage_mutex);
    return 0;
}
SETTINGS_STATIC_HANDLER_DEFINE(sf_usage, "sf_usage", NULL, usage_settings_set, NULL, NULL);

static int on_position(const zmk_event_t *eh) {
    const struct zmk_position_state_changed *ev = as_zmk_position_state_changed(eh);
    if (!ev || !ev->state || ev->position >= SF_KEYS) return ZMK_EV_EVENT_BUBBLE;
    k_mutex_lock(&usage_mutex, K_FOREVER);
    if (clock_synced) {
        uint16_t d = current_day_locked();
        struct sf_day_bucket *b = bucket_locked(d);
        if (b->count[ev->position] < UINT32_MAX) b->count[ev->position]++;
        dirty_mask |= 1u << (d % SF_DAYS);
        if (++unsaved_presses >= 80u) {
            unsaved_presses = 0;
            k_work_reschedule(&save_work, K_NO_WAIT);
        } else {
            k_work_reschedule(&save_work, K_SECONDS(60));
        }
    } else if (pending_counts[ev->position] < UINT32_MAX) {
        pending_counts[ev->position]++;
    }
    k_mutex_unlock(&usage_mutex);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(sofle_usage_keys, on_position);
ZMK_SUBSCRIPTION(sofle_usage_keys, zmk_position_state_changed);

static void record_bat(unsigned side, uint8_t level) {
    k_mutex_lock(&usage_mutex, K_FOREVER);
    struct sf_power_track *p = &power[side];
    if (!p->seen || level > p->start_level) {
        p->start_level = level;
        p->first_ms = k_uptime_get_32();
        p->seen = true;
    }
    p->level = level;
    k_mutex_unlock(&usage_mutex);
}

static int on_central_battery(const zmk_event_t *eh) {
    const struct zmk_battery_state_changed *ev = as_zmk_battery_state_changed(eh);
    if (ev) record_bat(0, ev->state_of_charge);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(sofle_usage_lbat, on_central_battery);
ZMK_SUBSCRIPTION(sofle_usage_lbat, zmk_battery_state_changed);

static int on_peripheral_battery(const zmk_event_t *eh) {
    const struct zmk_peripheral_battery_state_changed *ev =
        as_zmk_peripheral_battery_state_changed(eh);
    if (ev && ev->source == 0) record_bat(1, ev->state_of_charge);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(sofle_usage_rbat, on_peripheral_battery);
ZMK_SUBSCRIPTION(sofle_usage_rbat, zmk_peripheral_battery_state_changed);

unsigned sofle_usage_call(const uint8_t *req, uint8_t *out) {
    uint16_t index = sys_get_le16(req + 1);
    uint16_t today = sys_get_le16(req + 3);
    uint32_t seconds = sys_get_le32(req + 5);
    uint32_t now_ms = k_uptime_get_32();

    uint8_t cbat = zmk_battery_state_of_charge();
    if (cbat <= 100u) record_bat(0, cbat);

    k_mutex_lock(&usage_mutex, K_FOREVER);
    bool was_synced = clock_synced;
    synced_day = today;
    synced_sec = seconds;
    synced_uptime_ms = now_ms;
    clock_synced = true;
    merge_pending_locked(today, !was_synced);
    if (dirty_mask) k_work_reschedule(&save_work, K_SECONDS(5));

    uint16_t valid_days[SF_DAYS];
    uint16_t est_mask = 0;
    unsigned count = 0;
    for (unsigned i = 0; i < SF_DAYS; i++) {
        uint16_t d = (uint16_t)(today - i);
        const struct sf_day_bucket *b = &days[d % SF_DAYS];
        if (b->day != d) continue;
        bool non_zero = false;
        for (unsigned k = 0; k < SF_KEYS; k++) {
            if (b->count[k]) {
                non_zero = true;
                break;
            }
        }
        if (!non_zero) continue;
        valid_days[count++] = d;
        if (b->estimated) est_mask |= (uint16_t)(1u << i);
    }

    uint32_t sid = source_id();
    out[0] = 1u;
    sys_put_le16(index, out + 1);
    out[3] = 0u;
    sys_put_le32(sid, out + 4);

    if (index == 65535u) {
        sys_put_le16((uint16_t)count, out + 8);
        sys_put_le16((uint16_t)SF_KEYS, out + 10);
        for (unsigned side = 0; side < 2u; side++) {
            uint8_t *blk = out + 12u + side * 12u;
            const struct sf_power_track *p = &power[side];
            if (p->seen) {
                uint32_t elapsed = (now_ms - p->first_ms) / 1000u;
                uint8_t drop = p->start_level > p->level ? (uint8_t)(p->start_level - p->level) : 0;
                uint8_t chg = (side == 0 && zmk_usb_is_powered()) ? 2u : 0u;
                blk[0] = 1u | chg | 4u;
                blk[1] = p->level;
                blk[2] = drop;
                blk[3] = side == 0 ? (uint8_t)(est_mask & 0xFFu) : (uint8_t)((est_mask >> 8) & 0xFFu);
                sys_put_le32(now_ms / 1000u, blk + 4);
                sys_put_le32(elapsed, blk + 8);
            } else {
                blk[3] = side == 0 ? (uint8_t)(est_mask & 0xFFu) : (uint8_t)((est_mask >> 8) & 0xFFu);
            }
        }
        const char *rev = SOFLE_FW_REV;
        size_t rlen = strlen(rev);
        if (rlen > 8u) rlen = 8u;
        memcpy(out + 36, rev, rlen);
        k_mutex_unlock(&usage_mutex);
        return SF_STATS_HEADER_BYTES;
    }

    if (index >= count) {
        out[3] = 2u;
        k_mutex_unlock(&usage_mutex);
        return 12u;
    }

    uint16_t d = valid_days[index];
    const struct sf_day_bucket *b = &days[d % SF_DAYS];
    sys_put_le16(d, out + 8);
    sys_put_le16((uint16_t)SF_KEYS, out + 10);
    for (unsigned k = 0; k < SF_KEYS; k++) {
        sys_put_le32(b->count[k], out + 12u + k * 4u);
    }
    k_mutex_unlock(&usage_mutex);
    return SF_STATS_ROW_BYTES;
}
