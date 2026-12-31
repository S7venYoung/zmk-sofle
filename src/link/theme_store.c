/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <string.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zmk/event_manager.h>
#include <cormoran/zmk/custom_settings.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/battery.h>
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/events/battery_state_changed.h>
#include <zmk/events/endpoint_changed.h>
#include <zmk/events/layer_state_changed.h>
#include <zmk/events/wpm_state_changed.h>
#include <zmk/keymap.h>
#include <zmk/split/central.h>
#include <zmk/wpm.h>
#else
#include <zmk/split/peripheral.h>
#endif

#include "sofle_link.h"

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#define LOCAL_SIDE 0u
#else
#define LOCAL_SIDE 1u
#endif

#define SF_EVT_REQ  "sf_vt_req"
#define SF_EVT_ACK  "sf_vt_ack"
#define SF_EVT_STAT "sf_stat"

ZMK_CUSTOM_SETTING_DEFINE(
    sofle_theme_setting, "sofle_display", "theme_set",
    ZMK_CUSTOM_SETTING_VALUE_TYPE_INT32,
    ZMK_CUSTOM_SETTING_VALUE_INT32(0),
    ZMK_CUSTOM_SETTING_CONFIDENTIALITY_RPC_PUBLIC,
    ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,
    ZMK_CUSTOM_SETTING_PERMISSION_UNSECURE,
    ZMK_CUSTOM_SETTING_RANGE_INT32(0, 7));

struct sf_stored_hdr {
    uint32_t magic;
    uint32_t crc;
    uint8_t hdr[SF_HEADER_BYTES];
};

static K_MUTEX_DEFINE(theme_lock);
static struct sf_theme_data active_theme;
static atomic_t selected_theme = ATOMIC_INIT(0);

static struct {
    bool active;
    uint32_t expected_crc;
    uint16_t total_size;
    uint8_t buf[SF_THEME_MAX_BYTES];
    uint8_t got[16]; /* bitmask for up to 128 chunks */
} stage;

static bool validate_theme_buf(const uint8_t *buf, size_t size, uint32_t expected_crc) {
    if (size < SF_HEADER_BYTES + SF_FRAME_BYTES || size > SF_THEME_MAX_BYTES) return false;
    if (buf[0] != 1u || buf[1] != LOCAL_SIDE) return false;
    uint8_t frames = buf[3];
    if (frames < 1u || frames > SF_MAX_FRAMES) return false;
    if (buf[6] > SF_ART_W || buf[7] > SF_ART_H) return false;
    if (size != SF_HEADER_BYTES + (size_t)frames * SF_FRAME_BYTES) return false;
    return sf_crc32(buf, size) == expected_crc;
}

static bool stage_complete(void) {
    if (!stage.active || stage.total_size == 0) return false;
    unsigned chunks = (stage.total_size + SF_VT_CHUNK - 1u) / SF_VT_CHUNK;
    for (unsigned i = 0; i < chunks; i++) {
        if ((stage.got[i / 8u] & (1u << (i % 8u))) == 0) return false;
    }
    return true;
}

static int save_theme_to_settings(const uint8_t *buf, uint32_t crc) {
    struct sf_stored_hdr sh = {
        .magic = SF_THEME_MAGIC,
        .crc = crc,
    };
    memcpy(sh.hdr, buf, SF_HEADER_BYTES);
    uint8_t frames = buf[3];
    char key[16];
    for (uint8_t i = 0; i < frames; i++) {
        snprintk(key, sizeof(key), "sf_theme/f%u", (unsigned)i);
        int err = settings_save_one(key, buf + SF_HEADER_BYTES + (size_t)i * SF_FRAME_BYTES,
                                    SF_FRAME_BYTES);
        if (err) return err;
    }
    return settings_save_one("sf_theme/hdr", &sh, sizeof(sh));
}

