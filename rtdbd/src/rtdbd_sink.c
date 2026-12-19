/**
 * @file rtdbd_sink.c
 * @brief 运行期变更通知 sink 实现（见 rtdbd_sink.h）。
 */
#include "rtdbd_sink.h"

#include <stddef.h>
#include <string.h>

static rtdbd_embed_change_fn g_change_fn = NULL;
static void* g_change_ctx = NULL;

void rtdbd_sink_set(rtdbd_embed_change_fn fn, void* ctx)
{
    g_change_fn = fn;
    g_change_ctx = ctx;
}

void rtdbd_sink_clear(void)
{
    g_change_fn = NULL;
    g_change_ctx = NULL;
}

bool rtdbd_sink_active(void)
{
    return g_change_fn != NULL;
}

void rtdbd_sink_emit(const rtdbd_embed_change_t* ev)
{
    if (!g_change_fn || !ev) return;
    g_change_fn(g_change_ctx, ev);
}

void rtdbd_sink_emit_point(indurtdb_t* h, uint32_t point_id, uint8_t source)
{
    if (!g_change_fn || !h) return;
    indurtdb_point_t pt;
    if (indurtdb_h_read_point(h, point_id, &pt) != 0) return;

    rtdbd_embed_change_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.point_id     = point_id;
    ev.type         = pt.type;
    ev.quality      = pt.quality;
    ev.timestamp_ns = pt.timestamp_ns;
    ev.source_ts_ns = pt.source_timestamp_ns;
    ev.source       = source;
    if (pt.type == INDURTDB_TYPE_STRING) {
        memcpy(ev.value_str, pt.value.str, sizeof(ev.value_str));
        ev.value_str[sizeof(ev.value_str) - 1u] = '\0';
        size_t len = strnlen(ev.value_str, sizeof(ev.value_str) - 1u);
        ev.value_len = (uint8_t)len;
    } else {
        memcpy(&ev.value_bits, &pt.value, sizeof(ev.value_bits));
    }
    rtdbd_sink_emit(&ev);
}
