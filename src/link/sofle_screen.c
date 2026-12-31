/* SPDX-License-Identifier: MIT */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <lvgl.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zmk/battery.h>
#include <zmk/event_manager.h>
#include <zmk/events/battery_state_changed.h>

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
#include <zmk/ble.h>
#include <zmk/endpoints.h>
#include <zmk/keymap.h>
#if IS_ENABLED(CONFIG_ZMK_WPM)
#include <zmk/wpm.h>
#endif
#else
#include <zmk/split/bluetooth/peripheral.h>
#endif

#include "sofle_link.h"

/* Compact 5x7 uppercase + digit + symbol font (columns, LSB at top). */
static const uint8_t font5x7[][5] = {
    /* 0..9 */
    {0x3E, 0x51, 0x49, 0x45, 0x3E}, {0x00, 0x42, 0x7F, 0x40, 0x00},
    {0x42, 0x61, 0x51, 0x49, 0x46}, {0x21, 0x41, 0x45, 0x4B, 0x31},
    {0x18, 0x14, 0x12, 0x7F, 0x10}, {0x27, 0x45, 0x45, 0x45, 0x39},
    {0x3C, 0x4A, 0x49, 0x49, 0x30}, {0x01, 0x71, 0x09, 0x05, 0x03},
    {0x36, 0x49, 0x49, 0x49, 0x36}, {0x06, 0x49, 0x49, 0x29, 0x1E},
    /* A..Z (index 10..35) */
    {0x7E, 0x11, 0x11, 0x11, 0x7E}, {0x7F, 0x49, 0x49, 0x49, 0x36},
    {0x3E, 0x41, 0x41, 0x41, 0x22}, {0x7F, 0x41, 0x41, 0x22, 0x1C},
    {0x7F, 0x49, 0x49, 0x49, 0x41}, {0x7F, 0x09, 0x09, 0x09, 0x01},
    {0x3E, 0x41, 0x49, 0x49, 0x7A}, {0x7F, 0x08, 0x08, 0x08, 0x7F},
    {0x00, 0x41, 0x7F, 0x41, 0x00}, {0x20, 0x40, 0x41, 0x3F, 0x01},
    {0x7F, 0x08, 0x14, 0x22, 0x41}, {0x7F, 0x40, 0x40, 0x40, 0x40},
    {0x7F, 0x02, 0x0C, 0x02, 0x7F}, {0x7F, 0x04, 0x08, 0x10, 0x7F},
    {0x3E, 0x41, 0x41, 0x41, 0x3E}, {0x7F, 0x09, 0x09, 0x09, 0x06},
    {0x3E, 0x41, 0x51, 0x21, 0x5E}, {0x7F, 0x09, 0x19, 0x29, 0x46},
    {0x46, 0x49, 0x49, 0x49, 0x31}, {0x01, 0x01, 0x7F, 0x01, 0x01},
    {0x3F, 0x40, 0x40, 0x40, 0x3F}, {0x1F, 0x20, 0x40, 0x20, 0x1F},
    {0x3F, 0x40, 0x38, 0x40, 0x3F}, {0x63, 0x14, 0x08, 0x14, 0x63},
    {0x07, 0x08, 0x70, 0x08, 0x07}, {0x61, 0x51, 0x49, 0x45, 0x43},
    /* 36:'%', 37:'-', 38:':', 39:'>', 40:'.', 41:'/' */
    {0x23, 0x13, 0x08, 0x64, 0x62}, {0x08, 0x08, 0x08, 0x08, 0x08},
    {0x00, 0x36, 0x36, 0x00, 0x00}, {0x00, 0x41, 0x22, 0x14, 0x08},
    {0x00, 0x60, 0x60, 0x00, 0x00}, {0x20, 0x10, 0x08, 0x04, 0x02},
};

static const uint8_t *glyph_for(char ch) {
    unsigned char c = (unsigned char)toupper((unsigned char)ch);
    if (c >= '0' && c <= '9') return font5x7[c - '0'];
    if (c >= 'A' && c <= 'Z') return font5x7[10 + (c - 'A')];
    if (c == '%') return font5x7[36];
    if (c == '-') return font5x7[37];
    if (c == ':') return font5x7[38];
    if (c == '>') return font5x7[39];
    if (c == '.') return font5x7[40];
    if (c == '/') return font5x7[41];
    return NULL;
}

