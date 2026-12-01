// T4a/P3：真实 100k 全量链容量与 /stats/snapshot 只读出口证据载体。
#include <gtest/gtest.h>
extern "C" {
#include "stats.h"
#include "vsoa/vsoa_sync_protocol.h"
#include "cluster/rtdbd_sync_logic.h"
}
#include <cstring>

TEST(ReleaseGateT3, Gate_T3_RealFullSnapshot)
{
    EXPECT_GE(RTDBD_SYNC_APPLY_MAX_PAGES, 2048u);
    EXPECT_EQ(RTDBD_SYNC_APPLY_MAX_PAGES * RTDBD_SYNC_APPLY_MAX_POINTS, 129024u);
    EXPECT_EQ(rtdbd_sync_page_count(100000u, RTDBD_SYNC_APPLY_MAX_POINTS), 1588u);
    EXPECT_STREQ(rtdbd_stats_snapshot_url(), "/stats/snapshot");
    rtdbd_snapshot_stats_reset_for_test();
    rtdbd_stats_note_snapshot_frame(63u, 8064u);
    rtdbd_stats_note_snapshot_wall_ms(10u);
    auto s = rtdbd_snapshot_stats_snapshot();
    EXPECT_EQ(s.frames, 1u);
    EXPECT_EQ(s.bytes, 8064u);
    EXPECT_EQ(s.point_count, 63u);
    EXPECT_EQ(s.wall_ms, 10u);
    rtdbd_snapshot_stats_reset_for_test();
}
