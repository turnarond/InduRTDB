/**
 * @file test_c_api_v2.cpp
 * @brief v3.4 T4 红阶段用例: API v2 句柄化 (去单例, 多实例并发)
 * @version 3.4.0
 * @date 2026-10-03
 * @copyright MIT License
 *
 * 设计依据: docs/03-设计文档/07-v3.4-布局v2与APIv2方案设计.md §3.4
 *   indurtdb_t* 不透明句柄; indurtdb_h_open / indurtdb_h_close;
 *   v1 的 47 个全局函数保留为薄封装 (默认句柄), 标注 deprecated, 不破既有调用方.
 *
 * 用例 (红阶段应全部失败: indurtdb_t / indurtdb_cfg_t / indurtdb_h_* 尚未实现):
 *   ApiV2.MultipleInstancesInOneProcess  同进程持两实例, 各自读写互不影响
 *   ApiV2.FindByNameIsPerInstance        两实例索引互相独立
 *   ApiV2.OpenRejectsBadArgs             空 out / 空名 / max_points=0 -> ERR_ARG
 *   ApiV2.CloseFreesSlot                 关闭后可再次 open (槽位回收)
 *   ApiV2.SingletonRegression            旧 v1 indurtdb_initialize 仍可用
 *   ApiV2.DeleteReleasesIndexSlot        (T2 回归) 反复 create/delete 不得耗尽索引表
 *   ApiV2.RenameReleasesOldSlot          (T2 回归) 反复 rename 不得耗尽索引表
 *   ApiV39.DefaultPartitionMatchesLegacy (T4 红) 未 set_partition 时默认分区 0, 与 v3.8 等价
 *   ApiV39.FindByNameInExplicitPartition (T4 红) 显式分区形参按 (partition, name) 解析
 *   ApiV39.HandleSetPartitionAffectsDefaults (T4 红) set_partition 改变句柄默认分区
 *   ApiV39.ExplicitOverridesHandleDefault    (T4 红) 显式形参优先于句柄默认
 *   ApiV39.CreateRenameDeleteScoped          (T4 红) CRUD 限定分区; 分区创建后固定
 */

#include <gtest/gtest.h>

#include <cstring>
#include <fcntl.h>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

extern "C" {
#include <indurtdb/indurtdb.h>
#include "internal/irt_types.h"
}

namespace {

std::string uniq(const char* tag) {
    static int seq = 0;
    char buf[64];
    snprintf(buf, sizeof(buf), "apiv2_%s_%d_%d", tag, (int)getpid(), ++seq);
    return std::string(buf);
}

class ApiV2Test : public ::testing::Test {
protected:
    void TearDown() override { /* 清理可能残留的段 */ }
};

/* 1. 同进程两个实例, 各自读写互不影响 */
TEST_F(ApiV2Test, MultipleInstancesInOneProcess) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64;
    cfg.max_subscribers = 4;

    indurtdb_t* a = nullptr;
    indurtdb_t* b = nullptr;
    ASSERT_EQ(indurtdb_h_open(&a, uniq("A").c_str(), &cfg), 0);
    ASSERT_EQ(indurtdb_h_open(&b, uniq("B").c_str(), &cfg), 0);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    EXPECT_NE(a, b);

    /* A 写 id=1 = 100, B 写 id=1 = 200 */
    ASSERT_EQ(indurtdb_h_write_int32(a, 1, 100), 0);
    ASSERT_EQ(indurtdb_h_write_int32(b, 1, 200), 0);

    int32_t va = -1, vb = -1;
    ASSERT_EQ(indurtdb_h_read_int32(a, 1, &va), 0);
    ASSERT_EQ(indurtdb_h_read_int32(b, 1, &vb), 0);
    EXPECT_EQ(va, 100);
    EXPECT_EQ(vb, 200);

    /* A 再次读, 仍为自己的值 (B 的写入不污染 A) */
    ASSERT_EQ(indurtdb_h_read_int32(a, 1, &va), 0);
    EXPECT_EQ(va, 100);

    indurtdb_h_close(a);
    indurtdb_h_close(b);
}

