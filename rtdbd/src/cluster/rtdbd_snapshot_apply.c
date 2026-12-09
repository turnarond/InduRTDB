/**
 * @file rtdbd_snapshot_apply.c
 * @brief S5e：rtdbd 内部点集快照受控应用（不动 lib API/117/opcode/ABI）。
 */
#include "rtdbd_snapshot_apply.h"

#include <stdatomic.h>
#include <string.h>

#include "cluster/rtdbd_epoch.h"

static atomic_bool g_applying = ATOMIC_VAR_INIT(false);
#ifdef S5E_APPLY_HOOK
static void (*g_hook)(uint32_t step) = NULL;
#endif

bool rtdbd_snapshot_apply_is_applying(void)
{
    return atomic_load_explicit(&g_applying, memory_order_acquire);
}

void rtdbd_snapshot_apply_set_hook(void (*hook)(uint32_t step))
{
#ifdef S5E_APPLY_HOOK
    g_hook = hook; /* 仅单测构建：apply 前设置、apply 后清除 */
#else
    (void)hook;    /* 产品构建：空实现，不暴露钩子语义 */
#endif
}

void rtdbd_snapshot_apply_reset_for_test(void)
{
    atomic_store_explicit(&g_applying, false, memory_order_release);
#ifdef S5E_APPLY_HOOK
    g_hook = NULL;
#endif
}

bool rtdbd_snapshot_apply(indurtdb_t *h, const uint32_t *point_ids,
                          const indurtdb_point_t *points, uint32_t count,
                          uint64_t snapshot_epoch, uint32_t *applied, uint32_t *failed)
{
    uint32_t done = 0u, bad = 0u;
    if (applied) *applied = 0u;
    if (failed) *failed = 0u;
    if (!h || !point_ids || !points || count == 0u) return false;

    /* 陈旧快照整组拒绝：不写任何点、不推进 epoch（防"点集已旧/epoch 仍新"）。 */
    if (rtdbd_epoch_is_stale(snapshot_epoch)) return false;

    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&g_applying, &expected, true,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire)) {
        return false; /* 已有 apply 在进行，拒绝并发应用 */
    }

    /* issue #30 缺陷2：id 在 max_points 范围内但未注册时，槽位零填充（access=0），
     * indurtdb_h_write_quality_ts 会成功 → epoch 被推进；业务随后注册同名点时
     * h_point_register 清零值，current==winner 使 pull_decide 熄灭，永久失步。
     * 判据与 h_point_register 的占用判据一致：name[0] != '\0'。
     * 整组拒绝（不写任何点、不推进 epoch），保留下次拉取机会。 */
    for (uint32_t i = 0u; i < count; ++i) {
        indurtdb_point_t cur;
        /* 越界 id 的 read 会失败：保留既有"逐点失败"语义，不在这里整组拒绝。 */
        if (indurtdb_h_read_point(h, point_ids[i], &cur) == 0 &&
            cur.name[0] == '\0') {
            atomic_store_explicit(&g_applying, false, memory_order_release);
            return false;
        }
    }

    for (uint32_t i = 0u; i < count; ++i) {
        const indurtdb_point_t *p = &points[i];
        int rc = indurtdb_h_write_quality_ts(h, point_ids[i], p->type,
                                             &p->value, p->source_timestamp_ns,
                                             p->quality);
        if (rc != 0) {
            ++bad;
        } else {
            ++done;
        }
#ifdef S5E_APPLY_HOOK
        if (g_hook) g_hook(i + 1u); /* 仅测试构建：放大并发窗口、观察 gate */
#else
        (void)i;
#endif
    }

    /* 全成功才发布新 epoch；部分失败不回滚、不推进（诚实边界）。 */
    if (bad == 0u) {
        rtdbd_epoch_advance_to(snapshot_epoch);
    }
    atomic_store_explicit(&g_applying, false, memory_order_release);
    if (applied) *applied = done;
    if (failed) *failed = bad;
    return bad == 0u;
}
