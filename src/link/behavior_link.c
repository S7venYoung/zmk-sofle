/* SPDX-License-Identifier: MIT */
#define DT_DRV_COMPAT sofle_behavior_link

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <drivers/behavior.h>
#include <zmk/behavior.h>
#include "sofle_link.h"

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

static uint32_t started_ms;
static atomic_t pending_steps;

static void advance_theme(struct k_work *work) {
    ARG_UNUSED(work);
    uint32_t steps = (uint32_t)atomic_set(&pending_steps, 0);
    if (!steps) return;
    int32_t max_theme = sofle_theme_ready() ? 7 : 6;
    int32_t count = max_theme + 1;
    int32_t current = sofle_theme_selected();
    if (current < 0 || current > max_theme) current = 0;
    int32_t next = (current + (int32_t)(steps % (uint32_t)count)) % count;
    if (sofle_theme_set_selected(next) == 0) {
        sofle_screen_refresh();
    }
}
static K_WORK_DEFINE(advance_work, advance_theme);

static int on_pressed(struct zmk_behavior_binding *binding,
                      struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    started_ms = k_uptime_get_32();
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_released(struct zmk_behavior_binding *binding,
                       struct zmk_behavior_binding_event event) {
    ARG_UNUSED(binding);
    ARG_UNUSED(event);
    uint32_t held = k_uptime_get_32() - started_ms;
    if (held >= 2000U) {
        sofle_phone_open(held);
    } else {
        atomic_inc(&pending_steps);
        k_work_submit(&advance_work);
    }
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api link_behavior_api = {
    .binding_pressed = on_pressed,
    .binding_released = on_released,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif
};

#define LINK_INST(n)                                                                               \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, NULL, POST_KERNEL,                                \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &link_behavior_api);

DT_INST_FOREACH_STATUS_OKAY(LINK_INST)
#endif