/* 2. 索引按实例隔离: 同名 "sensor.x" 在两实例注册到不同 id, 各自只查到自己 */
TEST_F(ApiV2Test, FindByNameIsPerInstance) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64; cfg.max_subscribers = 4;

    indurtdb_t* a = nullptr, * b = nullptr;
    ASSERT_EQ(indurtdb_h_open(&a, uniq("A").c_str(), &cfg), 0);
    ASSERT_EQ(indurtdb_h_open(&b, uniq("B").c_str(), &cfg), 0);

    /* 给 A / B 各写配置文件: 同名 "sensor.x", 但 A 映射到 id=1, B 映射到 id=2 */
    const std::string ca = "/tmp/apiv2_A_" + uniq("cfg") + ".yaml";
    const std::string cb = "/tmp/apiv2_B_" + uniq("cfg") + ".yaml";
    {
        FILE* fa = fopen(ca.c_str(), "w"); ASSERT_NE(fa, nullptr);
        fprintf(fa, "points:\n  - id: 1\n    name: sensor.x\n    type: int32\n");
        fclose(fa);
        FILE* fb = fopen(cb.c_str(), "w"); ASSERT_NE(fb, nullptr);
        fprintf(fb, "points:\n  - id: 2\n    name: sensor.x\n    type: int32\n");
        fclose(fb);
    }
    ASSERT_EQ(indurtdb_h_load_config(a, ca.c_str()), 0);
    ASSERT_EQ(indurtdb_h_load_config(b, cb.c_str()), 0);

    uint32_t id = 0;
    ASSERT_EQ(indurtdb_h_find_by_name(a, "sensor.x", &id), 0);
    EXPECT_EQ(id, 1u) << "A 实例应解析到自己的 id=1";
    ASSERT_EQ(indurtdb_h_find_by_name(b, "sensor.x", &id), 0);
    EXPECT_EQ(id, 2u) << "B 实例应解析到自己的 id=2 (索引按实例隔离)";

    /* B 不认识 A 的私有名 */
    EXPECT_EQ(indurtdb_h_find_by_name(b, "only.in.a", &id), INDURTDB_ERR_NOT_FOUND);

    indurtdb_h_close(a);
    indurtdb_h_close(b);
    ::unlink(ca.c_str());
    ::unlink(cb.c_str());
}

/* 3. open 参数校验 */
TEST_F(ApiV2Test, OpenRejectsBadArgs) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 16; cfg.max_subscribers = 0;
    indurtdb_t* h = nullptr;

    EXPECT_EQ(indurtdb_h_open(nullptr, "x", &cfg), INDURTDB_ERR_ARG);
    EXPECT_EQ(indurtdb_h_open(&h, "", &cfg), INDURTDB_ERR_ARG);
    EXPECT_EQ(indurtdb_h_open(&h, "x", nullptr), INDURTDB_ERR_ARG);

    indurtdb_cfg_t zero{};
    zero.max_points = 0;
    EXPECT_EQ(indurtdb_h_open(&h, "x", &zero), INDURTDB_ERR_ARG);
}

/* 4. 关闭后槽位可回收: 再次 open 成功 */
TEST_F(ApiV2Test, CloseFreesSlot) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 16; cfg.max_subscribers = 0;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("H").c_str(), &cfg), 0);
    indurtdb_h_close(h);
    indurtdb_h_close(h);   /* 双重关闭安全 (幂等) */

    indurtdb_t* h2 = nullptr;
    EXPECT_EQ(indurtdb_h_open(&h2, uniq("H2").c_str(), &cfg), 0);
    indurtdb_h_close(h2);
}

/* 5. 旧 v1 单例 API 仍可用 (回归) */
TEST_F(ApiV2Test, SingletonRegression) {
    const std::string inst = uniq("legacy");
    ASSERT_EQ(indurtdb_initialize(inst.c_str(), 32, 4), 0);
    ASSERT_EQ(indurtdb_write_int32(3, 42), 0);
    int32_t v = 0;
    ASSERT_EQ(indurtdb_read_int32(3, &v), 0);
    EXPECT_EQ(v, 42);
    indurtdb_shutdown();
}