static uint8_t fb[SF_SCREEN_BYTES];
static uint8_t l8_buf[SF_SCREEN_W * SF_SCREEN_H] __aligned(4);
static const lv_image_dsc_t img_dsc = {
    .header = {
        .magic = LV_IMAGE_HEADER_MAGIC,
        .cf = LV_COLOR_FORMAT_L8,
        .flags = LV_IMAGE_FLAGS_MODIFIABLE,
        .w = SF_SCREEN_W,
        .h = SF_SCREEN_H,
        .stride = SF_SCREEN_W,
    },
    .data_size = sizeof(l8_buf),
    .data = l8_buf,
};

static lv_obj_t *img_obj;
static atomic_t dirty = ATOMIC_INIT(1);
static uint32_t anim_tick;

static struct k_spinlock remote_lock;
static struct sf_status_msg remote_status;
static bool remote_valid;

void sofle_screen_refresh(void) { atomic_set(&dirty, 1); }

void sofle_screen_apply_remote_status(const struct sf_status_msg *msg) {
    if (!msg) return;
    k_spinlock_key_t k = k_spin_lock(&remote_lock);
    remote_status = *msg;
    remote_valid = true;
    k_spin_unlock(&remote_lock, k);
    atomic_set(&dirty, 1);
}

static inline void px(int x, int y, bool ink) {
    if (x < 0 || x >= (int)SF_SCREEN_W || y < 0 || y >= (int)SF_SCREEN_H) return;
    unsigned i = (unsigned)y * SF_SCREEN_W + (unsigned)x;
    uint8_t bit = (uint8_t)(0x80u >> (i & 7u));
    if (ink) fb[i >> 3] |= bit;
    else fb[i >> 3] &= (uint8_t)~bit;
}

static void box(int x, int y, int w, int h, bool ink) {
    for (int dy = 0; dy < h; dy++) {
        for (int dx = 0; dx < w; dx++) px(x + dx, y + dy, ink);
    }
}

static void frame_rect(int x, int y, int w, int h, bool ink) {
    box(x, y, w, 1, ink);
    box(x, y + h - 1, w, 1, ink);
    box(x, y, 1, h, ink);
    box(x + w - 1, y, 1, h, ink);
}

static void draw_text(int x, int y, const char *s, int scale, bool ink) {
    for (; *s; s++) {
        const uint8_t *g = glyph_for(*s);
        if (g) {
            for (int col = 0; col < 5; col++) {
                uint8_t bits = g[col];
                for (int row = 0; row < 7; row++) {
                    if (bits & (1u << row)) {
                        box(x + col * scale, y + row * scale, scale, scale, ink);
                    }
                }
            }
        }
        x += 6 * scale;
    }
}

static void draw_battery(int x, int y, uint8_t pct, bool ink, bool bg) {
    char txt[6];
    if (pct <= 100) snprintk(txt, sizeof(txt), "%u%%", (unsigned)pct);
    else strcpy(txt, "--");
    box(x, y, 60, 14, bg);
    box(x, y + 1, 27, 12, ink);
    box(x + 27, y + 4, 2, 6, ink);
    box(x + 2, y + 3, 23, 8, bg);
    if (pct <= 100) box(x + 3, y + 4, (21 * (int)pct + 50) / 100, 6, ink);
    draw_text(x + 32, y + 4, txt, 1, ink);
}

struct view_state {
    uint8_t theme;
    uint8_t bat;
    uint8_t layer;
    uint8_t wpm;
    bool usb;
    uint8_t ble_prof;
    bool connected;
    char layer_name[12];
};

static void read_state(struct view_state *s) {
    memset(s, 0, sizeof(*s));
    s->theme = (uint8_t)sofle_theme_selected();
    s->bat = zmk_battery_state_of_charge();
#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    s->connected = true;
    s->layer = zmk_keymap_highest_layer_active();
    const char *ln = zmk_keymap_layer_name(s->layer);
    if (ln) strncpy(s->layer_name, ln, sizeof(s->layer_name) - 1);
    else snprintk(s->layer_name, sizeof(s->layer_name), "L%u", (unsigned)s->layer);
    struct zmk_endpoint_instance ep = zmk_endpoint_get_selected();
    s->usb = (ep.transport == ZMK_TRANSPORT_USB);
    s->ble_prof = zmk_ble_active_profile_index();
#if IS_ENABLED(CONFIG_ZMK_WPM)
    s->wpm = zmk_wpm_get_state();
#endif
#else
    s->connected = zmk_split_bt_peripheral_is_connected();
    k_spinlock_key_t k = k_spin_lock(&remote_lock);
    bool rv = remote_valid;
    struct sf_status_msg rm = remote_status;
    k_spin_unlock(&remote_lock, k);
    if (rv) {
        s->layer = rm.layer;
        s->wpm = rm.wpm;
        s->usb = rm.output_usb != 0;
        s->ble_prof = rm.ble_profile;
        strncpy(s->layer_name, rm.layer_name[0] ? rm.layer_name : "L0", sizeof(s->layer_name) - 1);
    } else {
        strcpy(s->layer_name, "SYNC");
    }
#endif
}

