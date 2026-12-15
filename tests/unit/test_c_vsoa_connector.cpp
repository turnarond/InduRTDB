// S2b：跨机 connector / bind / 入站 POD 预算 / epoch 取 max / 非 loopback 判据。
#include <gtest/gtest.h>

extern "C" {
#include "vsoa/vsoa_sync_protocol.h"
#include "vsoa/vsoa_connector.h"
#include "cluster/rtdbd_sync_logic.h"
#include "session/rtdbd_authz.h"
#include "stats.h"
}

#include <cstring>

TEST(S2b, SnapshotApplyPodBudget)
{
    // 四段分离：param = header + point_ids[]，data = points[]。
    EXPECT_EQ(sizeof(rtdbd_sync_snapshot_apply_hdr_t), 56u);
    EXPECT_LE(sizeof(rtdbd_sync_snapshot_apply_hdr_t) +
              RTDBD_SYNC_APPLY_MAX_POINTS * sizeof(uint32_t), 4096u);  // param ≤ 2048
    EXPECT_LE(RTDBD_SYNC_APPLY_MAX_POINTS * sizeof(indurtdb_point_t),
              65536u);                                                 // data ≤ 64KB
    EXPECT_EQ(RTDBD_SYNC_APPLY_MAX_POINTS, 512u);
}

TEST(S2b, BindRejectsWildcardAndAcceptsConcrete)
{
    EXPECT_FALSE(rtdbd_connector_bind_addr_valid("0.0.0.0"));
    EXPECT_FALSE(rtdbd_connector_bind_addr_valid("::"));
    EXPECT_FALSE(rtdbd_connector_bind_addr_valid("not-an-ip"));
    EXPECT_TRUE(rtdbd_connector_bind_addr_valid("192.168.30.210"));
    EXPECT_TRUE(rtdbd_connector_bind_addr_valid("127.0.0.1")); // loopback 仍允许（host mock server 侧）
}

TEST(S2b, NonLoopbackPLCAdminDenied)
{
    // 192.168.30.210 主机序 = 192<<24 | 30<<16 | 210，非 127/8。
    uint32_t addr = (192u << 24) | (30u << 16) | (210u);
    EXPECT_EQ(rtdbd_authz_source_allowed(RTDBD_ROLE_PLC, true, addr), RTDBD_ST_DENIED);
    EXPECT_EQ(rtdbd_authz_source_allowed(RTDBD_ROLE_SYNC_ADMIN, true, addr), RTDBD_ST_DENIED);
    uint32_t lo = (127u << 24) | (2u);
    EXPECT_EQ(rtdbd_authz_source_allowed(RTDBD_ROLE_PLC, true, lo), RTDBD_ST_OK);
}

TEST(S2b, ConnectorPeerParsing)
{
    rtdbd_connector_peer_t peers[4] = {};
    const char *cfg = "192.168.20.210 node-b\n192.168.30.210 self-a\n";
    uint32_t n = rtdbd_connector_parse_peers(cfg, std::strlen(cfg), peers, 4u, "192.168.30.210");
    ASSERT_EQ(n, 1u); // 排除自地址
    EXPECT_EQ(std::strcmp(peers[0].addr, "192.168.20.210"), 0);
    EXPECT_EQ(std::strcmp(peers[0].node_id, "node-b"), 0);
}

TEST(S2b, ApplyReassemblyBounded)
{
    rtdbd_sync_snapshot_apply_hdr_t h{};
    h.epoch = 7u; h.total_pages = RTDBD_SYNC_APPLY_MAX_PAGES + 1u;
    h.page_index = RTDBD_SYNC_APPLY_MAX_PAGES; h.n_points = 1u;
    std::strncpy(h.node_id, "node-b", sizeof(h.node_id) - 1u);
    // 超出有界重组上限（T4a 扩容后 2048 页）必须拒绝。
    EXPECT_FALSE(rtdbd_connector_apply_page_valid(&h, sizeof(h)));
    h.total_pages = 2u; h.page_index = 1u;
    EXPECT_TRUE(rtdbd_connector_apply_page_valid(&h, sizeof(h)));
    h.n_points = RTDBD_SYNC_APPLY_MAX_POINTS + 1u;
    EXPECT_FALSE(rtdbd_connector_apply_page_valid(&h, sizeof(h)));
}