/* 6. (T2 回归) delete 必须释放索引槽 —— 反复注册/注销不得耗尽索引表
 *
 * 历史缺陷（T2 实施中发现并修复）: indurtdb_h_delete_point 先清 p->name
 * 再调 irt_index_remove_locked, 而 remove 用「槽指向点位的 name」判等 →
 * 注销静默失败, 槽永不置墓碑、index_count 虚高, 最终 insert 提前返回 FULL。
 * 该缺陷此前无任何用例覆盖（本文件原仅覆盖 open/close/find_by_name）。
 */
TEST_F(ApiV2Test, DeleteReleasesIndexSlot) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 8;                 /* 桶数 = roundup_pow2(8*2) = 16 */
    cfg.max_subscribers = 0;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("del").c_str(), &cfg), 0);

    uint32_t id = 0;
    /* 每轮换名字(并轮转 id)。**不能**复用同一个 id+名: create 会先在点位区
     * 回写同名(h_point_register), 使陈旧槽恰好在探测时重新匹配 → 泄漏被掩盖。
     * 换名后陈旧槽成为纯粹垃圾, 每轮净泄漏 1 槽; 24 轮 > 16 桶 → 必然 FULL。 */
    for (int i = 0; i < 24; ++i) {
        const uint32_t pid = (uint32_t)(i % 8);
        char nm[32];
        snprintf(nm, sizeof(nm), "cycle.%d", i);

        ASSERT_EQ(indurtdb_h_create_point(h, pid, nm, INDURTDB_TYPE_INT32,
                                          INDURTDB_ACCESS_READ_WRITE), 0)
            << "第 " << i << " 轮 create 失败: 索引槽未随 delete 释放";
        ASSERT_EQ(indurtdb_h_find_by_name(h, nm, &id), 0);
        EXPECT_EQ(id, pid);

        ASSERT_EQ(indurtdb_h_delete_point(h, pid), 0);
        EXPECT_EQ(indurtdb_h_find_by_name(h, nm, &id), INDURTDB_ERR_NOT_FOUND)
            << "注销后不得再按名查到";
        EXPECT_EQ(indurtdb_h_delete_point(h, pid), INDURTDB_ERR_NOT_FOUND)
            << "重复注销须报未找到";
    }

    /* 索引表应基本空: 仍可注册满一圈（负载 8/16 = 0.5），证明无累积泄漏 */
    for (uint32_t pid = 0; pid < 8; ++pid) {
        char nm[32];
        snprintf(nm, sizeof(nm), "fresh.%u", pid);
        ASSERT_EQ(indurtdb_h_create_point(h, pid, nm, INDURTDB_TYPE_INT32,
                                          INDURTDB_ACCESS_READ_WRITE), 0)
            << "泄漏导致索引表无法容纳新点位: pid=" << pid;
    }

    indurtdb_h_close(h);
}

/* 7. (T2 回归) rename 必须同时注销旧名索引槽 —— 反复改名不得耗尽索引表 */
TEST_F(ApiV2Test, RenameReleasesOldSlot) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 8;                 /* 桶数 = roundup_pow2(8*2) = 16 */
    cfg.max_subscribers = 0;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("ren").c_str(), &cfg), 0);

    ASSERT_EQ(indurtdb_h_create_point(h, 2, "name.0", INDURTDB_TYPE_INT32,
                                      INDURTDB_ACCESS_READ_WRITE), 0);

    uint32_t id = 0;
    for (int i = 1; i < 24; ++i) {
        char oldn[32], newn[32];
        snprintf(oldn, sizeof(oldn), "name.%d", i - 1);
        snprintf(newn, sizeof(newn), "name.%d", i);

        ASSERT_EQ(indurtdb_h_rename_point(h, 2, newn), 0)
            << "第 " << i << " 轮 rename 失败: 旧名索引槽未释放";
        EXPECT_EQ(indurtdb_h_find_by_name(h, oldn, &id), INDURTDB_ERR_NOT_FOUND)
            << "旧名应已注销: " << oldn;
        ASSERT_EQ(indurtdb_h_find_by_name(h, newn, &id), 0)
            << "新名应可查到: " << newn;
        EXPECT_EQ(id, 2u);
    }

    /* 再注册 7 个新点位（共 8 个，负载 0.5），证明无累积泄漏 */
    for (uint32_t pid = 0; pid < 8; ++pid) {
        if (pid == 2) continue;
        char nm[32];
        snprintf(nm, sizeof(nm), "extra.%u", pid);
        ASSERT_EQ(indurtdb_h_create_point(h, pid, nm, INDURTDB_TYPE_INT32,
                                          INDURTDB_ACCESS_READ_WRITE), 0)
            << "泄漏导致索引表无法容纳新点位: pid=" << pid;
    }

    indurtdb_h_close(h);
}

