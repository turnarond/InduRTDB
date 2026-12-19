/**
 * @file stats.c
 * @brief rtdbd 运行统计与健康自检实现（B1，v3.7 主题B）
 *
 * 计数器单例定长无堆；埋点只做 ++。本文件不持有连接表（连接表是 rtdbd.c 的
 * 全局 g_conns），以避免 stats 反向依赖 rtdbd 的内部连接结构。
 */
#include "stats.h"

#include <indurtdb/indurtdb.h>
#include <string.h>
#include <time.h>

/* 计数器单例：文件域静态，零堆分配 */
rtdbd_stats_t g_stats;

const char *rtdbd_stats_snapshot_url(void) { return "/stats/snapshot"; }
const char *rtdbd_sync_stats_url(void) { return "/stats/sync"; }
static rtdbd_sync_stats_t g_sync_stats;

rtdbd_sync_stats_t rtdbd_sync_stats_snapshot(void) { return g_sync_stats; }

void rtdbd_sync_stats_update(uint64_t current, uint64_t known_max,
                             uint32_t hello_count, uint32_t valid_count,
                             bool decide_true, bool pull_sent)
{
    g_sync_stats.current_epoch = current;
    g_sync_stats.known_max_epoch = known_max;
    g_sync_stats.hello_count = hello_count;
    g_sync_stats.peer_state_valid_count = valid_count;
    if (decide_true) g_sync_stats.pull_decide_true_count++;
    if (pull_sent) g_sync_stats.pull_full_sent_count++;
}
void rtdbd_sync_stats_set_connector_n(uint32_t n, uint32_t connected_n)
{
    g_sync_stats.connector_n = n;
    g_sync_stats.connector_connected_n = connected_n;
}

void rtdbd_sync_stats_set_epoch_restored(bool restored)
{
    g_sync_stats.epoch_restored = restored ? 1u : 0u;
}

void rtdbd_sync_stats_set_selection(uint32_t candidates_n, bool select_ok,
                                    uint64_t winner_epoch, bool winner_is_self)
{
    g_sync_stats.candidates_n = candidates_n;
    g_sync_stats.select_ok = select_ok ? 1u : 0u;
    g_sync_stats.winner_epoch = winner_epoch;
    g_sync_stats.winner_is_self = winner_is_self ? 1u : 0u;
}
const char *rtdbd_stats_defer_url(void) { return "/stats/defer"; }
const char *rtdbd_stats_notify_gate_url(void) { return "/stats/notify-gate"; }

/* T4a/P3：完整 T3 统计聚合 */
static rtdbd_snapshot_stats_t g_snapshot_stats;

rtdbd_snapshot_stats_t rtdbd_snapshot_stats_snapshot(void)
{
    return g_snapshot_stats;
}

void rtdbd_snapshot_stats_reset_for_test(void)
{
    memset(&g_snapshot_stats, 0, sizeof(g_snapshot_stats));
}

void rtdbd_stats_note_snapshot_frame(uint32_t n_points, uint32_t bytes)
{
    g_snapshot_stats.frames++;
    g_snapshot_stats.bytes += bytes;
    g_snapshot_stats.point_count += n_points;
}

void rtdbd_stats_note_snapshot_wall_ms(uint64_t ms)
{
    g_snapshot_stats.wall_ms = ms;
}

/* T4c/P9：NOTIFY 门控诊断聚合（UDS/VSOA 共享；不挂连接上下文） */
static rtdbd_notify_counters_t g_notify_stats;

rtdbd_notify_counters_t rtdbd_notify_stats_snapshot(void)
{
    return g_notify_stats;
}

void rtdbd_notify_stats_reset_for_test(void)
{
    memset(&g_notify_stats, 0, sizeof(g_notify_stats));
}

void rtdbd_stats_note_rbe_gate_hit(void)
{
    g_notify_stats.rbe_gate_hits++;
}

void rtdbd_stats_note_rbe_gate_miss(void)
{
    g_notify_stats.rbe_gate_misses++;
}

void rtdbd_stats_note_caps_only_done(void)
{
    g_notify_stats.snapshot_done_caps_only++;
}

/* T4b/P6：延迟动作诊断计数（进程级、单线程；不挂 rtdbd_ctx_t） */
static rtdbd_defer_stats_t g_defer_stats;

rtdbd_defer_stats_t rtdbd_defer_stats_snapshot(void)
{
    return g_defer_stats;
}

void rtdbd_defer_stats_reset_for_test(void)
{
    memset(&g_defer_stats, 0, sizeof(g_defer_stats));
}

void rtdbd_stats_note_defer_executed(void)
{
    g_defer_stats.deferred_ops++;
}

void rtdbd_stats_note_callback_reconnect(void)
{
    g_defer_stats.callback_reconnect_attempts++;
}

void rtdbd_stats_note_sub_rebuild_ok(void)
{
    g_defer_stats.sub_rebuild_ok++;
}

