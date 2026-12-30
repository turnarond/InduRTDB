// P10/P11：候选合并（主动/被动双源）、双源反恒真、拉全量文件证据格式。
#include <gtest/gtest.h>

extern "C" {
#include "vsoa/vsoa_connector.h"
#include "cluster/rtdbd_select_source.h"
#include "cluster/rtdbd_digest.h"
}

#include <cstdio>
#include <cstring>
#include <string>

TEST(P10P11, CandidatesMergeDedupAndBothSources)
{
    rtdbd_peer_digest_t passive[2] = {}, active[2] = {};
    passive[0].epoch = 5u; std::strcpy(passive[0].node_id, "node-a");
    passive[0].n_points = 3u; passive[0].valid = true;
    active[0].epoch = 7u; std::strcpy(active[0].node_id, "node-b");
    active[0].n_points = 4u; active[0].valid = true;
    active[1].epoch = 7u; std::strcpy(active[1].node_id, "node-b"); // 重复
    active[1].n_points = 4u; active[1].valid = true;
    rtdbd_source_candidate_t out[8] = {};
    uint32_t n = rtdbd_sync_candidates_merge(passive, 2u, active, 2u,
                                              out, 8u, "node-self");
    EXPECT_EQ(n, 2u); // node-a/node-b 去重，本机不注入
    bool have_a = false, have_b = false;
    for (uint32_t i = 0; i < n; ++i) {
        if (std::strcmp(out[i].node_id, "node-a") == 0) { have_a = true; EXPECT_EQ(out[i].epoch, 5u); }
        if (std::strcmp(out[i].node_id, "node-b") == 0) { have_b = true; EXPECT_EQ(out[i].epoch, 7u); }
    }
    EXPECT_TRUE(have_a); EXPECT_TRUE(have_b);
}

TEST(P10P11, SelectSourcePicksMaxEpochNode)
{
    rtdbd_source_candidate_t c[2] = {};
    c[0].epoch = 5u; std::strcpy(c[0].node_id, "a"); c[0].valid = true;
    c[1].epoch = 7u; std::strcpy(c[1].node_id, "b"); c[1].valid = true;
    rtdbd_source_result_t r;
    ASSERT_TRUE(rtdbd_select_source(c, 2u, &r, "fnv1a64-v1:local:3"));
    EXPECT_EQ(r.winner_epoch, 7u);
    EXPECT_EQ(std::strcmp(r.winner_node_id, "b"), 0);
    EXPECT_EQ(r.struct_mismatch_dropped, 0u);
}

TEST(P10P11, DualSourceNotTautology)
{
    // 同点集两取数路径相等；不同点集必须不等（直打取证算法，不引用选源器测试）。
    indurtdb_point_t p[3] = {};
    for (uint32_t i = 0; i < 3u; ++i) {
        p[i].type = INDURTDB_TYPE_INT32; p[i].value.i = (int32_t)(100 + i);
        p[i].quality = INDURTDB_QUALITY_GOOD; p[i].source_timestamp_ns = 1000u + i;
    }
    rtdbd_digest_t a, b, c;
    ASSERT_TRUE(rtdbd_digest_compute(p, 3u, &a));
    ASSERT_TRUE(rtdbd_digest_compute(p, 3u, &b));
    EXPECT_STREQ(a.hex, b.hex); // 同对象同算法 → 相等（合法）
    p[1].value.i = 999;
    ASSERT_TRUE(rtdbd_digest_compute(p, 3u, &c));
    EXPECT_STRNE(a.hex, c.hex); // 不同对象 → 必须不等（反恒真）
    EXPECT_EQ(a.n_points, 3u);  // 空表弱证据不得入 P10
}

TEST(P10P11, PullEvidenceJsonFormat)
{
    char buf[512];
    ASSERT_TRUE(rtdbd_pull_evidence_json("node-b", 7u, 42u, buf, sizeof(buf)));
    std::string s(buf);
    EXPECT_NE(s.find("\"source_node_id\":\"node-b\""), std::string::npos);
    EXPECT_NE(s.find("\"epoch\":7"), std::string::npos);
    EXPECT_NE(s.find("\"applied_n\":42"), std::string::npos);
}