/* ==================== v3.9 T4: 分区 API ====================
 * 名称域以 (partition, name) 为唯一键; point_id 仍全局唯一且稠密。
 * 分区不是安全边界 (Q7)。默认分区为 0, 经 indurtdb_h_set_partition 改变。
 *
 * 用例套件名为 `ApiV39`(别名到既有 ApiV2Test fixture): gtest 以 TEST_F 的
 * fixture 记号作为套件名, 故用 `using ApiV39 = ApiV2Test;` 既复用既有
 * fixture, 又得到题目要求的精确用例名 ApiV39.<CaseName>。 */
using ApiV39 = ApiV2Test;


/* 8. 未调用 set_partition 时, 名称域调用默认落在分区 0 —— 与 v3.8 等价 */
TEST_F(ApiV39, DefaultPartitionMatchesLegacy) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64; cfg.max_subscribers = 4;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("defpart").c_str(), &cfg), 0);

    /* 旧签名: 无显式分区, 默认分区 0 */
    ASSERT_EQ(indurtdb_h_create_point(h, 7, "legacy.temp", INDURTDB_TYPE_INT32,
                                      INDURTDB_ACCESS_READ_WRITE), 0);
    uint32_t id = 0;
    ASSERT_EQ(indurtdb_h_find_by_name(h, "legacy.temp", &id), 0);
    EXPECT_EQ(id, 7u);

    indurtdb_point_t pt{};
    ASSERT_EQ(indurtdb_h_read_point(h, 7, &pt), 0);
    EXPECT_EQ(pt.partition, 0u) << "未 set_partition 时默认分区必须为 0";

    /* 显式分区 0 与默认一致 */
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 0, "legacy.temp", &id), 0);
    EXPECT_EQ(id, 7u);

    indurtdb_h_close(h);
}

/* 9. 显式分区形参: (1,"temp") 解析到分区 1, (0,"temp") 找不到 */
TEST_F(ApiV39, FindByNameInExplicitPartition) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64; cfg.max_subscribers = 4;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("findin").c_str(), &cfg), 0);

    ASSERT_EQ(indurtdb_h_create_point_in(h, 1, 5, "temp", INDURTDB_TYPE_INT32,
                                         INDURTDB_ACCESS_READ_WRITE), 0);
    uint32_t id = 0;
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 1, "temp", &id), 0);
    EXPECT_EQ(id, 5u);
    EXPECT_EQ(indurtdb_h_find_by_name_in(h, 0, "temp", &id), INDURTDB_ERR_NOT_FOUND)
        << "分区 0 不应看到分区 1 的名字";

    indurtdb_point_t pt{};
    ASSERT_EQ(indurtdb_h_read_point(h, 5, &pt), 0);
    EXPECT_EQ(pt.partition, 1u);

    indurtdb_h_close(h);
}

