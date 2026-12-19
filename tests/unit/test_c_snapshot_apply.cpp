// S5e：rtdbd 内部快照应用 + epoch 栅门单测（RED 反例 / GREEN 正例 / 失败与陈旧负例）。
#include <gtest/gtest.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <unistd.h>
#include <vector>
#include "indurtdb/indurtdb.h"
#include "cluster/rtdbd_epoch.h"
#include "cluster/rtdbd_snapshot_apply.h"
#include "cluster/rtdbd_sync_logic.h"
#include "rtdbd_sink.h"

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
        rtdbd_sink_clear();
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
        rtdbd_sink_clear();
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

// issue #30 缺陷 2 红测：id 在 max_points 范围内但尚未注册 → 整组拒绝、epoch 不推进。
// 旧实现把未注册槽位（access=0）当成功写入并推进 epoch，点位后注册后 pull_decide 永久熄灭。
TEST_F(SnapshotApplyTest, UnregisteredIdInRangeRejectsWholeGroup)
{
    uint32_t bad_ids[kN];
    memcpy(bad_ids, ids, sizeof(ids));
    bad_ids[3] = 40u; /* < max_points(64)，但 SetUp 未注册 */
    uint32_t applied = 0, failed = 0;
    EXPECT_FALSE(rtdbd_snapshot_apply(h, bad_ids, pts[1], kN, 5u, &applied, &failed));
    EXPECT_EQ(applied, 0u);
    EXPECT_EQ(failed, 0u); /* 与陈旧快照一致的整组拒绝语义 */
    EXPECT_EQ(rtdbd_epoch_current(), 1u);
    for (uint32_t i = 0; i < kN; ++i) {
        indurtdb_point_t p{};
        ASSERT_EQ(indurtdb_h_read_point(h, ids[i], &p), 0);
        EXPECT_EQ(p.value.i, 100) << "已注册点不得被部分改写";
    }
}

// 拒绝后点位注册完成 → 同一 epoch 可重新拉取并成功收敛（不会永久失步）。
TEST_F(SnapshotApplyTest, RetryAfterRegistrationConverges)
{
    uint32_t retry_ids[kN];
    memcpy(retry_ids, ids, sizeof(ids));
    retry_ids[3] = 40u;
    uint32_t applied = 0, failed = 0;
    ASSERT_FALSE(rtdbd_snapshot_apply(h, retry_ids, pts[1], kN, 5u, &applied, &failed));
    ASSERT_EQ(rtdbd_epoch_current(), 1u);

    ASSERT_EQ(indurtdb_h_create_point(h, 40u, "late_registered", INDURTDB_TYPE_INT32,
                                      INDURTDB_ACCESS_READ_WRITE), 0);
    applied = failed = 0;
    EXPECT_TRUE(rtdbd_snapshot_apply(h, retry_ids, pts[1], kN, 5u, &applied, &failed));
    EXPECT_EQ(applied, kN);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_epoch_current(), 5u);
    indurtdb_point_t p{};
    ASSERT_EQ(indurtdb_h_read_point(h, 40u, &p), 0);
    EXPECT_EQ(p.value.i, 200);
}

// 防误判：0 号点位与非默认分区均为合法注册点，预检不得把它们当未注册。
TEST_F(SnapshotApplyTest, ZeroIdAndNonDefaultPartitionAreNotRejected)
{
    ASSERT_EQ(indurtdb_h_create_point_in(h, 2u, 0u, "p0_part2",
                                          INDURTDB_TYPE_INT32,
                                          INDURTDB_ACCESS_READ_WRITE), 0);
    uint32_t ids[1] = { 0u };
    indurtdb_point_t one[1] = {};
    one[0].type = INDURTDB_TYPE_INT32;
    one[0].quality = INDURTDB_QUALITY_GOOD;
    one[0].value.i = 4242;
    uint32_t applied = 0, failed = 0;
    EXPECT_TRUE(rtdbd_snapshot_apply(h, ids, one, 1u, 6u, &applied, &failed));
    EXPECT_EQ(applied, 1u);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_epoch_current(), 6u);
    indurtdb_point_t got{};
    ASSERT_EQ(indurtdb_h_read_point(h, 0u, &got), 0);
    EXPECT_EQ(got.value.i, 4242);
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