static uint8_t handle_local(const uint8_t *req, size_t len, uint8_t out[SF_VLINK_SIZE]) {
    uint8_t op = req[3];
    uint32_t crc = sys_get_le32(req + 5);
    uint16_t arg = sys_get_le16(req + 9);

    k_mutex_lock(&theme_lock, K_FOREVER);
    uint8_t rc = SF_VT_INVALID;

    switch (op) {
    case SF_VT_INFO:
        rc = SF_VT_OK;
        break;
    case SF_VT_BEGIN:
        if (len != SF_VT_HEADER || arg < SF_HEADER_BYTES + SF_FRAME_BYTES ||
            arg > SF_THEME_MAX_BYTES) {
            rc = SF_VT_INVALID;
            break;
        }
        memset(&stage, 0, sizeof(stage));
        stage.active = true;
        stage.expected_crc = crc;
        stage.total_size = arg;
        rc = SF_VT_OK;
        break;
    case SF_VT_DATA: {
        size_t pay = len > SF_VT_HEADER ? len - SF_VT_HEADER : 0;
        if (!stage.active || crc != stage.expected_crc || pay == 0 ||
            (size_t)arg + pay > stage.total_size || (arg % SF_VT_CHUNK) != 0) {
            rc = SF_VT_SEQ;
            break;
        }
        unsigned idx = arg / SF_VT_CHUNK;
        if (idx >= sizeof(stage.got) * 8u) {
            rc = SF_VT_INVALID;
            break;
        }
        memcpy(stage.buf + arg, req + SF_VT_HEADER, pay);
        stage.got[idx / 8u] |= (uint8_t)(1u << (idx % 8u));
        rc = SF_VT_OK;
        break;
    }
    case SF_VT_CHECK:
        if (!stage.active || crc != stage.expected_crc) {
            rc = SF_VT_SEQ;
        } else if (!stage_complete() ||
                   !validate_theme_buf(stage.buf, stage.total_size, stage.expected_crc)) {
            rc = SF_VT_CRC;
        } else {
            rc = SF_VT_OK;
        }
        break;
    case SF_VT_COMMIT:
        if (!stage.active || crc != stage.expected_crc) {
            rc = SF_VT_SEQ;
        } else if (!stage_complete() ||
                   !validate_theme_buf(stage.buf, stage.total_size, stage.expected_crc)) {
            rc = SF_VT_CRC;
        } else if (save_theme_to_settings(stage.buf, stage.expected_crc) != 0) {
            rc = SF_VT_STORAGE;
        } else {
            active_theme.valid = true;
            active_theme.crc = stage.expected_crc;
            memcpy(active_theme.header, stage.buf, SF_HEADER_BYTES);
            uint8_t frames = stage.buf[3];
            for (uint8_t i = 0; i < frames; i++) {
                memcpy(active_theme.frames[i],
                       stage.buf + SF_HEADER_BYTES + (size_t)i * SF_FRAME_BYTES,
                       SF_FRAME_BYTES);
            }
            stage.active = false;
            rc = SF_VT_OK;
        }
        break;
    default:
        rc = SF_VT_INVALID;
        break;
    }

    sys_put_le32(active_theme.valid ? active_theme.crc : 0u, out + 12);
    k_mutex_unlock(&theme_lock);

    if (op == SF_VT_COMMIT && rc == SF_VT_OK) {
        sofle_screen_refresh();
    }
    return rc;
}

/* Settings loader for persisted custom theme */
static struct sf_stored_hdr loaded_hdr;
static bool loaded_hdr_ok;
static uint8_t loaded_frames[SF_MAX_FRAMES][SF_FRAME_BYTES];
static uint8_t loaded_mask;

static int sf_theme_settings_set(const char *name, size_t len, settings_read_cb read_cb,
                                 void *cb_arg) {
    if (!strcmp(name, "hdr") && len == sizeof(loaded_hdr)) {
        if (read_cb(cb_arg, &loaded_hdr, sizeof(loaded_hdr)) == (ssize_t)sizeof(loaded_hdr) &&
            loaded_hdr.magic == SF_THEME_MAGIC) {
            loaded_hdr_ok = true;
        }
        return 0;
    }
    if (name[0] == 'f' && name[1] >= '0' && name[1] < '0' + SF_MAX_FRAMES && name[2] == '\0' &&
        len == SF_FRAME_BYTES) {
        unsigned idx = (unsigned)(name[1] - '0');
        if (read_cb(cb_arg, loaded_frames[idx], SF_FRAME_BYTES) == (ssize_t)SF_FRAME_BYTES) {
            loaded_mask |= (uint8_t)(1u << idx);
        }
        return 0;
    }
    return -ENOENT;
}