/* 10. set_partition 改变句柄默认: 不显式传分区的调用默认落在分区 1 */
TEST_F(ApiV39, HandleSetPartitionAffectsDefaults) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64; cfg.max_subscribers = 4;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("setpart").c_str(), &cfg), 0);

    ASSERT_EQ(indurtdb_h_create_point_in(h, 1, 9, "temp", INDURTDB_TYPE_INT32,
                                         INDURTDB_ACCESS_READ_WRITE), 0);
    ASSERT_EQ(indurtdb_h_set_partition(h, 1), INDURTDB_OK);

    /* 非显式调用 (旧签名) 现在默认落在分区 1 */
    uint32_t id = 0;
    ASSERT_EQ(indurtdb_h_find_by_name(h, "temp", &id), 0);
    EXPECT_EQ(id, 9u);

    /* 新的非显式注册也落在分区 1 */
    ASSERT_EQ(indurtdb_h_create_point(h, 10, "temp2", INDURTDB_TYPE_INT32,
                                      INDURTDB_ACCESS_READ_WRITE), 0);
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 1, "temp2", &id), 0);
    EXPECT_EQ(id, 10u);
    EXPECT_EQ(indurtdb_h_find_by_name_in(h, 0, "temp2", &id), INDURTDB_ERR_NOT_FOUND);

    /* 复位句柄默认分区后, 默认又回到分区 0 */
    ASSERT_EQ(indurtdb_h_set_partition(h, 0), INDURTDB_OK);
    EXPECT_EQ(indurtdb_h_find_by_name(h, "temp", &id), INDURTDB_ERR_NOT_FOUND);

    indurtdb_h_close(h);
}

/* 11. 显式形参优先于句柄默认 */
TEST_F(ApiV39, ExplicitOverridesHandleDefault) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64; cfg.max_subscribers = 4;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("override").c_str(), &cfg), 0);

    ASSERT_EQ(indurtdb_h_create_point_in(h, 0, 3, "p0only", INDURTDB_TYPE_INT32,
                                         INDURTDB_ACCESS_READ_WRITE), 0);
    ASSERT_EQ(indurtdb_h_set_partition(h, 1), INDURTDB_OK);

    /* 显式 0 仍落在分区 0, 而非句柄默认的 1 */
    uint32_t id = 0;
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 0, "p0only", &id), 0);
    EXPECT_EQ(id, 3u);
    EXPECT_EQ(indurtdb_h_find_by_name_in(h, 1, "p0only", &id), INDURTDB_ERR_NOT_FOUND);

    indurtdb_h_close(h);
}

/* 12. create/rename/delete 限定分区: 同名可跨分区共存; 错误分区不改动; 分区创建后固定 */
TEST_F(ApiV39, CreateRenameDeleteScoped) {
    indurtdb_cfg_t cfg{};
    cfg.max_points = 64; cfg.max_subscribers = 4;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, uniq("scoped").c_str(), &cfg), 0);

    /* 同名 "dup" 在分区 0 / 1 各注册到不同 id */
    ASSERT_EQ(indurtdb_h_create_point_in(h, 0, 1, "dup", INDURTDB_TYPE_INT32,
                                         INDURTDB_ACCESS_READ_WRITE), 0);
    ASSERT_EQ(indurtdb_h_create_point_in(h, 1, 2, "dup", INDURTDB_TYPE_INT32,
                                         INDURTDB_ACCESS_READ_WRITE), 0);

    uint32_t id = 0;
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup", &id), 0);
    EXPECT_EQ(id, 1u);
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 1, "dup", &id), 0);
    EXPECT_EQ(id, 2u);

    /* 错误分区 rename 返回 NOT_FOUND 且不改动分区 0 的点 */
    EXPECT_EQ(indurtdb_h_rename_point_in(h, 1, 1, "dup.x"), INDURTDB_ERR_NOT_FOUND);
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup", &id), 0)
        << "错误分区 rename 不得改动分区 0";
    EXPECT_EQ(id, 1u);
    EXPECT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup.x", &id), INDURTDB_ERR_NOT_FOUND);

    /* 错误分区 delete 返回 NOT_FOUND 且不改动 */
    EXPECT_EQ(indurtdb_h_delete_point_in(h, 1, 1), INDURTDB_ERR_NOT_FOUND);
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup", &id), 0)
        << "错误分区 delete 不得删除分区 0 的点";
    EXPECT_EQ(id, 1u);

    /* 正确分区 rename 生效, 且分区不变 */
    ASSERT_EQ(indurtdb_h_rename_point_in(h, 0, 1, "dup.x"), 0);
    EXPECT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup", &id), INDURTDB_ERR_NOT_FOUND);
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup.x", &id), 0);
    EXPECT_EQ(id, 1u);
    indurtdb_point_t pt{};
    ASSERT_EQ(indurtdb_h_read_point(h, 1, &pt), 0);
    EXPECT_EQ(pt.partition, 0u) << "rename 不得改变分区";
    EXPECT_STREQ(pt.name, "dup.x");

    /* 正确分区 delete 生效 */
    ASSERT_EQ(indurtdb_h_delete_point_in(h, 0, 1), 0);
    EXPECT_EQ(indurtdb_h_find_by_name_in(h, 0, "dup.x", &id), INDURTDB_ERR_NOT_FOUND);
    /* 分区 1 的同名点未受影响 */
    ASSERT_EQ(indurtdb_h_find_by_name_in(h, 1, "dup", &id), 0);
    EXPECT_EQ(id, 2u);

    indurtdb_h_close(h);
}