void rtdbd_stats_note_caps_reset_ok(void)
{
    g_defer_stats.caps_reset_ok++;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* 进程启动时刻（CLOCK_MONOTONIC），mark_start 记录一次 */
static uint64_t g_start_ns;

/* 最近一次「错误类事件」的时刻（CLOCK_MONOTONIC）。
 * 健康判定用滑动窗口而非累计值：单次瞬时误请求不应让进程余生都是
 * DEGRADED（信号一旦不具区分度就等于没有信号，必然演变成告警疲劳）。 */
static uint64_t g_last_err_ns;

/* DEGRADED 判定窗口：最近该时间窗内出现过错误类事件即降级。
 * 取 60s：足以覆盖一次瞬时误操作，又能让稳态无错的进程自动回落到 OK。 */
#define RTDBD_DEGRADED_WINDOW_NS (60ull * 1000000000ull)

/* 错误类事件统一入口：刷新最近错误时刻（供健康窗口判定）。 */
void rtdbd_stats_note_error(void)
{
    g_last_err_ns = now_ns();
}

void rtdbd_stats_mark_start(void)
{
    g_start_ns = now_ns();
}

void rtdbd_stats_reset(void)
{
    memset(&g_stats, 0, sizeof(g_stats));
    memset(&g_sync_stats, 0, sizeof(g_sync_stats));
    memset(&g_snapshot_stats, 0, sizeof(g_snapshot_stats));
    memset(&g_notify_stats, 0, sizeof(g_notify_stats));
    memset(&g_defer_stats, 0, sizeof(g_defer_stats));
    g_start_ns = 0u;
    g_last_err_ns = 0u;
}

/* 依据「最近窗口内是否有错误」分类健康，可自愈：
 *   - 最近 DEGRADED_WINDOW_NS 内出现过错误类事件 → DEGRADED；
 *   - 窗口内无新错误 → 自动回落到 OK。
 * 累计计数仍完整保留在 g_stats 中（供差分与告警判据），但不用于锁存状态。 */
static int classify(void)
{
    if (g_last_err_ns == 0) return RTDBD_HEALTH_OK;
    uint64_t now = now_ns();
    if (now < g_last_err_ns) return RTDBD_HEALTH_OK;          /* 时钟异常，保守判 OK */
    if (now - g_last_err_ns > RTDBD_DEGRADED_WINDOW_NS) return RTDBD_HEALTH_OK;
    return RTDBD_HEALTH_DEGRADED;
}

int rtdbd_self_check_core(indurtdb_t* h)
{
    int core = indurtdb_h_self_check(h);   /* 段头 magic/version，纯读 */
    if (core == INDURTDB_HEALTH_UNHEALTHY) {
        g_stats.health = RTDBD_HEALTH_UNHEALTHY;
    } else {
        g_stats.health = classify();
    }
    g_stats.uptime_ns = g_start_ns ? (now_ns() - g_start_ns) : 0;
    return g_stats.health;
}

void rtdbd_stats_dump(FILE* fp)
{
    if (!fp) return;
    g_stats.uptime_ns = g_start_ns ? (now_ns() - g_start_ns) : 0;
    fprintf(fp, "# rtdbd stats\n");
    fprintf(fp, "health            = %d\n", g_stats.health);
    fprintf(fp, "uptime_ns         = %llu\n", (unsigned long long)g_stats.uptime_ns);
    fprintf(fp, "n_writes          = %llu\n", (unsigned long long)g_stats.n_writes);
    fprintf(fp, "n_notifies        = %llu\n", (unsigned long long)g_stats.n_notifies);
    fprintf(fp, "decode_fail       = %llu\n", (unsigned long long)g_stats.decode_fail);
    fprintf(fp, "write_rejected    = %llu\n", (unsigned long long)g_stats.write_rejected);
    fprintf(fp, "write_error       = %llu\n", (unsigned long long)g_stats.write_error);
    fprintf(fp, "notify_drop       = %llu\n", (unsigned long long)g_stats.notify_drop);
    fprintf(fp, "notify_drop_live  = %llu\n", (unsigned long long)g_stats.notify_drop_live);
    fprintf(fp, "notify_drop_snapshot = %llu\n", (unsigned long long)g_stats.notify_drop_snapshot);
    fprintf(fp, "notify_send_fail  = %llu\n", (unsigned long long)g_stats.notify_send_fail);
    fprintf(fp, "n_batch_read_reqs = %llu\n", (unsigned long long)g_stats.n_batch_read_reqs);
    fprintf(fp, "n_batch_write_reqs= %llu\n", (unsigned long long)g_stats.n_batch_write_reqs);
    fprintf(fp, "conn_alloc_fail   = %llu\n", (unsigned long long)g_stats.conn_alloc_fail);
    fprintf(fp, "subs_alloc_fail   = %llu\n", (unsigned long long)g_stats.subs_alloc_fail);
}