static void render_custom(const struct sf_theme_data *t, const struct view_state *s,
                          uint32_t tick) {
    static const int8_t bounce[4] = {0, -2, 0, 2};
    const uint8_t *a = t->header;
    bool dark = (a[2] & 1u) != 0;
    int dy = (a[2] & 2u) ? bounce[tick & 3u] : 0;
    uint8_t frames = a[3] ? a[3] : 1u;
    const uint8_t *frame = t->frames[tick % frames];

    memset(fb, dark ? 0xFF : 0x00, sizeof(fb));
    for (int y = 0; y < a[7]; y++) {
        for (int x = 0; x < a[6]; x++) {
            if (frame[y * 12 + (x >> 3)] & (0x80u >> (x & 7))) {
                px((int)a[4] + x, (int)a[5] + y + dy, !dark);
            }
        }
    }

    /* Overlay 0: battery */
    if (a[8] != 255u) {
        draw_battery(a[8], a[9], s->bat, !dark, dark);
    }
    /* Overlay 1: mode badge */
    if (a[10] != 255u) {
        box(a[10], a[11], 34, 13, !dark);
        draw_text(a[10] + 5, a[11] + 3, "BLE", 1, dark);
    }
    /* Overlay 2: layer */
    if (a[12] != 255u) {
        char ltxt[6];
        snprintk(ltxt, sizeof(ltxt), "L%u", (unsigned)(s->layer + 1u));
        box(a[12], a[13], 23, 13, dark);
        draw_text(a[12] + 3, a[13] + 3, ltxt, 1, !dark);
    }
    /* Overlay 3: output */
    if (a[14] != 255u) {
        char otxt[6];
        if (!s->connected) strcpy(otxt, "--");
        else if (s->usb) strcpy(otxt, "USB");
        else snprintk(otxt, sizeof(otxt), "BLE%u", (unsigned)(s->ble_prof + 1u));
        box(a[14], a[15], 60, 18, dark);
        draw_text(a[14] + 1, a[15] + 2, otxt, 2, !dark);
    }
}

