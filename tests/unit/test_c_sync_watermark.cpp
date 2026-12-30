/**
 * @file test_c_sync_watermark.cpp
 * @brief S2 纯逻辑：delta 游标不重不漏、WAIT N-1 ack 阈值、stale epoch。
 */
#include <gtest/gtest.h>

extern "C" {
#include "cluster/rtdbd_sync_logic.h"
#include "cluster/rtdbd_epoch.h"
}

#include <indurtdb/indurtdb.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>
#include <unistd.h>

namespace {

class DeltaScanTest : public ::testing::Test {
protected:
    indurtdb_t *h = nullptr;
    char inst[80] = {0};
    void SetUp() override {
        static int seq = 0;
        indurtdb_cfg_t cfg{}; cfg.max_points = 32; cfg.max_subscribers = 0;
        std::snprintf(inst, sizeof(inst), "sync_delta_%d_%d", (int)getpid(), ++seq);
        ASSERT_EQ(indurtdb_h_open(&h, inst, &cfg), 0);
        for (uint32_t id : {1u, 2u, 5u, 8u}) {
            char name[16];
            std::snprintf(name, sizeof(name), "p%u", id);
            ASSERT_EQ(indurtdb_h_create_point(h, id, name, INDURTDB_TYPE_INT32,
                                              INDURTDB_ACCESS_READ_WRITE), 0);
        }
    }
    void TearDown() override { if (h) indurtdb_h_close(h); }
};

} // namespace

TEST_F(DeltaScanTest, CursorNoDupNoMiss)
{
    rtdbd_sync_delta_rec_t a[4]{}, b[4]{};
    uint64_t ap1 = 0, ap2 = 0;
    bool more1 = false, more2 = false;
    uint32_t n1 = rtdbd_sync_delta_scan(h, 32, 0, 2, 7, "node-a", 99, a, 4, &ap1, &more1);
    ASSERT_EQ(n1, 2u);
    EXPECT_TRUE(more1);
    uint32_t n2 = rtdbd_sync_delta_scan(h, 32, ap1, 2, 7, "node-a", 99, b, 4, &ap2, &more2);
    ASSERT_EQ(n2, 2u);
    EXPECT_FALSE(more2);
    // 不重不漏：两轮 point_id 集合 {1,2} + {5,8}
    std::vector<uint32_t> ids;
    for (uint32_t i = 0; i < n1; ++i) ids.push_back(a[i].point_id);
    for (uint32_t i = 0; i < n2; ++i) ids.push_back(b[i].point_id);
    std::sort(ids.begin(), ids.end());
    EXPECT_EQ(ids, (std::vector<uint32_t>{1, 2, 5, 8}));
    for (uint32_t i = 0; i < n1 + n2; ++i) {
        // 每条带 epoch/node_id/boot_id（13 号:246 sync_rec 字段）
        const rtdbd_sync_delta_rec_t &r = (i < n1) ? a[i] : b[i - n1];
        EXPECT_EQ(r.epoch, 7u);
        EXPECT_STREQ(r.node_id, "node-a");
        EXPECT_EQ(r.boot_id, 99u);
    }
    EXPECT_GT(ap2, ap1);
}

TEST(SyncWatermark, WaitAckThreshold)
{
    uint64_t peers[4] = {10, 11, 5, 20};
    uint32_t acks = 0;
    bool ok = false;
    rtdbd_sync_wait_eval(peers, 4, 10, 3, &acks, &ok);
    EXPECT_EQ(acks, 3u); // 10/11/20 >= 10
    EXPECT_TRUE(ok);     // 3 >= 3
    rtdbd_sync_wait_eval(peers, 4, 10, 4, &acks, &ok);
    EXPECT_EQ(acks, 3u);
    EXPECT_FALSE(ok);    // required_acks>1 且不足——超时返回实际 acks（D5 不回滚）
}

TEST(SyncWatermark, StaleEpochRejected)
{
    rtdbd_epoch_reset_for_test();
    uint64_t e1 = rtdbd_epoch_next();
    uint64_t e2 = rtdbd_epoch_next();
    EXPECT_TRUE(rtdbd_epoch_is_stale(e1));
    EXPECT_FALSE(rtdbd_epoch_is_stale(e2));
}

