// T0.5/P3：入站全量快照 apply 大表重组（430 页 / 219,980 点，乱序 + 负例）。
// 目标：把 apply 侧页数/总点数上限从 200/102,400 扩到 512/262,144 后，
// 219,980 点全量快照能被完整重组（含末页 332 点），重复页/越界页仍被拒绝。
#include <gtest/gtest.h>
extern "C" {
#include "vsoa/vsoa_connector.h"
#include "vsoa/vsoa_sync_protocol.h"
#include "indurtdb/indurtdb.h"
}
#include <algorithm>
#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kTotal = 219980u;
constexpr uint32_t kCap = 512u;
constexpr uint32_t kPages = 430u; /* ceil(219980/512) */

TEST(SnapshotApplyLarge, Absorb430PagesOutOfOrder)
{
    std::vector<uint32_t> all_ids(kTotal);
    std::vector<indurtdb_point_t> all_pts(kTotal);
    for (uint32_t i = 0; i < kTotal; ++i) {
        all_ids[i] = i;
        std::memset(&all_pts[i], 0, sizeof(all_pts[i]));
        all_pts[i].type = INDURTDB_TYPE_INT32;
        all_pts[i].quality = INDURTDB_QUALITY_GOOD;
        all_pts[i].value.i = static_cast<int32_t>(i);
    }
    std::vector<uint32_t> out_ids(kTotal);
    std::vector<indurtdb_point_t> out_pts(kTotal);
    uint32_t out_count = 0u;
    const uint64_t epoch = 0xABCDEF01ull;
    const char *node = "large-apply";

    auto feed = [&](uint32_t page) {
        const uint32_t start = page * kCap;
        const uint32_t n = std::min(kCap, kTotal - start);
        return rtdbd_connector_apply_absorb(epoch, node, kPages, page,
                                            &all_ids[start], &all_pts[start], n,
                                            out_ids.data(), out_pts.data(),
                                            &out_count);
    };

    /* 乱序：末页先到，再 0..428；收齐前 out_count 必须保持 0。 */
    ASSERT_TRUE(feed(kPages - 1));
    EXPECT_EQ(out_count, 0u);
    for (uint32_t p = 0; p + 1 < kPages; ++p) {
        ASSERT_TRUE(feed(p));
        if (p + 2 < kPages) EXPECT_EQ(out_count, 0u);
    }
    EXPECT_EQ(out_count, kTotal);
    EXPECT_EQ(out_ids[0], 219648u);          /* 先到的末页首 id */
    EXPECT_EQ(out_ids[331], 219979u);        /* 末页最后 id（332 点） */
    EXPECT_EQ(out_ids[332], 0u);             /* 随后页 0 的首 id */

    std::vector<bool> seen(kTotal, false);
    for (uint32_t i = 0; i < out_count; ++i) {
        ASSERT_LT(out_ids[i], kTotal);
        ASSERT_FALSE(seen[out_ids[i]]) << "duplicate id " << out_ids[i];
        seen[out_ids[i]] = true;
    }
    for (uint32_t i = 0; i < kTotal; ++i) ASSERT_TRUE(seen[i]) << "missing id " << i;
    EXPECT_EQ(out_pts[0].value.i, 219648);
    EXPECT_EQ(out_pts[331].value.i, 219979);

    /* 负例：同一页重复 → false；页号越界 → false（继续使用同一 epoch/total）。 */
    EXPECT_TRUE(rtdbd_connector_apply_absorb(epoch + 1u, node, 2u, 0u,
                                             &all_ids[0], &all_pts[0], kCap,
                                             out_ids.data(), out_pts.data(), &out_count));
    EXPECT_EQ(out_count, 0u);
    EXPECT_FALSE(rtdbd_connector_apply_absorb(epoch + 1u, node, 2u, 0u,
                                              &all_ids[0], &all_pts[0], kCap,
                                              out_ids.data(), out_pts.data(), &out_count));
    EXPECT_FALSE(rtdbd_connector_apply_absorb(epoch + 2u, node, 2u, 2u,
                                              &all_ids[0], &all_pts[0], kCap,
                                              out_ids.data(), out_pts.data(), &out_count));
}

} // namespace