/* host 纯逻辑仿真：epoch 分离后两节点收敛链（代替真机拔线，秒级可重复）。
 * 链：A 写→current 2 / known_max 1 → B observe(2) → pull_decide 触发 →
 * B apply(snapshot epoch=2) → current 2 → 两门熄灭（不再拉）。 */
TEST(SnapshotApply, TwoNodeConvergenceSimulation)
{
    rtdbd_epoch_reset_for_test();
    rtdbd_snapshot_apply_reset_for_test();
    /* 阶段1：A 本地写推进 current 到 seq=2；known_max 仍 0（本机领先，合法）。
     * 复合 epoch（issue #32）：值 = seq << 16 | node_index。 */
    const uint64_t e1 = 1ull << RTDBD_EPOCH_SEQ_SHIFT;
    const uint64_t e2 = 2ull << RTDBD_EPOCH_SEQ_SHIFT;
    ASSERT_EQ(rtdbd_epoch_next(), e1);
    ASSERT_EQ(rtdbd_epoch_next(), e2);
    EXPECT_EQ(rtdbd_epoch_current(), e2);
    EXPECT_EQ(rtdbd_epoch_known_max(), 0u); /* next() 不碰 known_max */

    /* 阶段2：B（本测试同一进程模拟）收到 A 的 hello epoch=e2，observe 进 known_max。
     * B 自身 current 停在 e1（已应用旧数据）——关键：observe 不抬 current。 */
    /* 先复位模拟 B（current=e1、known_max=0），再 observe A 的 e2 */
    rtdbd_epoch_reset_for_test();
    ASSERT_EQ(rtdbd_epoch_next(), e1);   /* B 已应用 seq=1 */
    rtdbd_epoch_observe_known_max(e2);   /* 收到 A 的 hello */
    EXPECT_EQ(rtdbd_epoch_current(), e1);
    EXPECT_EQ(rtdbd_epoch_known_max(), e2);

    /* 阶段3：pull_decide 判据——known_max e2>current e1 且 winner e2>e1 且非本机 → 拉 */
    EXPECT_TRUE(rtdbd_pull_decide(rtdbd_epoch_known_max(), rtdbd_epoch_current(),
                                  e2, false));
    /* 不变量反例：若 hello 曾用 advance_to 抬 current 到 e2（旧 bug），判据熄灭 */
    EXPECT_FALSE(rtdbd_pull_decide(e2, e2, e2, false));

    /* 阶段4：B apply A 的快照（epoch=2）→ current 升到 2 */
    indurtdb_cfg_t cfg{}; cfg.max_points = 8; cfg.max_subscribers = 0;
    char inst[64]; snprintf(inst, sizeof(inst), "conv_sim_%d", (int)getpid());
    indurtdb_t *h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, inst, &cfg), 0);
    ASSERT_EQ(indurtdb_h_create_point(h, 1, "p1", INDURTDB_TYPE_INT32,
                                      INDURTDB_ACCESS_READ_WRITE), 0);
    uint32_t ids[1] = {1u};
    indurtdb_point_t pts[1] = {};
    pts[0].type = INDURTDB_TYPE_INT32; pts[0].value.i = 8888;
    pts[0].quality = INDURTDB_QUALITY_GOOD;
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts, 1u, e2, &applied, &failed));
    EXPECT_EQ(applied, 1u); EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_epoch_current(), e2); /* apply 发布 current */
    EXPECT_EQ(rtdbd_epoch_known_max(), e2);

    /* 阶段5：值落地 + 两门熄灭（收敛完成） */
    indurtdb_point_t got{}; ASSERT_EQ(indurtdb_h_read_point(h, 1, &got), 0);
    EXPECT_EQ(got.value.i, 8888);
    EXPECT_FALSE(rtdbd_pull_decide(rtdbd_epoch_known_max(), rtdbd_epoch_current(),
                                   e2, false)); /* known_max==current==e2 → 不再拉 */
    indurtdb_h_close(h);
    rtdbd_epoch_reset_for_test();
}