/* epoch 分离：pull 触发判据（纯函数，可证伪；变异门1 后用例② 必须 FAIL）。 */
TEST(SyncWatermark, PullDecide)
{
    /* ① known_max==current → 不拉 */
    EXPECT_FALSE(rtdbd_pull_decide(5u, 5u, 5u, false));
    /* ② winner > known_max > current（观察点遗漏场景）且非本机 → 拉；
     *    变异把门1 改成 (winner<=known_max) 后本用例必须 FAIL */
    EXPECT_TRUE(rtdbd_pull_decide(5u, 3u, 8u, false));
    /* ③ winner==current → 不拉（胜者不比已应用新） */
    EXPECT_FALSE(rtdbd_pull_decide(8u, 5u, 5u, false));
    /* ④ 胜者是本机 → 不拉 */
    EXPECT_FALSE(rtdbd_pull_decide(8u, 5u, 8u, true));
    /* ⑤ known_max 领先但 winner 不新 → 不拉 */
    EXPECT_FALSE(rtdbd_pull_decide(8u, 5u, 4u, false));
}

TEST(SyncWatermark, PageCount)
{
    EXPECT_EQ(rtdbd_sync_page_count(0, 63), 0u);
    EXPECT_EQ(rtdbd_sync_page_count(1, 63), 1u);
    EXPECT_EQ(rtdbd_sync_page_count(64, 63), 2u);
    EXPECT_EQ(rtdbd_sync_page_count(126, 63), 2u);
    EXPECT_EQ(rtdbd_sync_page_count(127, 63), 3u);
}

/* F3b 恢复窗口：peer_state 未 valid 时须先补发 hello，不能先判据早退。 */
TEST(SyncWatermark, HelloNeededBeforePullDecision)
{
    EXPECT_TRUE(rtdbd_sync_hello_needed(true, false));   /* hello 已通、状态未建立 → 补发 */
    EXPECT_FALSE(rtdbd_sync_hello_needed(false, false)); /* 通用 hello 未通 → 不补发 */
    EXPECT_FALSE(rtdbd_sync_hello_needed(true, true));   /* 状态已 valid → 不补发 */
    EXPECT_FALSE(rtdbd_sync_hello_needed(false, true));  /* 异常组合 → 不补发 */
}

/* 失败 peer 重试判据：首次立即、未到期不重试、到期重试。 */
TEST(SyncWatermark, ConnectorRetryDue)
{
    EXPECT_TRUE(rtdbd_connector_retry_due(1000u, 0u, 2000u));
    EXPECT_FALSE(rtdbd_connector_retry_due(1500u, 1000u, 2000u));
    EXPECT_TRUE(rtdbd_connector_retry_due(3000u, 1000u, 2000u));
}

/* P11 epoch sidecar：格式/解析与恢复判据（坏样本可证伪）。 */
TEST(SyncWatermark, EpochSidecarFormatParse)
{
    char buf[256] = {0};
    uint32_t n = rtdbd_epoch_file_format(buf, sizeof(buf), "s5", 7u, "node-123", 1234567890u);
    EXPECT_GT(n, 0u);
    char inst[32] = {0}, node[64] = {0};
    uint64_t epoch = 0u, created = 0u;
    uint32_t fmt = 0u;
    ASSERT_TRUE(rtdbd_epoch_file_parse(buf, inst, sizeof(inst), &epoch, &fmt,
                                       node, sizeof(node), &created));
    EXPECT_STREQ(inst, "s5");
    EXPECT_EQ(epoch, 7u);
    EXPECT_EQ(fmt, RTDBD_EPOCH_FILE_FMT_COMPOSITE); /* 新格式显式标记 */
    EXPECT_STREQ(node, "node-123");
    EXPECT_EQ(created, 1234567890u);

    /* 旧格式（无 fmt 字段）→ fmt=1（纯序号），供恢复时 rebase。 */
    ASSERT_TRUE(rtdbd_epoch_file_parse(
        "instance=s5 epoch=7 node=node-123 created_ns=123",
        inst, sizeof(inst), &epoch, &fmt, node, sizeof(node), &created));
    EXPECT_EQ(fmt, RTDBD_EPOCH_FILE_FMT_LEGACY);
    EXPECT_EQ(epoch, 7u);

    EXPECT_FALSE(rtdbd_epoch_file_parse("garbage", inst, sizeof(inst), &epoch, &fmt,
                                        node, sizeof(node), &created));
}

TEST(SyncWatermark, EpochRestoreAllowed)
{
    EXPECT_TRUE(rtdbd_epoch_restore_allowed(true, 7u, 0u));
    EXPECT_FALSE(rtdbd_epoch_restore_allowed(false, 7u, 0u));
    EXPECT_FALSE(rtdbd_epoch_restore_allowed(true, 7u, 7u));
}
