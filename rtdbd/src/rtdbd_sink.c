/**
 * @file rtdbd_sink.c
 * @brief 运行期变更通知 sink 实现（见 rtdbd_sink.h）。
 */
#include "rtdbd_sink.h"

#include <stddef.h>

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
