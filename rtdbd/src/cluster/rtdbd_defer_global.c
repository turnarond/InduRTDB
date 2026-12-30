#include "rtdbd_defer_global.h"

#include "session/rtdbd_session.h"

static rtdbd_defer_queue_t g_defer_global;

rtdbd_defer_queue_t *rtdbd_defer_global(void)
{
    return &g_defer_global;
}

void rtdbd_defer_reset(void)
{
    rtdbd_defer_queue_init(&g_defer_global);
}