static void render_builtin(const struct view_state *s, uint32_t tick) {
    bool dark = (s->theme == 1 || s->theme == 6);
    bool ink = !dark;
    memset(fb, dark ? 0xFF : 0x00, sizeof(fb));

    char out[8];
    if (!s->connected) strcpy(out, "WAIT");
    else if (s->usb) strcpy(out, "USB");
    else snprintk(out, sizeof(out), "BLE%u", (unsigned)(s->ble_prof + 1u));

    char wpm[10];
    snprintk(wpm, sizeof(wpm), "%uWPM", (unsigned)s->wpm);
    const char *side = IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL) ? "SOFLE L" : "SOFLE R";

    switch (s->theme) {
    case 2: /* Minimal */
        draw_text(10, 8, out, 1, ink);
        draw_battery(96, 4, s->bat, ink, dark);
        draw_text(16, 26, s->layer_name[0] ? s->layer_name : "BASE", 3, ink);
        draw_text(10, 56, side, 1, ink);
        draw_text(108, 56, wpm, 1, ink);
        break;
    case 3: { /* Pixel Cat */
        int dy = (tick & 2u) ? 1 : 0;
        /* Cute cat head on left */
        frame_rect(10, 16 + dy, 40, 34, ink);
        /* Ears */
        box(12, 10 + dy, 8, 6, ink);
        box(40, 10 + dy, 8, 6, ink);
        /* Eyes (blink every 8 ticks) */
        if ((tick & 7u) == 0) {
            box(18, 28 + dy, 6, 2, ink);
            box(36, 28 + dy, 6, 2, ink);
        } else {
            box(19, 25 + dy, 4, 6, ink);
            box(37, 25 + dy, 4, 6, ink);
        }
        /* Nose + whiskers */
        box(28, 34 + dy, 4, 3, ink);
        box(2, 32 + dy, 7, 1, ink);
        box(2, 37 + dy, 7, 1, ink);
        box(51, 32 + dy, 7, 1, ink);
        box(51, 37 + dy, 7, 1, ink);
        /* Right status panel */
        draw_text(66, 6, out, 2, ink);
        draw_text(66, 26, s->layer_name, 1, ink);
        draw_battery(66, 38, s->bat, ink, dark);
        draw_text(66, 55, wpm, 1, ink);
        break;
    }
    case 4: { /* Wave */
        draw_text(6, 4, side, 1, ink);
        draw_text(68, 4, out, 1, ink);
        draw_battery(100, 1, s->bat, ink, dark);
        box(0, 16, SF_SCREEN_W, 1, ink);
        /* Animated bars */
        for (int i = 0; i < 16; i++) {
            int phase = ((int)tick + i) & 7;
            int h = 6 + (phase < 4 ? phase * 5 : (7 - phase) * 5);
            box(6 + i * 9, 48 - h, 6, h, ink);
        }
        draw_text(6, 54, s->layer_name, 1, ink);
        draw_text(104, 54, wpm, 1, ink);
        break;
    }
    case 5: /* Tactical 2x2 Grid */
        frame_rect(1, 1, 158, 66, ink);
        box(80, 1, 1, 66, ink);
        box(1, 34, 158, 1, ink);
        draw_text(8, 6, "OUT", 1, ink);
        draw_text(8, 18, out, 2, ink);
        draw_text(88, 6, "BAT", 1, ink);
        draw_battery(86, 17, s->bat, ink, dark);
        draw_text(8, 39, "LAYER", 1, ink);
        draw_text(8, 50, s->layer_name, 1, ink);
        draw_text(88, 39, "SPEED", 1, ink);
        draw_text(88, 50, wpm, 1, ink);
        break;
    case 6: { /* Retro Terminal */
        char l1[24], l2[24];
        snprintk(l1, sizeof(l1), "> %s %s", side, out);
        snprintk(l2, sizeof(l2), "> %s %u%% %uW", s->layer_name, (unsigned)s->bat, (unsigned)s->wpm);
        draw_text(6, 8, l1, 1, ink);
        draw_text(6, 26, l2, 1, ink);
        if (tick & 1u) box(6, 46, 8, 10, ink);
        break;
    }
    default: /* 0: Classic Light, 1: Classic Dark */
        box(0, 0, SF_SCREEN_W, 15, ink);
        draw_text(6, 4, side, 1, dark);
        draw_text(112, 4, out, 1, dark);
        draw_text(8, 22, s->layer_name[0] ? s->layer_name : "LAYER0", 2, ink);
        draw_battery(8, 46, s->bat, ink, dark);
        draw_text(100, 49, wpm, 1, ink);
        break;
    }
}

static void expand_to_l8(void) {
    for (unsigned i = 0; i < SF_SCREEN_W * SF_SCREEN_H; i++) {
        l8_buf[i] = (fb[i >> 3] & (0x80u >> (i & 7u))) ? 0u : 255u;
    }
}

static void refresh_timer_cb(lv_timer_t *timer) {
    ARG_UNUSED(timer);
    anim_tick++;
    struct view_state s;
    read_state(&s);

    bool animated = (s.theme == 3 || s.theme == 4 || s.theme == 6 || s.theme == 7);
    if (!animated && !atomic_cas(&dirty, 1, 0)) return;
    atomic_set(&dirty, 0);

    if (s.theme == 7) {
        struct sf_theme_data custom;
        if (sofle_theme_copy(&custom)) {
            render_custom(&custom, &s, anim_tick);
        } else {
            s.theme = 0;
            render_builtin(&s, anim_tick);
        }
    } else {
        render_builtin(&s, anim_tick);
    }

    expand_to_l8();
    if (img_obj) lv_obj_invalidate(img_obj);
}

static int bat_ev(const zmk_event_t *eh) {
    ARG_UNUSED(eh);
    atomic_set(&dirty, 1);
    return ZMK_EV_EVENT_BUBBLE;
}
ZMK_LISTENER(sf_scr_bat, bat_ev);
ZMK_SUBSCRIPTION(sf_scr_bat, zmk_battery_state_changed);

lv_obj_t *zmk_display_status_screen(void) {
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(screen, 0, 0);
    lv_obj_set_style_border_width(screen, 0, 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);

    img_obj = lv_image_create(screen);
    lv_image_set_src(img_obj, &img_dsc);
    lv_obj_set_pos(img_obj, 0, 0);

    atomic_set(&dirty, 1);
    refresh_timer_cb(NULL);
    lv_timer_create(refresh_timer_cb, 280, NULL);
    return screen;
}