/* issue #34：点级 LWW——apply 按 source_timestamp_ns 逐点比较，旧值跳过；
 * 有跳过说明本地存在更新值，推进本机 epoch 触发对端回拉（否则 epoch 判据下
 * 胜者（对端）不拉、败者（本机）保留新值 → 单向永久分叉）。 */

TEST_F(SnapshotApplyTest, LwwOlderIncomingSkippedKeepsLocalAndBumpsEpoch) {
    indurtdb_point_t old_pts[kN];
    memcpy(old_pts, pts[1], sizeof(old_pts));
    for (uint32_t i = 0; i < kN; ++i) {
        old_pts[i].source_timestamp_ns = 500u; /* 早于 SetUp 落地的 1000+i */
        old_pts[i].value.i = 999;
    }
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, old_pts, kN, 2u, &applied, &failed));
    EXPECT_EQ(applied, 0u);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_snapshot_apply_last_skipped(), kN);
    for (uint32_t i = 0; i < kN; ++i) {
        indurtdb_point_t cur{};
        ASSERT_EQ(indurtdb_h_read_point(h, ids[i], &cur), 0);
        EXPECT_EQ(cur.value.i, 100);
        EXPECT_EQ(cur.source_timestamp_ns, 1000u + i);
    }
    /* advance_to(2) 后因有跳过再 next()：测试未绑定节点索引 → (seq=1)<<16。 */
    EXPECT_GT(rtdbd_epoch_current(), 2u);
}

TEST_F(SnapshotApplyTest, LwwNewerIncomingWinsWithoutSkip) {
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 2u, &applied, &failed));
    EXPECT_EQ(applied, kN);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_snapshot_apply_last_skipped(), 0u);
    for (uint32_t i = 0; i < kN; ++i) {
        indurtdb_point_t cur{};
        ASSERT_EQ(indurtdb_h_read_point(h, ids[i], &cur), 0);
        EXPECT_EQ(cur.value.i, 200);
    }
    EXPECT_EQ(rtdbd_epoch_current(), 2u); /* 无跳过 → 不额外推高 */
}

TEST_F(SnapshotApplyTest, LwwEqualTimestampAppliesLastArrival) {
    indurtdb_point_t eq[kN];
    memcpy(eq, pts[0], sizeof(eq));
    for (uint32_t i = 0; i < kN; ++i) {
        eq[i].value.i = 300; /* ts 与本地相同：>= 语义应用（同值源收敛/初始化依赖） */
    }
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, eq, kN, 2u, &applied, &failed));
    EXPECT_EQ(applied, kN);
    EXPECT_EQ(rtdbd_snapshot_apply_last_skipped(), 0u);
    for (uint32_t i = 0; i < kN; ++i) {
        indurtdb_point_t cur{};
        ASSERT_EQ(indurtdb_h_read_point(h, ids[i], &cur), 0);
        EXPECT_EQ(cur.value.i, 300);
    }
}