static int sf_theme_settings_commit(void) {
    if (!loaded_hdr_ok) return 0;
    uint8_t frames = loaded_hdr.hdr[3];
    if (frames < 1u || frames > SF_MAX_FRAMES || loaded_hdr.hdr[0] != 1u ||
        loaded_hdr.hdr[1] != LOCAL_SIDE) {
        return 0;
    }
    for (uint8_t i = 0; i < frames; i++) {
        if ((loaded_mask & (1u << i)) == 0) return 0;
    }
    /* Verify CRC over header + frames */
    uint8_t tmp[SF_THEME_MAX_BYTES];
    size_t total = SF_HEADER_BYTES + (size_t)frames * SF_FRAME_BYTES;
    memcpy(tmp, loaded_hdr.hdr, SF_HEADER_BYTES);
    for (uint8_t i = 0; i < frames; i++) {
        memcpy(tmp + SF_HEADER_BYTES + (size_t)i * SF_FRAME_BYTES, loaded_frames[i],
               SF_FRAME_BYTES);
    }
    if (sf_crc32(tmp, total) != loaded_hdr.crc) return 0;

    k_mutex_lock(&theme_lock, K_FOREVER);
    active_theme.valid = true;
    active_theme.crc = loaded_hdr.crc;
    memcpy(active_theme.header, loaded_hdr.hdr, SF_HEADER_BYTES);
    for (uint8_t i = 0; i < frames; i++) {
        memcpy(active_theme.frames[i], loaded_frames[i], SF_FRAME_BYTES);
    }
    k_mutex_unlock(&theme_lock);
    sofle_screen_refresh();
    return 0;
}

SETTINGS_STATIC_HANDLER_DEFINE(sf_theme, "sf_theme", NULL, sf_theme_settings_set,
                               sf_theme_settings_commit, NULL);

bool sofle_theme_ready(void) {
    k_mutex_lock(&theme_lock, K_FOREVER);
    bool ok = active_theme.valid;
    k_mutex_unlock(&theme_lock);
    return ok;
}

bool sofle_theme_copy(struct sf_theme_data *dst) {
    k_mutex_lock(&theme_lock, K_FOREVER);
    bool ok = active_theme.valid;
    if (ok) memcpy(dst, &active_theme, sizeof(*dst));
    k_mutex_unlock(&theme_lock);
    return ok;
}

int32_t sofle_theme_selected(void) { return (int32_t)atomic_get(&selected_theme); }

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)

static K_MUTEX_DEFINE(relay_lock);
static K_SEM_DEFINE(reply_sem, 0, 1);
static struct k_spinlock reply_spin;
static uint8_t wait_hdr[SF_VT_HEADER];
static uint8_t reply_buf[SF_VLINK_SIZE];
static bool reply_waiting;
static uint32_t remote_crc;

static void send_status_work_fn(struct k_work *w);
static K_WORK_DELAYABLE_DEFINE(status_work, send_status_work_fn);

static void schedule_status_sync(k_timeout_t delay) {
    k_work_reschedule(&status_work, delay);
}

static void send_status_work_fn(struct k_work *w) {
    ARG_UNUSED(w);
    struct sf_status_msg msg = {0};
    msg.version = 1;
    msg.theme = (uint8_t)atomic_get(&selected_theme);
    uint8_t layer = zmk_keymap_highest_layer_active();
    msg.layer = layer;
#if IS_ENABLED(CONFIG_ZMK_WPM)
    msg.wpm = zmk_wpm_get_state();
#endif
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();
    msg.output_usb = (ep.transport == ZMK_TRANSPORT_USB) ? 1u : 0u;
    msg.ble_profile = zmk_ble_active_profile_index();
    msg.left_bat = zmk_battery_state_of_charge();
    const char *name = zmk_keymap_layer_name(layer);
    if (name) {
        strncpy(msg.layer_name, name, sizeof(msg.layer_name) - 1);
    }

    struct zmk_split_relay_event_payload ev = {
        .header = {
            .event_type_size = sizeof(SF_EVT_STAT) - 1,
            .event_data_size = sizeof(msg),
        },
    };
    strcpy(ev.event_type, SF_EVT_STAT);
    memcpy(ev.event_data, &msg, sizeof(msg));
    (void)zmk_split_central_send_relay_event(&ev);

    /* Periodic keepalive sync so peripheral catches up after reconnect. */
    k_work_reschedule(&status_work, K_SECONDS(5));
}

