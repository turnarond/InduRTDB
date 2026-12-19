/**
 * @file rtdbd_snapshot_apply.h
 * @brief S5e：rtdbd 内部"点集快照→本机点集受控应用"+ epoch 栅门。
 *
 * 边界（用户裁决）：原子性仅对 S2 同步受控 view 成立——applying 期间不发布新
 * epoch，受控 view 通过 rtdbd_snapshot_apply_is_applying() 拒绝发布混合态；
 * UDS/VSOA GET/LIST 与直连 SHM 读者仍可能看到逐点进度，**不宣称全局原子**。
 * 本模块只调公开 indurtdb_h_* API，不进 libindurtdb public 头、不改 117 计数。
 */
#ifndef RTDBD_SNAPSHOT_APPLY_H_
#define RTDBD_SNAPSHOT_APPLY_H_

#include <stdbool.h>
#include <stdint.h>
#include "indurtdb/indurtdb.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * 逐点应用快照。point_ids[i] 与 points[i] 一一对应（indurtdb_point_t 无 id 字段）。
 * - 陈旧快照（snapshot_epoch < current）：整组拒绝，applied=failed=0，返回 false；
 * - 点级 LWW（issue #34）：入站 source_timestamp_ns < 本地点时间戳 → 跳过该点
 *   （保留本地较新值；相等/更新则应用）。跳过不计失败；有跳过时在
 *   advance_to(snapshot_epoch) 后再 next() 推高本机 epoch，触发对端（epoch
 *   胜者）回拉本地较新值，避免 epoch 判据下单向永久分叉。
 * - 成功：写入若干点后 rtdbd_epoch_advance_to(snapshot_epoch)（有跳过再加 next），
 *   返回 true；applied=实际写入点数，skipped 经 getter 读取；
 * - 失败（id 越界/只读点）：已写点不回滚、epoch 不推进，返回 false + 计数。
 * 保真 value/type/quality/source_timestamp_ns；timestamp_ns 公开 API 无法回填。
 */
bool rtdbd_snapshot_apply(indurtdb_t *h, const uint32_t *point_ids,
                          const indurtdb_point_t *points, uint32_t count,
                          uint64_t snapshot_epoch, uint32_t *applied, uint32_t *failed);

/** 最近一次 apply 的 LWW 跳过点数（被拒绝/未调用时为 0）。 */
uint32_t rtdbd_snapshot_apply_last_skipped(void);

/** 受控 view 栅门查询：applying 期间 true。 */
bool rtdbd_snapshot_apply_is_applying(void);

/** 测试钩子：在逐点写之间回调（step 为已写点数）；产品构建为空实现。 */
void rtdbd_snapshot_apply_set_hook(void (*hook)(uint32_t step));

/** 仅供单测：重置 applying 状态。 */
void rtdbd_snapshot_apply_reset_for_test(void);

/** issue #42：运行时 stop/start 复位（applying + skipped + LWW 位图）。 */
void rtdbd_snapshot_apply_reset(void);

#ifdef __cplusplus
}
#endif
#endif /* RTDBD_SNAPSHOT_APPLY_H_ */
