/**
 * @file test_c_sync_pull_pin.cpp
 * @brief issue #36：全量拉取会话 epoch 钉住纯逻辑（page 0 定值、后续页回放）。
 */
#include <gtest/gtest.h>

extern "C" {
#include "cluster/rtdbd_sync_logic.h"
}

TEST(PullEpochPin, PageZeroPinsCurrentEpoch) {
    uint64_t pin = 0u;
    EXPECT_EQ(rtdbd_pull_epoch_pin(&pin, 0u, 100u), 100u);
    EXPECT_EQ(pin, 100u);
}

TEST(PullEpochPin, LaterPagesReusePinnedEpochDespiteCurrentAdvance) {
    uint64_t pin = 100u;
    /* 源端在拉取期间连续写：current 101→102→103，页仍回放 100。 */
    EXPECT_EQ(rtdbd_pull_epoch_pin(&pin, 1u, 101u), 100u);
    EXPECT_EQ(rtdbd_pull_epoch_pin(&pin, 2u, 102u), 100u);
    EXPECT_EQ(rtdbd_pull_epoch_pin(&pin, 3u, 103u), 100u);
    EXPECT_EQ(pin, 100u);
}

TEST(PullEpochPin, NewPullRepinsOnPageZero) {
    uint64_t pin = 100u;
    EXPECT_EQ(rtdbd_pull_epoch_pin(&pin, 0u, 200u), 200u);
    EXPECT_EQ(pin, 200u);
}

TEST(PullEpochPin, UnpinnedLaterPageFallsBackToCurrent) {
    /* 断链重连后从中途页继续：无钉住值，退化为当前 epoch（接收端会因
     * (epoch,total_pages,node_id) 不一致重置回 page 0，安全路径）。 */
    uint64_t pin = 0u;
    EXPECT_EQ(rtdbd_pull_epoch_pin(&pin, 5u, 300u), 300u);
    EXPECT_EQ(pin, 300u);
}

TEST(PullEpochPin, NullPinReturnsCurrent) {
    EXPECT_EQ(rtdbd_pull_epoch_pin(nullptr, 3u, 42u), 42u);
}

/* issue #38：拉取停滞看门狗（页响应丢失/hello 丢失时不再永久卡死）。 */
TEST(PullStallWatchdog, NotInFlightNeverStalls) {
    EXPECT_FALSE(rtdbd_pull_stalled(1000u, 0u, false, 500u));
}

TEST(PullStallWatchdog, InFlightWithinTimeout) {
    EXPECT_FALSE(rtdbd_pull_stalled(1000u, 800u, true, 500u));
}

TEST(PullStallWatchdog, InFlightExceedsTimeout) {
    EXPECT_TRUE(rtdbd_pull_stalled(1500u, 800u, true, 500u));
}

TEST(PullStallWatchdog, ZeroProgressMarkerStallsWhenInFlight) {
    EXPECT_TRUE(rtdbd_pull_stalled(1000u, 0u, true, 500u));
}

/* issue #38：越界页空响应（page>=total）可忽略；界内空页仍按异常处理。 */
TEST(PullEmptyPage, OvershootPageIgnorable) {
    EXPECT_TRUE(rtdbd_pull_empty_page_ignorable(430u, 430u));
    EXPECT_TRUE(rtdbd_pull_empty_page_ignorable(431u, 430u));
}

TEST(PullEmptyPage, InRangeNotEmpty) {
    EXPECT_FALSE(rtdbd_pull_empty_page_ignorable(429u, 430u));
    EXPECT_FALSE(rtdbd_pull_empty_page_ignorable(0u, 430u));
}

TEST(PullEmptyPage, UnknownTotalNotIgnorable) {
    EXPECT_FALSE(rtdbd_pull_empty_page_ignorable(1u, 0u));
}
