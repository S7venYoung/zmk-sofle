/* SPDX-License-Identifier: MIT */
#include "phone_uuid.h"
struct sofle_view {
    bt_gatt_attr_func_t callback;
    void *data;
    uint16_t first;
    bool visible;
};
static uint8_t sofle_visit(const struct bt_gatt_attr *attr, uint16_t handle, void *data) {
    struct sofle_view *v = data;
    if (!bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY)) {
        const struct bt_uuid *svc = attr->user_data;
        v->visible = !bt_uuid_cmp(svc, BT_UUID_GAP) || !bt_uuid_cmp(svc, BT_UUID_GATT) ||
                     !bt_uuid_cmp(svc, BT_UUID_DECLARE_128(SOFLE_LINK_UUID(0)));
    } else if (!bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY)) {
        v->visible = false;
    }
    if (handle >= v->first && v->visible) return v->callback(attr, handle, v->data);
    return BT_GATT_ITER_CONTINUE;
}
static void sofle_foreach(struct bt_conn *conn, uint16_t start, uint16_t end,
                          bt_gatt_attr_func_t cb, void *data) {
    if (conn->id == BT_ID_DEFAULT) {
        bt_gatt_foreach_attr(start, end, cb, data);
        return;
    }
    struct sofle_view v = {.callback = cb, .data = data, .first = start};
    bt_gatt_foreach_attr(1, end, sofle_visit, &v);
}