TEST(S2b, ApplyAbsorbMultiPageCollectsThenReleases)
{
    uint32_t ids[2] = {1u, 2u};
    indurtdb_point_t pts[2] = {};
    uint32_t out_ids[4] = {}, out_n = 99u;
    indurtdb_point_t out_pts[4] = {};
    // 第 1 页（2 页中的第 0 页）：正常吸收但未收齐 → true + out_n==0。
    EXPECT_TRUE(rtdbd_connector_apply_absorb(42u, "node-b", 2u, 0u, ids, pts, 2u,
                                              out_ids, out_pts, &out_n));
    EXPECT_EQ(out_n, 0u);
    // 重复页：false（错误）。
    EXPECT_FALSE(rtdbd_connector_apply_absorb(42u, "node-b", 2u, 0u, ids, pts, 2u,
                                               out_ids, out_pts, &out_n));
    // 第 2 页：收齐 → true + out_n==4，随后相同 (epoch,node) 重新开组。
    EXPECT_TRUE(rtdbd_connector_apply_absorb(42u, "node-b", 2u, 1u, ids, pts, 2u,
                                              out_ids, out_pts, &out_n));
    EXPECT_EQ(out_n, 4u);
}

TEST(S2b, ApplyAbsorbRejectsOverBound)
{
    uint32_t ids[1] = {1u};
    indurtdb_point_t pts[1] = {};
    uint32_t out_ids[1] = {}, out_n = 0u;
    indurtdb_point_t out_pts[1] = {};
    EXPECT_FALSE(rtdbd_connector_apply_absorb(1u, "n", RTDBD_SYNC_APPLY_MAX_PAGES + 1u,
                                               0u, ids, pts, 1u,
                                               out_ids, out_pts, &out_n)); // >2048 页
}

/* URL 前缀修复（F3b 收敛阻塞）：出站 URL 必须带 /indurtdb/v1 版本段。 */
TEST(S2b, ConnectorOutboundUrlsHaveVersionPrefix)
{
    const char *h = rtdbd_connector_sync_hello_url();
    const char *p = rtdbd_connector_pull_full_url();
    ASSERT_NE(h, nullptr);
    ASSERT_NE(p, nullptr);
    EXPECT_STREQ(h, "/indurtdb/v1/sync/hello");
    EXPECT_STREQ(p, "/indurtdb/v1/sync/snapshot/full");
    EXPECT_EQ(std::strncmp(h, "/indurtdb/v1/", 13), 0); // 删前缀即 FAIL
    EXPECT_EQ(std::strncmp(p, "/indurtdb/v1/", 13), 0);
}

/* T4b/P6：defer 诊断计数必须可测；坏样本（事件未发生却置1）FAIL。 */
TEST(S2b, DeferStatsCounters)
{
    rtdbd_defer_stats_reset_for_test();
    rtdbd_defer_stats_t s = rtdbd_defer_stats_snapshot();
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

/* P3：全量链容量覆盖 219,980 点（512 点/页 × 512 页 = 262,144）。 */
TEST(S2b, FullSnapshotCapacitySupports100k)
{
    EXPECT_EQ(RTDBD_SYNC_APPLY_MAX_PAGES, 512u);
    EXPECT_EQ(RTDBD_SYNC_APPLY_MAX_PAGES * RTDBD_SYNC_APPLY_MAX_POINTS, 262144u);
    uint32_t pages100k = rtdbd_sync_page_count(100000u, RTDBD_SYNC_APPLY_MAX_POINTS);
    EXPECT_EQ(pages100k, 196u);
    uint32_t pages219 = rtdbd_sync_page_count(219980u, RTDBD_SYNC_APPLY_MAX_POINTS);
    EXPECT_EQ(pages219, 430u);
    EXPECT_LE(pages219, RTDBD_SYNC_APPLY_MAX_PAGES);
    EXPECT_EQ(rtdbd_sync_page_count(262144u, RTDBD_SYNC_APPLY_MAX_POINTS), 512u);
}

/* T4a/P3：T3 统计结构必须可测，坏样本（0 帧却报通过）FAIL。 */
TEST(S2b, SnapshotStatsCounters)
{
    rtdbd_snapshot_stats_reset_for_test();
    rtdbd_stats_note_snapshot_frame(63u, 8064u);
    rtdbd_stats_note_snapshot_wall_ms(123u);
    auto s = rtdbd_snapshot_stats_snapshot();
    EXPECT_EQ(s.frames, 1u);
    EXPECT_EQ(s.bytes, 8064u);
    EXPECT_EQ(s.wall_ms, 123u);
    EXPECT_EQ(s.point_count, 63u);
    rtdbd_snapshot_stats_reset_for_test();
}