/* 13. issue #42：句柄级保段 detach（不 shm_unlink，可重新 attach 并接管 owner） */
TEST_F(ApiV2Test, DetachKeepsSegmentAndReattaches) {
    std::string name = uniq("detach");
    std::string shm_path = "/indurtdb_" + name;
    shm_unlink(shm_path.c_str());

    indurtdb_cfg_t cfg{};
    cfg.max_points = 16;
    cfg.max_subscribers = 0;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, name.c_str(), &cfg), 0);
    ASSERT_EQ(indurtdb_h_write_int32(h, 1, 42), 0);

    int fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    ASSERT_GE(fd, 0);
    close(fd);

    /* detach：句柄释放但段保留 */
    indurtdb_h_detach(h);
    fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    ASSERT_GE(fd, 0) << "detach 后段必须保留（不得 shm_unlink）";
    close(fd);

    /* 重新 open 应 attach 既有段、成为 owner 且读到原值 */
    indurtdb_t* h2 = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h2, name.c_str(), &cfg), 0);
    int32_t v = 0;
    ASSERT_EQ(indurtdb_h_read_int32(h2, 1, &v), 0);
    EXPECT_EQ(v, 42);

    /* owner close 后段被清理 */
    indurtdb_h_close(h2);
    fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    EXPECT_EQ(fd, -1);
    if (fd >= 0) close(fd);
}

/* 14. issue #42 评审 P1-2：fork 子进程 detach 不得改写在存活父进程的段头 */
TEST_F(ApiV2Test, ForkChildDetachDoesNotMutateParentHeader) {
    std::string name = uniq("forkdetach");
    std::string shm_path = "/indurtdb_" + name;
    shm_unlink(shm_path.c_str());

    indurtdb_cfg_t cfg{};
    cfg.max_points = 16;
    cfg.max_subscribers = 0;

    indurtdb_t* h = nullptr;
    ASSERT_EQ(indurtdb_h_open(&h, name.c_str(), &cfg), 0);
    ASSERT_EQ(indurtdb_h_write_int32(h, 1, 42), 0);

    pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        indurtdb_h_detach(h);
        _exit(0);
    }
    int st = 0;
    ASSERT_EQ(waitpid(child, &st, 0), child);
    ASSERT_TRUE(WIFEXITED(st));
    ASSERT_EQ(WEXITSTATUS(st), 0);

    int fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    ASSERT_GE(fd, 0);
    irt_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    ASSERT_EQ(pread(fd, &hdr, sizeof(hdr), 0), (ssize_t)sizeof(hdr));
    close(fd);
    EXPECT_EQ(hdr.owner_pid, (int32_t)getpid())
        << "子进程 detach 不得清零父进程段头 owner_pid";
    EXPECT_EQ(hdr.flags & IRT_HDR_FLAG_DETACHED, 0u)
        << "子进程 detach 不得置父进程段头 DETACHED 标记";

    /* 父进程仍可正常读写；owner close 仍应清理段 */
    int32_t v = 0;
    ASSERT_EQ(indurtdb_h_read_int32(h, 1, &v), 0);
    EXPECT_EQ(v, 42);
    indurtdb_h_close(h);
    fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    EXPECT_EQ(fd, -1);
    if (fd >= 0) close(fd);
}

