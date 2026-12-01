// T4c/P9：/stats/notify-gate 32B 出口与 UDS caps-only 真计数证据载体。
#include <gtest/gtest.h>
extern "C" {
#include "stats.h"
#include "session/rtdbd_session.h"
}
#include <cstring>

TEST(ReleaseGateP9, IR5_NotifyGateExport)
{
    EXPECT_STREQ(rtdbd_stats_notify_gate_url(), "/stats/notify-gate");
    EXPECT_EQ(sizeof(rtdbd_notify_counters_t), 32u);
    rtdbd_notify_stats_reset_for_test();
    rtdbd_stats_note_rbe_gate_hit();
    rtdbd_stats_note_rbe_gate_miss();
    rtdbd_stats_note_caps_only_done();
    auto s = rtdbd_notify_stats_snapshot();
    EXPECT_EQ(s.rbe_gate_hits, 1u);
    EXPECT_EQ(s.rbe_gate_misses, 1u);
    EXPECT_EQ(s.snapshot_done_caps_only, 1u);
    EXPECT_EQ(s.peer_notify_leak, 0u); // 13 号权威：恒 0
    rtdbd_notify_stats_reset_for_test();
}