static int central_status_ev(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    schedule_status_sync(K_MSEC(80));
    sofle_screen_refresh();
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(sf_central_stat, central_status_ev);
ZMK_SUBSCRIPTION(sf_central_stat, zmk_layer_state_changed);
ZMK_SUBSCRIPTION(sf_central_stat, zmk_endpoint_changed);
ZMK_SUBSCRIPTION(sf_central_stat, zmk_battery_state_changed);
#if IS_ENABLED(CONFIG_ZMK_WPM)
ZMK_SUBSCRIPTION(sf_central_stat, zmk_wpm_state_changed);
#endif

static int central_relay_rx(const zmk_event_t *eh) {
    const struct zmk_relay_event_received *e = as_zmk_relay_event_received(eh);
    if (!e || !e->event_name || strcmp(e->event_name, SF_EVT_ACK) ||
        e->event_data_size != SF_VLINK_SIZE) {
        return ZMK_EV_EVENT_BUBBLE;
    }
    k_spinlock_key_t k = k_spin_lock(&reply_spin);
    if (reply_waiting && !memcmp(e->event_data, wait_hdr, SF_VT_HEADER)) {
        memcpy(reply_buf, e->event_data, SF_VLINK_SIZE);
        reply_waiting = false;
        k_sem_give(&reply_sem);
    }
    k_spin_unlock(&reply_spin, k);
    return ZMK_EV_EVENT_HANDLED;
}
ZMK_LISTENER(sf_central_ack, central_relay_rx);
ZMK_SUBSCRIPTION(sf_central_ack, zmk_relay_event_received);

int sofle_theme_set_selected(int32_t theme) {
    if (theme < 0 || theme > 7) return -EINVAL;
    atomic_set(&selected_theme, theme);
    (void)zmk_custom_setting_set_int32(&sofle_theme_setting, theme,
                                       ZMK_CUSTOM_SETTING_WRITE_MODE_PERSIST);
    sofle_screen_refresh();
    schedule_status_sync(K_MSEC(20));
    return 0;
}

void sofle_theme_call(const uint8_t *req, size_t len, uint8_t out[SF_VLINK_SIZE]) {
    memset(out, 0, SF_VLINK_SIZE);
    if (len < SF_VT_HEADER) {
        out[11] = SF_VT_INVALID;
        return;
    }
    memcpy(out, req, SF_VT_HEADER);
    out[11] = SF_VT_INVALID;
    out[16] = 1u;
    out[17] = SF_VT_CHUNK;
    out[18] = 1u; /* BLE split (direct L+R) */
    out[19] = 3u; /* Phone link session capabilities */

    uint8_t op = req[3];
    uint8_t side = req[4];
    if (len > SF_VT_HEADER + SF_VT_CHUNK || side > 1u || op > SF_VT_PICK) return;

    if (op == SF_VT_PICK) {
        uint8_t theme = req[9];
        if (theme > 7u) {
            out[11] = SF_VT_INVALID;
            return;
        }
        if (theme == 7u && !sofle_theme_ready() && remote_crc == 0u) {
            out[11] = SF_VT_MISSING;
            return;
        }
        out[11] = sofle_theme_set_selected((int32_t)theme) ? SF_VT_SETTING : SF_VT_OK;
        return;
    }

    if (op == SF_VT_APPLY) {
        uint32_t crc = remote_crc ? remote_crc : (active_theme.valid ? active_theme.crc : 0u);
        sys_put_le32(crc, out + 12);
        out[11] = sofle_theme_set_selected(7) ? SF_VT_SETTING : SF_VT_OK;
        return;
    }

    if (side == 0u) {
        out[11] = handle_local(req, len, out);
        return;
    }

    /* Relay side == 1 (Right half) over ZMK split relay event */
    k_mutex_lock(&relay_lock, K_FOREVER);
    k_spinlock_key_t k = k_spin_lock(&reply_spin);
    k_sem_reset(&reply_sem);
    memcpy(wait_hdr, req, SF_VT_HEADER);
    reply_waiting = true;
    k_spin_unlock(&reply_spin, k);

    struct zmk_split_relay_event_payload ev = {
        .header = {
            .event_type_size = sizeof(SF_EVT_REQ) - 1,
            .event_data_size = (uint8_t)len,
        },
    };
    strcpy(ev.event_type, SF_EVT_REQ);
    memcpy(ev.event_data, req, len);
    int err = zmk_split_central_send_relay_event(&ev);
    out[11] = SF_VT_TIMEOUT;
    if (!err && k_sem_take(&reply_sem, K_MSEC(3200)) == 0) {
        memcpy(out, reply_buf, SF_VLINK_SIZE);
        out[16] = 1u;
        out[17] = SF_VT_CHUNK;
        out[18] = 1u;
        out[19] = 3u;
        if (out[11] == SF_VT_OK && (op == SF_VT_INFO || op == SF_VT_COMMIT)) {
            remote_crc = sys_get_le32(out + 12);
        }
    }
    k = k_spin_lock(&reply_spin);
    reply_waiting = false;
    k_spin_unlock(&reply_spin, k);
    k_mutex_unlock(&relay_lock);
}

static int central_theme_init(void) {
    int32_t v = 0;
    if (zmk_custom_setting_get_int32(&sofle_theme_setting, &v) == 0 && v >= 0 && v <= 7) {
        atomic_set(&selected_theme, v);
    }
    schedule_status_sync(K_SECONDS(2));
    return 0;
}
SYS_INIT(central_theme_init, APPLICATION, 85);

#else /* Peripheral (Right half, side == 1) */

int sofle_theme_set_selected(int32_t theme) {
    if (theme < 0 || theme > 7) return -EINVAL;
    atomic_set(&selected_theme, theme);
    sofle_screen_refresh();
    return 0;
}

struct sf_periph_req {
    uint8_t len;
    uint8_t data[SF_VT_HEADER + SF_VT_CHUNK];
};

K_MSGQ_DEFINE(periph_req_q, sizeof(struct sf_periph_req), 2, 4);

static void periph_worker(void *a, void *b, void *c) {
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
    struct sf_periph_req r;
    for (;;) {
        if (k_msgq_get(&periph_req_q, &r, K_FOREVER) != 0) continue;
        uint8_t out[SF_VLINK_SIZE] = {0};
        if (r.len >= SF_VT_HEADER) {
            memcpy(out, r.data, SF_VT_HEADER);
            out[11] = handle_local(r.data, r.len, out);
        } else {
            out[11] = SF_VT_INVALID;
        }
        struct zmk_split_transport_peripheral_event reply = {
            .type = ZMK_SPLIT_TRANSPORT_PERIPHERAL_EVENT_TYPE_RELAY_EVENT,
            .data.relay_event.header = {
                .event_type_size = sizeof(SF_EVT_ACK) - 1,
                .event_data_size = SF_VLINK_SIZE,
            },
        };
        strcpy(reply.data.relay_event.event_type, SF_EVT_ACK);
        memcpy(reply.data.relay_event.event_data, out, SF_VLINK_SIZE);
        (void)zmk_split_peripheral_report_event(&reply);
    }
}

K_THREAD_DEFINE(sf_periph_worker, 2048, periph_worker, NULL, NULL, NULL,
                K_LOWEST_APPLICATION_THREAD_PRIO, 0, 0);

static int periph_relay_rx(const zmk_event_t *eh) {
    const struct zmk_relay_event_received *e = as_zmk_relay_event_received(eh);
    if (!e || !e->event_name) return ZMK_EV_EVENT_BUBBLE;

    if (!strcmp(e->event_name, SF_EVT_STAT) && e->event_data_size == sizeof(struct sf_status_msg)) {
        struct sf_status_msg msg;
        memcpy(&msg, e->event_data, sizeof(msg));
        if (msg.version == 1 && msg.theme <= 7) {
            atomic_set(&selected_theme, msg.theme);
            sofle_screen_apply_remote_status(&msg);
        }
        return ZMK_EV_EVENT_HANDLED;
    }

    if (!strcmp(e->event_name, SF_EVT_REQ) && e->event_data_size >= SF_VT_HEADER &&
        e->event_data_size <= SF_VT_HEADER + SF_VT_CHUNK) {
        struct sf_periph_req r = {.len = e->event_data_size};
        memcpy(r.data, e->event_data, e->event_data_size);
        (void)k_msgq_put(&periph_req_q, &r, K_NO_WAIT);
        return ZMK_EV_EVENT_HANDLED;
    }

    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(sf_periph_rx, periph_relay_rx);
ZMK_SUBSCRIPTION(sf_periph_rx, zmk_relay_event_received);

#endif