/* 15. issue #42：非 owner detach 不删段、不改 owner 语义（等价 close） */
TEST_F(ApiV2Test, NonOwnerDetachKeepsOwnerSegment) {
    std::string name = uniq("nonowner");
    std::string shm_path = "/indurtdb_" + name;
    shm_unlink(shm_path.c_str());

    indurtdb_cfg_t cfg{};
    cfg.max_points = 16;
    cfg.max_subscribers = 0;

    indurtdb_t* owner = nullptr;
    indurtdb_t* attacher = nullptr;
    ASSERT_EQ(indurtdb_h_open(&owner, name.c_str(), &cfg), 0);
    ASSERT_EQ(indurtdb_h_write_int32(owner, 1, 77), 0);
    ASSERT_EQ(indurtdb_h_open(&attacher, name.c_str(), &cfg), 0);

    indurtdb_h_detach(attacher);  /* 非 owner：不得删除段或有 DETACHED 语义影响 */
    int fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    ASSERT_GE(fd, 0);
    close(fd);
    int32_t v = 0;
    ASSERT_EQ(indurtdb_h_read_int32(owner, 1, &v), 0);
    EXPECT_EQ(v, 77);

    indurtdb_h_close(owner);
    fd = shm_open(shm_path.c_str(), O_RDONLY, 0);
    EXPECT_EQ(fd, -1);
    if (fd >= 0) close(fd);
}

/* issue #31 缺陷 B：容量不一致 attach 必须 fail-closed（不越界、保留旧段），
 * 仅完全一致容量可重新 attach 并按名查找/读回。 */
TEST_F(ApiV2Test, AttachRejectsCapacityMismatchAndKeepsSegment) {
    std::string name = uniq("capmis");
    indurtdb_cfg_t cfg{};
    cfg.max_points = 1024;
    cfg.max_subscribers = 8;

    indurtdb_t* owner = nullptr;
    ASSERT_EQ(indurtdb_h_open(&owner, name.c_str(), &cfg), 0);
    ASSERT_EQ(indurtdb_h_create_point(owner, 0, "p0", INDURTDB_TYPE_INT32,
                                      INDURTDB_ACCESS_READ_WRITE), 0);
    ASSERT_EQ(indurtdb_h_write_int32(owner, 0, 123), 0);

    indurtdb_t* bad = nullptr;
    indurtdb_cfg_t small = cfg;
    small.max_points = 64;
    EXPECT_EQ(indurtdb_h_open(&bad, name.c_str(), &small), INDURTDB_ERR_ARG);
    EXPECT_EQ(bad, nullptr);
    bad = nullptr;
    indurtdb_cfg_t subsmall = cfg;
    subsmall.max_subscribers = 4;
    EXPECT_EQ(indurtdb_h_open(&bad, name.c_str(), &subsmall), INDURTDB_ERR_ARG);
    EXPECT_EQ(bad, nullptr);
    bad = nullptr;
    indurtdb_cfg_t subbig = cfg;
    subbig.max_subscribers = 16;
    EXPECT_EQ(indurtdb_h_open(&bad, name.c_str(), &subbig), INDURTDB_ERR_ARG);
    EXPECT_EQ(bad, nullptr);

    /* 旧段仍完整可用；同容量 attach 正常按名查找/读回 */
    indurtdb_t* att = nullptr;
    ASSERT_EQ(indurtdb_h_open(&att, name.c_str(), &cfg), 0);
    uint32_t id = 999;
    ASSERT_EQ(indurtdb_h_find_by_name_in(att, 0, "p0", &id), 0);
    EXPECT_EQ(id, 0u);
    int32_t v = 0;
    ASSERT_EQ(indurtdb_h_read_int32(att, 0, &v), 0);
    EXPECT_EQ(v, 123);
    indurtdb_h_close(att);
    indurtdb_h_close(owner);

    int fd = shm_open(("/indurtdb_" + name).c_str(), O_RDONLY, 0);
    EXPECT_EQ(fd, -1);
    if (fd >= 0) close(fd);
}

}  // namespace
