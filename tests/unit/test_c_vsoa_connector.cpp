// S2b：跨机 connector / bind / 入站 POD 预算 / epoch 取 max / 非 loopback 判据。
#include <gtest/gtest.h>

extern "C" {
#include "vsoa/vsoa_sync_protocol.h"
#include "vsoa/vsoa_connector.h"
#include "session/rtdbd_authz.h"
}

#include <cstring>

TEST(S2b, SnapshotApplyPodBudget)
{
    // 四段分离：param = header + point_ids[]，data = points[]。
    EXPECT_EQ(sizeof(rtdbd_sync_snapshot_apply_hdr_t), 56u);
    EXPECT_LE(sizeof(rtdbd_sync_snapshot_apply_hdr_t) +
              RTDBD_SYNC_APPLY_MAX_POINTS * sizeof(uint32_t), 512u);   // param ≤ 512
    EXPECT_LE(RTDBD_SYNC_APPLY_MAX_POINTS * sizeof(indurtdb_point_t),
              RTDBD_SYNC_RESP_MAX);                                    // data ≤ 8192
    EXPECT_EQ(RTDBD_SYNC_APPLY_MAX_POINTS, 63u);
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
    h.epoch = 7u; h.total_pages = 9u; h.page_index = 8u; h.n_points = 1u;
    std::strncpy(h.node_id, "node-b", sizeof(h.node_id) - 1u);
    // 超出有界重组上限（8 页）必须拒绝。
    EXPECT_FALSE(rtdbd_connector_apply_page_valid(&h, sizeof(h)));
    h.total_pages = 2u; h.page_index = 1u;
    EXPECT_TRUE(rtdbd_connector_apply_page_valid(&h, sizeof(h)));
    h.n_points = RTDBD_SYNC_APPLY_MAX_POINTS + 1u;
    EXPECT_FALSE(rtdbd_connector_apply_page_valid(&h, sizeof(h)));
}
