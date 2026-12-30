/**
 * @file test_c_epoch.cpp
 * @brief S1 全局 epoch 原语单测：单调非零、陈旧帧拒绝、advance_to、字典序键。
 */
#include <gtest/gtest.h>

extern "C" {
#include "cluster/rtdbd_epoch.h"
}

#include <cstring>
#include <string>

TEST(RtdbdEpoch, NextMonotonicAndNonZero)
{
    rtdbd_epoch_reset_for_test();
    uint64_t a = rtdbd_epoch_next();
    uint64_t b = rtdbd_epoch_next();
    uint64_t c = rtdbd_epoch_next();
    EXPECT_NE(a, 0u);
    EXPECT_GT(b, a);
    EXPECT_GT(c, b);
    EXPECT_EQ(rtdbd_epoch_current(), c);
}

/* epoch 分离：known_max 独立单调、不回退、与 current 解耦、reset 双清。 */
TEST(RtdbdEpoch, KnownMaxSeparateFromCurrent)
{
    rtdbd_epoch_reset_for_test();
    EXPECT_EQ(rtdbd_epoch_known_max(), 0u);          /* 双清 */
    rtdbd_epoch_observe_known_max(10u);
    EXPECT_EQ(rtdbd_epoch_known_max(), 10u);
    rtdbd_epoch_observe_known_max(5u);               /* 小值不回退 */
    EXPECT_EQ(rtdbd_epoch_known_max(), 10u);
    EXPECT_EQ(rtdbd_epoch_current(), 0u);            /* observe 不碰 current */
    uint64_t c = rtdbd_epoch_next();                 /* 本地写只推进 current */
    EXPECT_EQ(rtdbd_epoch_current(), c);
    EXPECT_EQ(rtdbd_epoch_known_max(), 10u);         /* known_max 不受 next 影响 */
    /* 复合 epoch（issue #32）：用编码值表达"更高 epoch"（seq=20）。 */
    const uint64_t higher = 20ull << 16;
    rtdbd_epoch_advance_to(higher);                  /* apply 只推进 current */
    EXPECT_EQ(rtdbd_epoch_current(), higher);
    EXPECT_EQ(rtdbd_epoch_known_max(), 10u);         /* apply 不写 observed */
    rtdbd_epoch_reset_for_test();
    EXPECT_EQ(rtdbd_epoch_known_max(), 0u);
    EXPECT_EQ(rtdbd_epoch_current(), 0u);
}

TEST(RtdbdEpoch, StaleFrameRejected)
{
    rtdbd_epoch_reset_for_test();
    uint64_t e1 = rtdbd_epoch_next();
    uint64_t e2 = rtdbd_epoch_next();
    EXPECT_FALSE(rtdbd_epoch_is_stale(e2));   // 当前帧
    EXPECT_TRUE(rtdbd_epoch_is_stale(e1));    // 旧帧被拒（epoch < current）
    EXPECT_FALSE(rtdbd_epoch_is_stale(e2 + 1)); // 未来帧由 S2 backlog 处理，不在此判 stale
}

TEST(RtdbdEpoch, AdvanceTo)
{
    rtdbd_epoch_reset_for_test();
    (void)rtdbd_epoch_next();
    const uint64_t higher = 1000ull << 16; /* 复合 epoch 的 seq=1000 */
    rtdbd_epoch_advance_to(higher);
    EXPECT_EQ(rtdbd_epoch_current(), higher);
    uint64_t n = rtdbd_epoch_next();
    EXPECT_GT(n, higher);
    // 小值不回退
    rtdbd_epoch_advance_to(5ull << 16);
    EXPECT_EQ(rtdbd_epoch_current(), n);
}

TEST(RtdbdEpoch, OrderingKey)
{
    rtdbd_epoch_key_t k1, k2, k3;
    ASSERT_EQ(rtdbd_epoch_key(10u, 100u, "node-a", &k1), RTDBD_EPOCH_KEY_OK);
    ASSERT_EQ(rtdbd_epoch_key(10u, 100u, "node-b", &k2), RTDBD_EPOCH_KEY_OK);
    ASSERT_EQ(rtdbd_epoch_key(11u, 100u, "node-a", &k3), RTDBD_EPOCH_KEY_OK);
    // 同 epoch 不同 node_id 可区分（字典序）
    EXPECT_NE(std::memcmp(&k1, &k2, sizeof(k1)), 0);
    // epoch 为主序：epoch 11 > 10
    EXPECT_GT(rtdbd_epoch_key_compare(&k3, &k1), 0);
    EXPECT_LT(rtdbd_epoch_key_compare(&k1, &k3), 0);
}

/* ── 复合 epoch（issue #32 修复）：epoch = seq << 16 | node_index ─────────────
 * 并发写时双方独立 +1 但节点索引不同 ⇒ epoch 不再碰撞（同 epoch 数据分裂的
 * 根因）；同 seq 下数值大者胜，拉取判据（winner_epoch > current）天然收敛，
 * 无需摘要比较。 */

