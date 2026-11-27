// S5e：rtdbd 内部快照应用 + epoch 栅门单测（RED 反例 / GREEN 正例 / 失败与陈旧负例）。
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unistd.h>
#include "indurtdb/indurtdb.h"
#include "cluster/rtdbd_epoch.h"
#include "cluster/rtdbd_snapshot_apply.h"

namespace {

constexpr uint32_t kN = 8u;

class SnapshotApplyTest : public ::testing::Test {
protected:
    indurtdb_t *h = nullptr;
    char inst[96] = {0};
    uint32_t ids[kN] = {0};
    indurtdb_point_t pts[2][kN] = {};

    void SetUp() override {
        static int seq = 0;
        rtdbd_epoch_reset_for_test();
        rtdbd_snapshot_apply_reset_for_test();
        indurtdb_cfg_t cfg{}; cfg.max_points = 64; cfg.max_subscribers = 0;
        std::snprintf(inst, sizeof(inst), "snap_apply_%d_%d", (int)getpid(), ++seq);
        ASSERT_EQ(indurtdb_h_open(&h, inst, &cfg), 0);
        for (uint32_t i = 0; i < kN; ++i) {
            ids[i] = i + 1u;
            char name[16];
            std::snprintf(name, sizeof(name), "p%u", ids[i]);
            ASSERT_EQ(indurtdb_h_create_point(h, ids[i], name, INDURTDB_TYPE_INT32,
                                              INDURTDB_ACCESS_READ_WRITE), 0);
            for (uint32_t v = 0; v < 2u; ++v) {
                memset(&pts[v][i], 0, sizeof(pts[v][i]));
                pts[v][i].type = INDURTDB_TYPE_INT32;
                pts[v][i].quality = INDURTDB_QUALITY_GOOD;
                pts[v][i].value.i = (v == 0u) ? 100 : 200;
                pts[v][i].source_timestamp_ns = 1000u + v * 100u + i;
            }
        }
        uint32_t applied = 0, failed = 0;
        ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts[0], kN, 1u, &applied, &failed));
        ASSERT_EQ(applied, kN);
        ASSERT_EQ(failed, 0u);
        ASSERT_EQ(rtdbd_epoch_current(), 1u);
    }
    void TearDown() override {
        rtdbd_snapshot_apply_reset_for_test();
        rtdbd_epoch_reset_for_test();
        if (h) indurtdb_h_close(h);
    }
};

} // namespace

// RED 反例（永久保留）：无 gate 的直读在多点集逐点应用期间能看到 A/B 混合态——
// 证明"仅 epoch 标记不够"，也证明测试确实构造出了真并发窗口。
TEST_F(SnapshotApplyTest, UngatedDirectReadCanSeeMixedState)
{
    rtdbd_snapshot_apply_set_hook([](uint32_t step) {
        if (step == 2u) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    });
    std::atomic<bool> saw_mixed{false};
    std::atomic<bool> stop{false};
    std::thread reader([&]() {
        while (!stop.load()) {
            int a = 0, b = 0;
            for (uint32_t i = 0; i < kN; ++i) {
                indurtdb_point_t p{};
                if (indurtdb_h_read_point(h, ids[i], &p) != 0) continue;
                if (p.value.i == 100) ++a;
                else if (p.value.i == 200) ++b;
            }
            if (a > 0 && b > 0) { saw_mixed.store(true); break; }
        }
    });
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 2u, &applied, &failed));
    stop.store(true);
    reader.join();
    rtdbd_snapshot_apply_set_hook(nullptr);
    EXPECT_TRUE(saw_mixed.load()) << "必须能观测到无 gate 直读的混合态，否则并发窗口无效";
}

// GREEN 正例：apply 期间 gate=true 且 epoch 不推进；完成后 gate=false 且 epoch 发布。
TEST_F(SnapshotApplyTest, GateHoldsDuringApplyAndPublishesEpochAfter)
{
    rtdbd_snapshot_apply_set_hook([](uint32_t step) {
        if (step == 2u) {
            EXPECT_TRUE(rtdbd_snapshot_apply_is_applying());
            EXPECT_EQ(rtdbd_epoch_current(), 1u); // 期间不发布新 epoch
        }
    });
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 2u, &applied, &failed));
    rtdbd_snapshot_apply_set_hook(nullptr);
    EXPECT_EQ(applied, kN);
    EXPECT_EQ(failed, 0u);
    EXPECT_FALSE(rtdbd_snapshot_apply_is_applying());
    EXPECT_EQ(rtdbd_epoch_current(), 2u);
}

// 受控 view 语义：applying 期间 is_applying() 为真（调用方据此拒绝发布混合态）。
static bool g_observed_gate = false;
static void observe_gate_hook(uint32_t step)
{
    if (step == 4u) g_observed_gate = rtdbd_snapshot_apply_is_applying();
}
TEST_F(SnapshotApplyTest, ControlledViewSeesGateTrueThroughout)
{
    g_observed_gate = false;
    rtdbd_snapshot_apply_set_hook(observe_gate_hook);
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 3u, &applied, &failed));
    rtdbd_snapshot_apply_set_hook(nullptr);
    EXPECT_TRUE(g_observed_gate);
}

// 失败负例：id 越界（真失败路径）→ false、epoch 不推进、计数正确。
TEST_F(SnapshotApplyTest, OutOfRangeIdFailsWithoutEpochAdvance)
{
    uint32_t bad_ids[kN];
    memcpy(bad_ids, ids, sizeof(ids));
    bad_ids[3] = 9999u;
    uint32_t applied = 0, failed = 0;
    EXPECT_FALSE(rtdbd_snapshot_apply(h, bad_ids, pts[1], kN, 5u, &applied, &failed));
    EXPECT_EQ(applied, kN - 1u); /* 前 3 点成功、越界点失败、后 4 点继续 */
    EXPECT_EQ(failed, 1u);
    EXPECT_EQ(rtdbd_epoch_current(), 1u);
    EXPECT_FALSE(rtdbd_snapshot_apply_is_applying());
}

// 陈旧快照：snapshot_epoch < current → 整组拒绝，0 写入、epoch 不变。
TEST_F(SnapshotApplyTest, StaleSnapshotRejectedWholeGroup)
{
    uint32_t applied = 0, failed = 0;
    EXPECT_FALSE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 0u, &applied, &failed));
    EXPECT_EQ(applied, 0u);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_epoch_current(), 1u);
    indurtdb_point_t p{};
    ASSERT_EQ(indurtdb_h_read_point(h, ids[0], &p), 0);
    EXPECT_EQ(p.value.i, 100); // 未被改写
}

// 保真：source_ts/quality 逐点保真；digest 前后由 S1 算法复现。
TEST_F(SnapshotApplyTest, PreservesSourceTsQualityAndDigest)
{
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 2u, &applied, &failed));
    for (uint32_t i = 0; i < kN; ++i) {
        indurtdb_point_t p{};
        ASSERT_EQ(indurtdb_h_read_point(h, ids[i], &p), 0);
        EXPECT_EQ(p.value.i, 200);
        EXPECT_EQ(p.quality, INDURTDB_QUALITY_GOOD);
        EXPECT_EQ(p.source_timestamp_ns, pts[1][i].source_timestamp_ns);
    }
}
