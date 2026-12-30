/**
 * @file stats.h
 * @brief rtdbd 运行统计与健康自检（B1，v3.7 主题B）
 *
 * 设计约束：
 * - 定长计数器单例，零堆分配（满足嵌入式「热路径零堆」不变式）
 * - 埋点只做 ++ 计数，绝不写日志/不阻塞（可在 poll 循环内直接调用）
 * - 信号处理器只置 volatile sig_atomic_t 标志，绝不直接 dump（见 rtdbd.c on_signal）
 *
 * 注：本文件位于 rtdbd/src/ 而非计划书所写的 rtdbd/include/rtdbd/，
 *     以与同批次的其它私有头保持一致（rtdbd 内部私有头统一放 src/）。
 */
#ifndef RTDBD_STATS_H_
#define RTDBD_STATS_H_

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include <rtdbd/protocol.h>   /* RTDBD_HEALTH_*：单一事实来源，杜绝数值漂移 */
#include <indurtdb/indurtdb.h> /* v3.9 T5：自检改走句柄 API，需要 indurtdb_t */
#include "session/rtdbd_session.h" /* T4c：rtdbd_notify_counters_t（内部 POD，无 SDK 依赖） */

#ifdef __cplusplus
extern "C" {
#endif

/* T4 只读诊断 URL（单一来源；vsoa_adapter 内联分派与 listener 注册共用）。 */
const char *rtdbd_stats_snapshot_url(void);

/* F3b 诊断：sync 状态只读出口（current/known_max/connector 状态计数）。 */
typedef struct {
    uint64_t current_epoch;
    uint64_t known_max_epoch;
    uint32_t hello_count;
    uint32_t peer_state_valid_count;
    uint32_t pull_decide_true_count;
    uint32_t pull_full_sent_count;
    uint32_t connector_n;
    uint32_t connector_connected_n;
    uint32_t candidates_n;
    uint32_t select_ok;
    uint64_t winner_epoch;
    uint32_t winner_is_self;
    uint32_t epoch_restored;
} rtdbd_sync_stats_t;
const char *rtdbd_sync_stats_url(void);
rtdbd_sync_stats_t rtdbd_sync_stats_snapshot(void);
void rtdbd_sync_stats_set_connector_n(uint32_t n, uint32_t connected_n);
void rtdbd_sync_stats_set_epoch_restored(bool restored);
void rtdbd_sync_stats_set_selection(uint32_t candidates_n, bool select_ok,
                                    uint64_t winner_epoch, bool winner_is_self);
void rtdbd_sync_stats_update(uint64_t current, uint64_t known_max,
                             uint32_t hello_count, uint32_t valid_count,
                             bool decide_true, bool pull_sent);
const char *rtdbd_stats_defer_url(void);
const char *rtdbd_stats_notify_gate_url(void);

/* T4a/P3：完整 T3 统计快照（专有 /stats/snapshot 只读出口）。 */
typedef struct {
    uint64_t wall_ms;
    uint64_t frames;
    uint64_t bytes;
    uint64_t point_count;
} rtdbd_snapshot_stats_t;
rtdbd_snapshot_stats_t rtdbd_snapshot_stats_snapshot(void);
void rtdbd_snapshot_stats_reset_for_test(void);
void rtdbd_stats_note_snapshot_frame(uint32_t n_points, uint32_t bytes);
void rtdbd_stats_note_snapshot_wall_ms(uint64_t ms);

/* T4c/P9：NOTIFY 门控诊断的进程级聚合（UDS/VSOA 两前端共享）。
 * 字段与现有 32B rtdbd_notify_counters_t 一一对应，不新增公开 POD。 */
rtdbd_notify_counters_t rtdbd_notify_stats_snapshot(void);
void rtdbd_notify_stats_reset_for_test(void);
void rtdbd_stats_note_rbe_gate_hit(void);
void rtdbd_stats_note_rbe_gate_miss(void);
void rtdbd_stats_note_caps_only_done(void);

/* T4b/P6：延迟动作队列诊断快照（专有只读 URL /stats/defer 的 POD 来源）。
 * 字段名与 13 号 §11.1 冻结的 P6 权威字段一一对应；不进 lib public 头。 */
typedef struct {
    uint64_t deferred_ops;
    uint64_t callback_reconnect_attempts;
    uint64_t sub_rebuild_ok;
    uint64_t caps_reset_ok;
} rtdbd_defer_stats_t;

rtdbd_defer_stats_t rtdbd_defer_stats_snapshot(void);
void rtdbd_defer_stats_reset_for_test(void);
void rtdbd_stats_note_defer_executed(void);
void rtdbd_stats_note_callback_reconnect(void);
void rtdbd_stats_note_sub_rebuild_ok(void);
void rtdbd_stats_note_caps_reset_ok(void);

/* 错误计数分类：rtdbd 内部各类可观测故障的累加点 */
typedef struct {
    uint64_t n_writes;          /* 成功写次数（do_write 返回 0） */
    uint64_t n_notifies;        /* 入队通知数（=广播次数；含触发丢弃的入队，不扣 notify_drop） */
    uint64_t decode_fail;       /* 请求解析失败：magic/version 不符、payload 长度不符 */
    uint64_t write_rejected;    /* 鉴权拒绝（policy deny） */
    uint64_t write_error;       /* do_write 返回非 0 且非 -99（类型不支持） */
    uint64_t notify_drop;       /* 通知丢弃数（队列满丢最旧 + 连接关闭丢弃待发队列） */
    uint64_t notify_drop_live;  /* 实时通知因队列压力被丢弃的次数 */
    uint64_t notify_drop_snapshot; /* 快照通知因队列压力被丢弃的次数（应为 0） */
    uint64_t notify_send_fail;  /* 出站发送失败（对端已关闭等） */
    uint64_t n_batch_read_reqs; /* v3.11：BATCH_READ 请求数 */
    uint64_t n_batch_write_reqs;/* v3.11：BATCH_WRITE 请求数 */
    uint64_t conn_alloc_fail;   /* v3.11：连接槽分配失败 */
    uint64_t subs_alloc_fail;   /* v3.11：订阅表构建/扩容失败 */
    uint64_t uptime_ns;         /* 最近一次快照时的进程启动至今纳秒 */
    int      health;            /* 最近一次自检结果：RTDBD_HEALTH_* */
} rtdbd_stats_t;

/* 计数器单例（定长，进程内唯一） */
extern rtdbd_stats_t g_stats;

/* issue #42：运行时 stop/start 复位全部统计与健康计时。 */
void rtdbd_stats_reset(void);

/* 记录进程启动时刻（main 早期调用一次），供 uptime 计算 */
void rtdbd_stats_mark_start(void);

/* 错误类事件统一入口：除累加对应计数外，刷新「最近错误时刻」，
 * 供健康判定的 60s 滑动窗口使用（健康状态因此可自愈，不会永久锁存 DEGRADED）。 */
void rtdbd_stats_note_error(void);

/* 自检（核心段 + 计数分类，由 stats.c 实现，不依赖连接表）。
 * v3.9 T5：核心段自检改走句柄 API，需传入实例句柄 h。
 * 返回 RTDBD_HEALTH_*，并写入 g_stats.health。
 * 规则：核心段损坏 → UNHEALTHY；仅错误计数非零（有被拒写/丢通知等）→ DEGRADED；
 *       一切正常 → OK。 */
int rtdbd_self_check_core(indurtdb_t* h);

/* 文本化导出（SIGUSR1 dump 走此路径，在主循环内调用，非信号上下文） */
void rtdbd_stats_dump(FILE* fp);

#ifdef __cplusplus
}
#endif

#endif /* RTDBD_STATS_H_ */
