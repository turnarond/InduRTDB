// T4b/P6：/stats/defer 只读出口与四字段真计数证据载体。
#include <gtest/gtest.h>
extern "C" {
#include "stats.h"
}
#include <cstring>

TEST(ReleaseGateP6, IR3_DeferredQueueExport)
{
    EXPECT_STREQ(rtdbd_stats_defer_url(), "/stats/defer");
    rtdbd_defer_stats_reset_for_test();
    auto s = rtdbd_defer_stats_snapshot();
    EXPECT_EQ(s.deferred_ops, 0u);
    EXPECT_EQ(s.callback_reconnect_attempts, 0u);
    EXPECT_EQ(s.sub_rebuild_ok, 0u);
    EXPECT_EQ(s.caps_reset_ok, 0u);
    rtdbd_stats_note_defer_executed();
    rtdbd_stats_note_callback_reconnect();
    rtdbd_stats_note_sub_rebuild_ok();
    rtdbd_stats_note_caps_reset_ok();
    s = rtdbd_defer_stats_snapshot();
    EXPECT_EQ(s.deferred_ops, 1u);
    EXPECT_EQ(s.callback_reconnect_attempts, 1u);
    EXPECT_EQ(s.sub_rebuild_ok, 1u);
    EXPECT_EQ(s.caps_reset_ok, 1u);
    rtdbd_defer_stats_reset_for_test();
}