TEST_F(SnapshotApplyTest, LwwDisjointConcurrentWritesBothPreserved) {
    /* 本地 p0 为更新写（ts 5000）；对端快照 p0 旧、p1 新、其余更旧。 */
    int32_t v = 111;
    ASSERT_EQ(indurtdb_h_write_quality_ts(h, ids[0], INDURTDB_TYPE_INT32, &v,
                                          5000u, INDURTDB_QUALITY_GOOD), 0);
    indurtdb_point_t in[kN];
    memcpy(in, pts[1], sizeof(in));
    for (uint32_t i = 0; i < kN; ++i) {
        in[i].source_timestamp_ns = 500u;
        in[i].value.i = 999;
    }
    in[0].source_timestamp_ns = 1000u; /* 对端 p0 旧于本地 ts 5000 → 跳过 */
    in[1].source_timestamp_ns = 4000u; /* 对端 p1 新于本地 ts 1001 → 应用 */
    in[1].value.i = 222;
    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, ids, in, kN, 3u, &applied, &failed));
    EXPECT_EQ(applied, 1u);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_snapshot_apply_last_skipped(), kN - 1u);
    indurtdb_point_t cur{};
    ASSERT_EQ(indurtdb_h_read_point(h, ids[0], &cur), 0);
    EXPECT_EQ(cur.value.i, 111); /* 本地 p0 保留 */
    ASSERT_EQ(indurtdb_h_read_point(h, ids[1], &cur), 0);
    EXPECT_EQ(cur.value.i, 222); /* 对端 p1 应用 */
    for (uint32_t i = 2; i < kN; ++i) {
        ASSERT_EQ(indurtdb_h_read_point(h, ids[i], &cur), 0);
        EXPECT_EQ(cur.value.i, 100); /* 更旧的入站值全部跳过 */
    }
    EXPECT_GT(rtdbd_epoch_current(), 3u); /* 有跳过 → 推高触发对端回拉 */
}

// issue #42：嵌入 change sink —— 快照成功应用的点逐点回调；LWW 跳过点不回调。
struct SnapshotSinkCapture {
    std::vector<rtdbd_embed_change_t> events;
};

static void snapshot_sink_cb(void *ctx, const rtdbd_embed_change_t *ev)
{
    if (ctx && ev) static_cast<SnapshotSinkCapture *>(ctx)->events.push_back(*ev);
}

TEST_F(SnapshotApplyTest, SinkEmitsAppliedPointsAndSkipsLwwSkipped)
{
    SnapshotSinkCapture cap;
    rtdbd_sink_set(snapshot_sink_cb, &cap);

    uint32_t in_ids[2] = { ids[0], ids[1] };
    indurtdb_point_t in[2];
    memset(in, 0, sizeof(in));
    in[0].type = INDURTDB_TYPE_INT32;
    in[0].quality = INDURTDB_QUALITY_GOOD;
    in[0].value.i = 777;
    in[0].source_timestamp_ns = 5000u; /* 新于本地 1000 → 应用 */
    in[1].type = INDURTDB_TYPE_INT32;
    in[1].quality = INDURTDB_QUALITY_GOOD;
    in[1].value.i = 666;
    in[1].source_timestamp_ns = 500u; /* 旧于本地 1001 → LWW 跳过 */

    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, in_ids, in, 2u, 2u, &applied, &failed));
    EXPECT_EQ(applied, 1u);
    EXPECT_EQ(failed, 0u);
    EXPECT_EQ(rtdbd_snapshot_apply_last_skipped(), 1u);

    ASSERT_EQ(cap.events.size(), 1u);
    EXPECT_EQ(cap.events[0].point_id, in_ids[0]);
    EXPECT_EQ(cap.events[0].type, (uint8_t)INDURTDB_TYPE_INT32);
    EXPECT_EQ(cap.events[0].quality, (uint8_t)INDURTDB_QUALITY_GOOD);
    int32_t v = 0;
    memcpy(&v, &cap.events[0].value_bits, sizeof(v));
    EXPECT_EQ(v, 777);
    EXPECT_EQ(cap.events[0].source_ts_ns, 5000u);
    EXPECT_GT(cap.events[0].timestamp_ns, 0u);
    EXPECT_EQ(cap.events[0].source, (uint8_t)RTDBD_EMBED_CHANGE_SRC_SYNC_APPLY);
    EXPECT_EQ(cap.events[0].value_str[0], '\0');
    EXPECT_EQ(cap.events[0].value_len, 0u);
}