TEST(RtdbdEpoch, NodeIndexMakesConcurrentWritesUnique)
{
    rtdbd_epoch_reset_for_test();
    rtdbd_epoch_bind_node("node-a");
    const uint16_t ia = rtdbd_epoch_node_index();
    ASSERT_NE(ia, 0u);
    const uint64_t a1 = rtdbd_epoch_next();

    rtdbd_epoch_reset_for_test();
    rtdbd_epoch_bind_node("node-b");
    const uint16_t ib = rtdbd_epoch_node_index();
    ASSERT_NE(ib, 0u);
    ASSERT_NE(ia, ib); /* 样本 node_id 的 FNV 低 16 位不同 */
    const uint64_t b1 = rtdbd_epoch_next();

    /* 同一序号（并发写的起点），epoch 值不同 ⇒ 不再产生同 epoch 分裂。 */
    EXPECT_EQ(a1 >> 16, 1u);
    EXPECT_EQ(b1 >> 16, 1u);
    EXPECT_NE(a1, b1);
    EXPECT_EQ(a1 & 0xFFFFu, static_cast<unsigned>(ia));
    EXPECT_EQ(b1 & 0xFFFFu, static_cast<unsigned>(ib));

    /* 确定性裁决：数值大者为 winner；小节点 apply 后 winner>current 不再成立
     * ⇒ 无拉取循环。 */
    const uint64_t win = (a1 > b1) ? a1 : b1;
    const uint64_t lose = (a1 > b1) ? b1 : a1;
    EXPECT_GT(win, lose);
    rtdbd_epoch_advance_to(win);
    EXPECT_EQ(rtdbd_epoch_current(), win);
    EXPECT_FALSE(win > rtdbd_epoch_current());
}

TEST(RtdbdEpoch, NextStaysMonotonicWithNodeIndex)
{
    rtdbd_epoch_reset_for_test();
    rtdbd_epoch_bind_node("node-a");
    const uint16_t idx = rtdbd_epoch_node_index();
    uint64_t prev = 0u;
    for (uint64_t i = 1u; i <= 4u; ++i) {
        const uint64_t e = rtdbd_epoch_next();
        EXPECT_GT(e, prev);
        EXPECT_EQ(e >> 16, i);
        EXPECT_EQ(e & 0xFFFFu, static_cast<unsigned>(idx));
        prev = e;
    }
}

/* sidecar 旧值（无节点位的纯序号）恢复：映射为 (seq << 16) | 本机节点索引，
 * 保持单调且与升级后集群的复合 epoch 可比。 */
TEST(RtdbdEpoch, RebasePersistedSequenceToNodeIndex)
{
    rtdbd_epoch_reset_for_test();
    rtdbd_epoch_bind_node("node-b");
    const uint16_t idx = rtdbd_epoch_node_index();
    const uint64_t r = rtdbd_epoch_rebase_persisted(7u, idx);
    EXPECT_EQ(r >> 16, 7u);
    EXPECT_EQ(r & 0xFFFFu, static_cast<unsigned>(idx));
    rtdbd_epoch_advance_to(r);
    const uint64_t n = rtdbd_epoch_next();
    EXPECT_GT(n, r);
    EXPECT_EQ(n >> 16, 8u);
    EXPECT_EQ(n & 0xFFFFu, static_cast<unsigned>(idx));
    EXPECT_EQ(rtdbd_epoch_rebase_persisted(0u, idx), 0u); /* 无恢复 */
}

/* sidecar 恢复按显式格式版本决策（评审 P1）：复合值可能来自 apply 对端快照
 * （低 16 位 = 对端索引），必须原样恢复，禁止位型猜测；仅旧格式才 rebase。 */
TEST(RtdbdEpoch, RestoreValueUsesFormatVersionNotBitHeuristic)
{
    rtdbd_epoch_reset_for_test();
    rtdbd_epoch_bind_node("node-b");
    const uint16_t self_idx = rtdbd_epoch_node_index();
    const uint16_t peer_idx = static_cast<uint16_t>(self_idx ^ 0x1234u);
    ASSERT_NE(peer_idx, self_idx);
    const uint64_t peer_composite = (5ull << 16) | peer_idx;
    /* 复合格式（fmt=2）：即使低 16 位是本机索引以外的"对端索引"，也原样恢复。 */
    EXPECT_EQ(rtdbd_epoch_restore_value(RTDBD_EPOCH_FILE_FMT_COMPOSITE,
                                        peer_composite, self_idx),
              peer_composite);
    /* 旧格式（fmt=1，纯序号）：左移映射到本机节点索引。 */
    EXPECT_EQ(rtdbd_epoch_restore_value(RTDBD_EPOCH_FILE_FMT_LEGACY, 7ull, self_idx),
              (7ull << RTDBD_EPOCH_SEQ_SHIFT) | self_idx);
    EXPECT_EQ(rtdbd_epoch_restore_value(RTDBD_EPOCH_FILE_FMT_LEGACY, 0ull, self_idx),
              0ull);
}

TEST(RtdbdEpoch, UnboundNodeUsesZeroIndexCompatibly)
{
    rtdbd_epoch_reset_for_test(); /* 未 bind：node_index=0（单节点/无同步部署） */
    const uint64_t e = rtdbd_epoch_next();
    EXPECT_EQ(e & 0xFFFFu, 0u);
    EXPECT_EQ(e >> 16, 1u);
}
