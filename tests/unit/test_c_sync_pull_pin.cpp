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