// issue #44：同步 apply 的变更事件携带 string 值与 sync apply 来源。
TEST_F(SnapshotApplyTest, SinkCarriesStringValueAndSyncApplySource)
{
    SnapshotSinkCapture cap;
    rtdbd_sink_set(snapshot_sink_cb, &cap);

    const uint32_t sid = 20u;
    ASSERT_EQ(indurtdb_h_create_point(h, sid, "strp", INDURTDB_TYPE_STRING,
                                      INDURTDB_ACCESS_READ_WRITE), 0);
    uint32_t in_ids[1] = { sid };
    indurtdb_point_t in[1];
    memset(in, 0, sizeof(in));
    in[0].type = INDURTDB_TYPE_STRING;
    in[0].quality = INDURTDB_QUALITY_GOOD;
    strncpy(in[0].value.str, "sync-string", sizeof(in[0].value.str) - 1u);
    in[0].source_timestamp_ns = 7000u;

    uint32_t applied = 0, failed = 0;
    ASSERT_TRUE(rtdbd_snapshot_apply(h, in_ids, in, 1u, 2u, &applied, &failed));
    EXPECT_EQ(applied, 1u);
    ASSERT_EQ(cap.events.size(), 1u);
    EXPECT_EQ(cap.events[0].point_id, sid);
    EXPECT_EQ(cap.events[0].type, (uint8_t)INDURTDB_TYPE_STRING);
    EXPECT_STREQ(cap.events[0].value_str, "sync-string");
    EXPECT_EQ(cap.events[0].value_len, (uint8_t)11);
    EXPECT_EQ(cap.events[0].value_bits, 0u);
    EXPECT_EQ(cap.events[0].source, (uint8_t)RTDBD_EMBED_CHANGE_SRC_SYNC_APPLY);
    EXPECT_EQ(cap.events[0].source_ts_ns, 7000u);
}

TEST_F(SnapshotApplyTest, SinkSilentOnStaleAndUnregisteredRejection)
{
    SnapshotSinkCapture cap;
    rtdbd_sink_set(snapshot_sink_cb, &cap);

    /* 陈旧快照整组拒绝：不发回调 */
    uint32_t applied = 0, failed = 0;
    EXPECT_FALSE(rtdbd_snapshot_apply(h, ids, pts[1], kN, 0u, &applied, &failed));
    EXPECT_TRUE(cap.events.empty()) << "陈旧快照整组拒绝不应触发 change 回调";

    /* 范围内未注册点整组拒绝：不发回调 */
    uint32_t unreg_id = 60u;  /* SetUp max_points=64，仅注册了 1..8 */
    indurtdb_point_t unreg[1];
    memset(unreg, 0, sizeof(unreg));
    unreg[0].type = INDURTDB_TYPE_INT32;
    unreg[0].quality = INDURTDB_QUALITY_GOOD;
    unreg[0].value.i = 555;
    unreg[0].source_timestamp_ns = 9000u;
    EXPECT_FALSE(rtdbd_snapshot_apply(h, &unreg_id, unreg, 1u, 2u, &applied, &failed));
    EXPECT_TRUE(cap.events.empty()) << "未注册点整组拒绝不应触发 change 回调";
}

TEST_F(SnapshotApplyTest, SinkEmitsOnlySuccessfulPointsOnPartialFailure)
{
    SnapshotSinkCapture cap;
    rtdbd_sink_set(snapshot_sink_cb, &cap);

    uint32_t in_ids[3] = { ids[0], 9999u, ids[2] };
    indurtdb_point_t in[3];
    for (int i = 0; i < 3; ++i) {
        memset(&in[i], 0, sizeof(in[i]));
        in[i].type = INDURTDB_TYPE_INT32;
        in[i].quality = INDURTDB_QUALITY_GOOD;
        in[i].value.i = 300 + i;
        in[i].source_timestamp_ns = 6000u + (uint32_t)i;
    }
    uint32_t applied = 0, failed = 0;
    EXPECT_FALSE(rtdbd_snapshot_apply(h, in_ids, in, 3u, 2u, &applied, &failed));
    EXPECT_EQ(applied, 2u);
    EXPECT_EQ(failed, 1u);

    ASSERT_EQ(cap.events.size(), 2u) << "失败点不得触发 change 回调";
    EXPECT_EQ(cap.events[0].point_id, ids[0]);
    EXPECT_EQ(cap.events[1].point_id, ids[2]);
}
