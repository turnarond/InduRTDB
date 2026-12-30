/**
 * @file indurtdb.c
 * @brief InduRTDB 主 API
 *   v3.4: 去单例化 (API v2 句柄化)。内部以 indurtdb_t 实例承载 shm/pm/sub,
 *         所有真实逻辑在 indurtdb_h_* 上; v1 全局函数 = 默认句柄 g_default 的薄封装。
 * @version 3.4.0
 * @date 2026-10-03
 * @copyright MIT License
 */

#include <indurtdb/indurtdb.h>
#include "core/irt_shm.h"
#include "core/irt_point_manager.h"
#include "core/irt_subscription.h"
#include "core/irt_config.h"
#include "core/irt_index.h"
#include "core/irt_delta.h"
#include "core/irt_meta_timeout.h"
#include <internal/irt_seqlock.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <unistd.h>

/* ---- 实例 (不透明句柄的内部定义) ---- */
struct indurtdb {
    irt_shm_t shm;
    irt_pm_t  pm;
    irt_sub_t sub;
    bool      initialized;
    int32_t   owner_pid;   /* fork 检测: 非零时 compare getpid() */
    int       delta_fd;    /* v3.7 B4: 运行时变更 delta 日志（追加写）；-1 = 未启用 */
    uint32_t  default_partition;  /* v3.9: 名称域调用的默认分区（初值 0） */
};

/* 定长实例表, 零堆分配 (满足"核心层无堆"不变式) */
#define IRT_MAX_INSTANCES 64
static indurtdb_t g_registry[IRT_MAX_INSTANCES];
static uint32_t   g_used_mask;          /* 槽位占用位图 */
static indurtdb_t* g_default = NULL;    /* v1 单例对应的实例句柄 */

/* 每个线程独立的错误信息, 无需锁保护 */
static _Thread_local char g_last_error[256];

static void set_error(const char* msg) {
    snprintf(g_last_error, sizeof(g_last_error), "%s", msg);
}

/* v3.9：句柄默认分区（**单处读取点**）。名称域函数未显式传入分区时取此值。
 * 初值 0（v3.8 语义等价）；由 indurtdb_h_set_partition 修改。
 * NULL 句柄回退 0 —— 随后的 ENSURE_H 仍会以 NOT_INIT 拒绝，不在此处报错。 */
static uint32_t h_default_partition(const indurtdb_t* h) {
    return h ? h->default_partition : 0u;
}

/* ---- 实例槽位管理 ---- */
static indurtdb_t* inst_alloc(void) {
    for (uint32_t i = 0; i < IRT_MAX_INSTANCES; ++i) {
        if (!(g_used_mask & (1u << i))) {
            g_used_mask |= (1u << i);
            indurtdb_t* h = &g_registry[i];
            memset(h, 0, sizeof(*h));
            h->delta_fd = -1;   /* 结构性保证：见下方 inst_init 说明 */
            return h;
        }
    }
    return NULL;
}
static void inst_free(indurtdb_t* h);     /* 前向声明, 定义见下 */
static void inst_shutdown(indurtdb_t* h); /* 前向声明, 供 inst_init 使用 */

static void inst_free(indurtdb_t* h) {
    if (!h) return;
    for (uint32_t i = 0; i < IRT_MAX_INSTANCES; ++i) {
        if (h == &g_registry[i]) { g_used_mask &= ~(1u << i); return; }
    }
}

/* ---- 实例生命周期 (v2 真实实现) ---- */
static int inst_init(indurtdb_t* h, const char* instance_id,
                     uint32_t max_points, uint32_t max_subscribers) {
    /* fork 后子进程自动重置 (继承的 owner_pid 仍为父 PID, getpid() 已是子 PID) */
    if (h->initialized && h->owner_pid != 0
        && h->owner_pid != (int32_t)getpid()) {
        h->shm.os.owner = false;  /* 子进程不是 owner, 禁止 unlink 误删父段 */
        inst_shutdown(h);
    }
    if (h->initialized) { set_error("already initialized"); return INDURTDB_ERR_ARG; }
    if (!instance_id || instance_id[0] == '\0'
        || max_points == 0) { set_error("invalid argument"); return INDURTDB_ERR_ARG; }

    memset(h, 0, sizeof(*h));
    /* delta_fd **必须**显式置 -1：memset 会把它清成 0，而 0 是合法 fd（stdin）。
     * 若留 0，则"未启用 delta"的守卫 `delta_fd < 0` 永不成立 —— 每次 CRUD 都会
     * 向 stdin 写 80B 记录，且 inst_shutdown 会 close(stdin)，之后任意 open()
     * 都可能复用 fd 0 而被误关。故在 inst_alloc 与此处双重置位。 */
    h->delta_fd = -1;

    /* v3.9：句柄默认分区显式置 0（memset 已清零；此处保证语义锚点不依赖 memset）。
     * inst_shutdown 的 memset 会在关闭时一并复位。 */
    h->default_partition = 0u;

    if (irt_shm_init(&h->shm, instance_id, max_points, max_subscribers) != 0) {
        set_error("shm init failed");
        return INDURTDB_ERR_ARG;
    }
    irt_pm_init(&h->pm, &h->shm);
    irt_sub_init(&h->sub, &h->shm);
    __atomic_store_n(&h->initialized, true, __ATOMIC_RELEASE);
    h->owner_pid = (int32_t)getpid();
    return 0;
}
static void inst_shutdown(indurtdb_t* h) {
    if (!__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) return;
    /* 先标记未初始化 (RELEASE), 阻止并发 ENSURE 通过; 之后 ACQUIRE 读到 false 即不再访问 shm */
    __atomic_store_n(&h->initialized, false, __ATOMIC_RELEASE);
    if (h->delta_fd >= 0) { close(h->delta_fd); h->delta_fd = -1; }
    irt_shm_shutdown(&h->shm);
    memset(h, 0, sizeof(*h));
}

/* 把 pm 层的内部负值翻译成对外的语义化错误码。
 *
 * 此前本层原样透传 pm 的返回值，而两套编码并不一致：
 *   内部 -2 = 写冲突      → 对外恰好是 NOT_FOUND 的值（语义错位）
 *   内部 -3 = 只读拒写    → 对外恰好是 ERR_FULL 的值（语义错位）
 * 结果是 indurtdb_h_write_* 从不返回头文件承诺的 INDURTDB_ERR_BUSY，
 * 调用方无法按文档区分「忙」「只读」「越界」。此处统一对齐。 */
static int h_translate_write_rc(int rc) {
    switch (rc) {
    case 0:  return INDURTDB_OK;
    case -1: return INDURTDB_ERR_ARG;        /* id 越界 / 参数非法 */
    case -2: return INDURTDB_ERR_BUSY;       /* seqlock 冲突，重试耗尽 */
    case -3: return INDURTDB_ERR_READ_ONLY;  /* SRS §4.3 只读点位拒写 */
    default: return rc;                      /* 其余原样透传 */
    }
}

/* 写入成功后通知库内回调订阅者 (用栈变量读, 避免 _Thread_local 缓冲被回调重入覆盖)。
 * 无回调订阅时跳过读点：rtdbd 使用自有订阅表，此处热路径不应多付一次 128B 拷贝。 */
static int h_write_and_notify(indurtdb_t* h, int rc, uint32_t id) {
    if (rc == 0 && h->sub.slot_count != 0) {
        indurtdb_point_t pt;
        if (irt_pm_read(&h->pm, id, &pt) == 0)
            irt_sub_notify(&h->sub, id, &pt);
    }
    return h_translate_write_rc(rc);
}

#define ENSURE_H(h) do { \
    if (!h || !__atomic_load_n(&(h)->initialized, __ATOMIC_ACQUIRE)) \
        { set_error("not initialized"); return INDURTDB_ERR_NOT_INIT; } \
} while (0)

/* v1 兼容: v2 未初始化返回 INDURTDB_ERR_NOT_INIT, 但 v1 历史契约是 -1。
 * v1 薄封装统一把该码映射回 -1, 保证既有调用方(只判 <0)行为不变。
 * 必须是函数(非宏): 避免参数被求值两次导致写/读/计数被重复执行。 */
static inline int v1_int(int rc) {
    return rc == INDURTDB_ERR_NOT_INIT ? -1 : rc;
}

/* ============ API v2 (句柄化, 真实实现) ============ */

int indurtdb_h_open(indurtdb_t** out, const char* instance_id,
                    const indurtdb_cfg_t* cfg) {
    if (!out || !instance_id || instance_id[0] == '\0') {
        set_error("invalid argument"); return INDURTDB_ERR_ARG;
    }
    uint32_t mp = cfg ? cfg->max_points : 0;
    uint32_t ms = cfg ? cfg->max_subscribers : 0;
    if (mp == 0) { set_error("max_points must be > 0"); return INDURTDB_ERR_ARG; }

    indurtdb_t* h = inst_alloc();
    if (!h) { set_error("instance slots exhausted"); return INDURTDB_ERR_FULL; }

    int rc = inst_init(h, instance_id, mp, ms);
    if (rc != 0) { inst_free(h); return rc; }
    *out = h;
    return 0;
}

void indurtdb_h_close(indurtdb_t* h) {
    if (!h) return;
    inst_shutdown(h);
    if (h == g_default) g_default = NULL;
    inst_free(h);
}

void indurtdb_h_detach(indurtdb_t* h) {
    if (!h) return;
    if (h->initialized) {
        if (h->shm.os.owner) {
            /* issue #42 评审 P1-2：fork 后子进程继承 os.owner=true 但 owner_pid
             * 仍是父 PID，不得改写存活父进程的段头（否则置 DETACHED 会诱导第三方
             * 接管形成双 owner）。仅本进程确为 owner 时写段头；子进程按非 owner 处理。 */
            if (h->owner_pid == 0 || h->owner_pid == (int32_t)getpid()) {
                irt_header_t* hdr = irt_shm_header(&h->shm);
                if (hdr) {
                    hdr->owner_pid = 0;
                    hdr->flags |= IRT_HDR_FLAG_DETACHED;
                    (void)irt_header_seal(hdr); /* flags 在 CRC 范围内，必须重封 */
                }
            }
            h->shm.os.owner = false;       /* 解除 owner -> unmap 时不 shm_unlink */
        }
        inst_shutdown(h);
    }
    if (h == g_default) g_default = NULL;
    inst_free(h);
}

bool indurtdb_h_is_initialized(const indurtdb_t* h) {
    return h && __atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE);
}

/* ---- 写入 ---- */
int indurtdb_h_write_bool(indurtdb_t* h, uint32_t id, bool value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_bool(&h->pm, id, value), id);
}
int indurtdb_h_write_int32(indurtdb_t* h, uint32_t id, int32_t value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_int32(&h->pm, id, value), id);
}
int indurtdb_h_write_double(indurtdb_t* h, uint32_t id, double value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_double(&h->pm, id, value), id);
}
int indurtdb_h_write_string(indurtdb_t* h, uint32_t id, const char* value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_string(&h->pm, id, value), id);
}
int indurtdb_h_write_bool_ts(indurtdb_t* h, uint32_t id, bool value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_bool_ts(&h->pm, id, value, ts), id);
}
int indurtdb_h_write_int32_ts(indurtdb_t* h, uint32_t id, int32_t value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_int32_ts(&h->pm, id, value, ts), id);
}
int indurtdb_h_write_double_ts(indurtdb_t* h, uint32_t id, double value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_double_ts(&h->pm, id, value, ts), id);
}
int indurtdb_h_write_string_ts(indurtdb_t* h, uint32_t id, const char* value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_string_ts(&h->pm, id, value, ts), id);
}
int indurtdb_h_write_int64(indurtdb_t* h, uint32_t id, int64_t value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_int64(&h->pm, id, value), id);
}
int indurtdb_h_write_uint32(indurtdb_t* h, uint32_t id, uint32_t value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_uint32(&h->pm, id, value), id);
}

/* v3.7 主题A：质量感知写入口（写权威 rtdbd 使用）。
 * value 按 type 解释（与 indurtdb_value_to_double 一致），quality 由调用方计算（含 EURange 量程位）。 */
int indurtdb_h_write_quality_ts(indurtdb_t* h, uint32_t id, uint8_t type,
                                const void* value, uint64_t source_ts_ns, uint8_t quality) {
    ENSURE_H(h);
    return h_write_and_notify(h,
        irt_pm_write_quality_ts(&h->pm, id, type, value, source_ts_ns, quality), id);
}

int indurtdb_h_write_float(indurtdb_t* h, uint32_t id, float value) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_float(&h->pm, id, value), id);
}
int indurtdb_h_write_int64_ts(indurtdb_t* h, uint32_t id, int64_t value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_int64_ts(&h->pm, id, value, ts), id);
}
int indurtdb_h_write_uint32_ts(indurtdb_t* h, uint32_t id, uint32_t value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_uint32_ts(&h->pm, id, value, ts), id);
}
int indurtdb_h_write_float_ts(indurtdb_t* h, uint32_t id, float value, uint64_t ts) {
    ENSURE_H(h);
    return h_write_and_notify(h, irt_pm_write_float_ts(&h->pm, id, value, ts), id);
}

/* ---- 读取 ---- */
int indurtdb_h_read_bool(indurtdb_t* h, uint32_t id, bool* value) {
    ENSURE_H(h);
    if (!value) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    *value = pt.value.b;
    return 0;
}
int indurtdb_h_read_int32(indurtdb_t* h, uint32_t id, int32_t* value) {
    ENSURE_H(h);
    if (!value) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    *value = pt.value.i;
    return 0;
}
int indurtdb_h_read_double(indurtdb_t* h, uint32_t id, double* value) {
    ENSURE_H(h);
    if (!value) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    *value = pt.value.d;
    return 0;
}
int indurtdb_h_read_string(indurtdb_t* h, uint32_t id, char* buffer, size_t buffer_size) {
    ENSURE_H(h);
    if (!buffer || buffer_size == 0) { set_error("null or zero-size buffer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    snprintf(buffer, buffer_size, "%s", pt.value.str);
    return 0;
}
int indurtdb_h_read_int64(indurtdb_t* h, uint32_t id, int64_t* value) {
    ENSURE_H(h);
    if (!value) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    *value = pt.value.i64;
    return 0;
}
int indurtdb_h_read_uint32(indurtdb_t* h, uint32_t id, uint32_t* value) {
    ENSURE_H(h);
    if (!value) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    *value = pt.value.u32;
    return 0;
}
int indurtdb_h_read_float(indurtdb_t* h, uint32_t id, float* value) {
    ENSURE_H(h);
    if (!value) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    indurtdb_point_t pt;
    if (irt_pm_read(&h->pm, id, &pt) != 0) { set_error("read failed"); return INDURTDB_ERR_ARG; }
    *value = pt.value.f;
    return 0;
}
int indurtdb_h_read_point(indurtdb_t* h, uint32_t id, indurtdb_point_t* out) {
    ENSURE_H(h);
    if (!out) { set_error("null output pointer"); return INDURTDB_ERR_ARG; }
    return irt_pm_read(&h->pm, id, out);
}
const indurtdb_point_t* indurtdb_h_peek(indurtdb_t* h, uint32_t id) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) {
        set_error("not initialized"); return NULL;
    }
    return irt_pm_peek(&h->pm, id);
}
int indurtdb_h_read_range(indurtdb_t* h, uint32_t start_id, uint16_t count,
                          indurtdb_point_t* out_buf, uint16_t out_cap) {
    ENSURE_H(h);
    if (!out_buf || count == 0) { set_error("invalid argument"); return INDURTDB_ERR_ARG; }
    uint16_t n = (count < out_cap) ? count : out_cap;
    for (uint16_t i = 0; i < n; i++) {
        if (irt_pm_read(&h->pm, start_id + i, &out_buf[i]) != 0) {
            set_error("read failed"); return INDURTDB_ERR_ARG;
        }
    }
    return (int)n;
}
int indurtdb_h_write_range_bool(indurtdb_t* h, uint32_t start_id, const bool* values, uint16_t count) {
    ENSURE_H(h);
    if (!values) { set_error("null values pointer"); return INDURTDB_ERR_ARG; }
    for (uint16_t i = 0; i < count; i++) {
        int rc = h_write_and_notify(h, irt_pm_write_bool(&h->pm, start_id + i, values[i]), start_id + i);
        if (rc != 0) return (int)i;
    }
    return (int)count;
}
int indurtdb_h_write_range_int32(indurtdb_t* h, uint32_t start_id, const int32_t* values, uint16_t count) {
    ENSURE_H(h);
    if (!values) { set_error("null values pointer"); return INDURTDB_ERR_ARG; }
    for (uint16_t i = 0; i < count; i++) {
        int rc = h_write_and_notify(h, irt_pm_write_int32(&h->pm, start_id + i, values[i]), start_id + i);
        if (rc != 0) return (int)i;
    }
    return (int)count;
}
int indurtdb_h_write_range_double(indurtdb_t* h, uint32_t start_id, const double* values, uint16_t count) {
    ENSURE_H(h);
    if (!values) { set_error("null values pointer"); return INDURTDB_ERR_ARG; }
    for (uint16_t i = 0; i < count; i++) {
        int rc = h_write_and_notify(h, irt_pm_write_double(&h->pm, start_id + i, values[i]), start_id + i);
        if (rc != 0) return (int)i;
    }
    return (int)count;
}

/* ---- 订阅 ---- */
int indurtdb_h_subscribe(indurtdb_t* h, uint32_t id, indurtdb_callback_t cb, void* user_data) {
    ENSURE_H(h);
    return irt_sub_subscribe(&h->sub, id, cb, user_data);
}
int indurtdb_h_unsubscribe(indurtdb_t* h, uint32_t id) {
    ENSURE_H(h);
    return irt_sub_unsubscribe(&h->sub, id);
}

/* ---- 配置/心跳 ---- */
int indurtdb_h_load_config(indurtdb_t* h, const char* config_path) {
    ENSURE_H(h);
    if (!config_path) { set_error("null config path"); return INDURTDB_ERR_ARG; }

    irt_point_meta_batch_t batch;
    memset(&batch, 0, sizeof(batch));
    int n = irt_point_config_parse_yaml(config_path, &batch);
    if (n < 0) { set_error("config parse failed"); return INDURTDB_ERR_ARG; }

    indurtdb_point_t* pts = irt_shm_points(&h->shm);
    uint32_t maxp = h->shm.max_points;
    if (!pts || maxp == 0) { irt_point_config_free(&batch); return INDURTDB_ERR_ARG; }
    irt_header_t* hdr = irt_shm_header(&h->shm);
    if (!hdr) { irt_point_config_free(&batch); return INDURTDB_ERR_ARG; }
    int overall_rc = 0;
    for (int i = 0; i < n; ++i) {
        const irt_point_meta_t* pm = &batch.points[i];
        if (pm->id >= maxp) continue;
        /* 上限须取类型集合的最大值，而非 STRING（3）——后者会把
         * int64(4) / uint32(5) / float(6) 全部静默丢弃。 */
        if (pm->type > INDURTDB_TYPE_FLOAT) continue;

        /* v3.7 B3：某字段值无法解析（非数字 / 溢出 / NaN）→ 判为配置非法。
         * 否则 `deadband: abc` 会被当 0 而"看起来合法"，与 fail-fast 目标冲突。 */
        if (pm->bad_value) {
            char cbuf[128];
            snprintf(cbuf, sizeof(cbuf), "config point %u: malformed numeric value",
                     pm->id);
            set_error(cbuf);
            irt_point_config_free(&batch);
            return INDURTDB_ERR_ARG;
        }

        /* 写锁冲突(他人持写锁)或索引忙时有限重试；仍失败则如实上报，
         * 不再静默丢弃该点位（否则 find_by_name 对这些"已配置"点会误报 NOT_FOUND）。 */
        int configured = 0;
        for (int attempt = 0; attempt < IRT_SEQLOCK_MAX_RETRY && !configured; ++attempt) {
            uint64_t seq0 = irt_seqlock_write_begin(&hdr->write_seq);
            if (seq0 & 1ULL) { sched_yield(); continue; }

            indurtdb_point_t* p = &pts[pm->id];
            p->type   = pm->type;
            p->unit   = pm->unit;
            p->access = pm->access;
            p->partition = 0u;   /* v3.9: base 配置固定落分区 0（配置无分区字段，不随句柄默认） */
            strncpy(p->name, pm->name, sizeof(p->name) - 1);
            p->name[sizeof(p->name) - 1] = '\0';

            __atomic_thread_fence(__ATOMIC_RELEASE);
            irt_seqlock_write_end(&hdr->write_seq, seq0);

            /* 注册进本实例的 name→id 索引 (写锁释放后单独取锁, 避免嵌套自锁)。
             * 配置加载的点位固定落分区 0（base 配置无分区概念，不受句柄默认分区影响）。 */
            int irc = irt_index_insert(&h->shm, 0u, p->name, pm->id);
            if (irc == INDURTDB_ERR_FULL) {
                irt_point_config_free(&batch);
                return INDURTDB_ERR_FULL;   /* 索引满，无法继续注册 */
            }
            if (irc == INDURTDB_ERR_BUSY) { sched_yield(); continue; }
            configured = 1;
        }
        if (!configured) overall_rc = INDURTDB_ERR_BUSY;  /* 持续冲突/忙：记录失败而非静默丢弃 */

        /* v3.7 B3：配置声明了点位语义 → 写入元数据区（供启动校验）。
         * 放在点位注册之后：即使注册因忙失败，语义也已尽力写入。 */
        if (pm->has_meta && pm->id < maxp) {
            indurtdb_meta_t m;
            memset(&m, 0, sizeof(m));
            m.eur_min  = pm->eur_min;
            m.eur_max  = pm->eur_max;
            m.deadband = pm->deadband;
            m.flags    = pm->flags;
            if (pm->timeout_ms > 0) {
                irt_meta_set_timeout_ms(&m, pm->timeout_ms);
            }
            if (irt_meta_set(&h->shm, pm->id, &m) != INDURTDB_OK)
                overall_rc = INDURTDB_ERR_BUSY;
        }
    }
    irt_point_config_free(&batch);
    return overall_rc;
}

int indurtdb_h_set_quality(indurtdb_t* h, uint32_t id, uint8_t quality) {
    ENSURE_H(h);
    return irt_pm_set_quality(&h->pm, id, quality);
}
void indurtdb_h_update_heartbeat(indurtdb_t* h) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) return;
    irt_sub_update_heartbeat(&h->sub, (int32_t)getpid());
}

/* ---- 索引 / 元数据 ---- */
int indurtdb_h_find_by_name_in(indurtdb_t* h, uint32_t partition,
                               const char* name, uint32_t* out_id) {
    ENSURE_H(h);
    if (!name || name[0] == '\0' || !out_id) {
        set_error("invalid argument"); return INDURTDB_ERR_ARG;
    }
    /* T2 起索引已是 (partition, name) 复合键；v3.9 由本函数显式传入分区。 */
    int rc = irt_index_lookup(&h->shm, partition, name, out_id);
    if (rc == INDURTDB_ERR_NOT_FOUND) set_error("point name not found");
    else if (rc == INDURTDB_ERR_BUSY) set_error("index busy, retry");
    else if (rc != INDURTDB_OK)       set_error("index lookup failed");
    return rc;
}
/* v3.8 兼容薄封装：按句柄默认分区（初值 0）查找，行为与 v3.8 逐位等价。 */
int indurtdb_h_find_by_name(indurtdb_t* h, const char* name, uint32_t* out_id) {
    return indurtdb_h_find_by_name_in(h, h_default_partition(h), name, out_id);
}
int indurtdb_h_get_meta(indurtdb_t* h, uint32_t id, indurtdb_meta_t* meta) {
    ENSURE_H(h);
    if (!meta) { set_error("null meta"); return INDURTDB_ERR_ARG; }
    int rc = irt_meta_get(&h->shm, id, meta);
    if (rc == INDURTDB_ERR_ARG)       set_error("id out of range");
    else if (rc == INDURTDB_ERR_BUSY) set_error("meta busy, retry");
    else if (rc != INDURTDB_OK)       set_error("meta get failed");
    return rc;
}
int indurtdb_h_set_meta(indurtdb_t* h, uint32_t id, const indurtdb_meta_t* meta) {
    ENSURE_H(h);
    if (!meta) { set_error("null meta"); return INDURTDB_ERR_ARG; }
    /* v3.7 B3：写入前校验语义，堵住非法 meta 的源头。
     * 否则非法 meta 一旦落盘（经 SET_META 或配置），下次启动的
     * indurtdb_validate_config 会判定失败并 fail-fast，导致既有部署无法启动。 */
    uint32_t fld = 0;
    int vrc = indurtdb_validate_point_meta(meta, &fld);
    if (vrc != INDURTDB_CFG_OK) {
        char buf[192];
        snprintf(buf, sizeof(buf), "invalid meta: %s (field=%u)",
                 indurtdb_cfg_error_reason(vrc), (unsigned)fld);
        set_error(buf);
        return INDURTDB_ERR_ARG;
    }
    int rc = irt_meta_set(&h->shm, id, meta);
    if (rc == INDURTDB_ERR_ARG)       set_error("id out of range");
    else if (rc == INDURTDB_ERR_BUSY) set_error("meta busy, retry");
    else if (rc != INDURTDB_OK)       set_error("meta set failed");
    return rc;
}

/* ---- v3.6 管控写通道：点位 CRUD（运行时注册表增删改名） ---- */

/* v3.7 B4：追加一条运行时变更记录。未启用 delta 时是 no-op（热路径无开销）。
 * 定义必须在三个 CRUD 之前（C 要求先声明后使用）。 */
static void delta_log(indurtdb_t* h, uint16_t op, uint32_t id,
                      uint8_t type, uint8_t access, const char* name)
{
    if (!h || h->delta_fd < 0) return;
    irt_delta_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.magic    = IRT_DELTA_MAGIC;
    rec.version  = IRT_DELTA_VERSION;
    rec.op       = op;
    rec.point_id = id;
    rec.type     = type;
    rec.access   = access;
    if (name) {
        strncpy(rec.name, name, sizeof(rec.name) - 1);
        rec.name[sizeof(rec.name) - 1] = '\0';
    }
    /* 不得丢弃返回值：磁盘满 / fsync 失败时若静默忽略，CRUD 会返回 OK 而变更
     * 永久丢失 —— 与 B4「配置持久化」的语义承诺直接冲突。
     * 更严重的是：一次短写会在文件尾留下残片，此后追加的所有记录在回放时都
     * 不可达（回放遇残片即停），即一次瞬时错误会静默截断整个 delta 日志。
     * 故记录到 last_error，供调用方（rtdbd 会写运行日志）观测。 */
    if (irt_delta_append(h->delta_fd, &rec) != 0) {
        set_error("delta append failed (persistence lost)");
    }
}

/* 在指定槽写入点位静态属性（不触索引）。调用方须持写锁。
 * v3.9: 必须一并写入 p->partition —— 否则复用的空槽会继承前一个占用者的分区，
 * 使 (partition, name) 索引键与点位属性不一致（见 T4 实施记录）。 */
static int h_point_register(irt_shm_t* shm, uint32_t partition, uint32_t id,
                           const char* name, int type, int access)
{
    indurtdb_point_t* p = &irt_shm_points(shm)[id];
    p->type   = (uint8_t)type;
    p->access = (uint8_t)access;
    p->unit   = 0;
    p->partition = partition;             /* v3.9: 分区创建时固定 */
    p->quality = INDURTDB_QUALITY_GOOD;   /* 0: 新点初始 Good */
    memset(&p->value, 0, sizeof(p->value));
    strncpy(p->name, name, sizeof(p->name) - 1);
    p->name[sizeof(p->name) - 1] = '\0';
    return 0;
}

/* v3.9: 设置本句柄默认分区（名称域非显式调用的落点）。任意 uint32 值合法（Q8 无分区表）。 */
int indurtdb_h_set_partition(indurtdb_t* h, uint32_t partition)
{
    ENSURE_H(h);
    h->default_partition = partition;
    return INDURTDB_OK;
}

int indurtdb_h_create_point_in(indurtdb_t* h, uint32_t partition, uint32_t id,
                               const char* name, int type, int access)
{
    ENSURE_H(h);
    if (!name || name[0] == '\0') { set_error("empty name"); return INDURTDB_ERR_ARG; }
    if (type < 0 || type > INDURTDB_TYPE_FLOAT) { set_error("bad type"); return INDURTDB_ERR_ARG; }
    if (access != INDURTDB_ACCESS_READ_ONLY && access != INDURTDB_ACCESS_READ_WRITE)
        { set_error("bad access (1=read-only,3=read-write)"); return INDURTDB_ERR_ARG; }
    if (id >= h->shm.max_points) { set_error("id out of range"); return INDURTDB_ERR_ARG; }

    /* 同名已注册到本分区内的其他 id → 拒绝（重名域限于 (partition, name)；
     * 同一名字可同时存在于不同分区）。管理面低并发，锁外探测可接受。 */
    uint32_t exist = 0;
    if (irt_index_lookup(&h->shm, partition, name, &exist) == 0 && exist != id) {
        set_error("name already exists"); return INDURTDB_ERR_ARG;
    }

    irt_header_t* hdr = irt_shm_header(&h->shm);
    if (!hdr) return INDURTDB_ERR_ARG;

    for (int attempt = 0; attempt < IRT_SEQLOCK_MAX_RETRY; ++attempt) {
        uint64_t seq0 = irt_seqlock_write_begin(&hdr->write_seq);
        if (seq0 & 1ULL) { sched_yield(); continue; }
        indurtdb_point_t* p = &irt_shm_points(&h->shm)[id];
        if (p->name[0] != '\0') {            /* 槽已占用 */
            irt_seqlock_write_end(&hdr->write_seq, seq0);
            set_error("point id already registered"); return INDURTDB_ERR_FULL;
        }
        h_point_register(&h->shm, partition, id, name, type, access);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        irt_seqlock_write_end(&hdr->write_seq, seq0);

        /* 索引插入锁释放后单独取锁（与 load_config 同模式，避免嵌套自锁）。
         * 注：调用方须为低并发/单线程（rtdbd 串行 poll 循环）；此间存在短暂窗口——
         * 点已 name 注册（LIST/GET 可见）但尚在索引中（FIND_BY_NAME 暂不可见），
         * 单线程下无并发可观察到该中间态，故无害。 */
        int irc = irt_index_insert(&h->shm, partition, name, id);
        if (irc == 0) {
            delta_log(h, IRT_DELTA_OP_CREATE, id, (uint8_t)type, (uint8_t)access, name);
        } else {                               /* 索引插入失败：回滚注册，避免孤儿点 */
            for (int a2 = 0; a2 < IRT_SEQLOCK_MAX_RETRY; ++a2) {
                uint64_t s2 = irt_seqlock_write_begin(&hdr->write_seq);
                if (s2 & 1ULL) { sched_yield(); continue; }
                irt_shm_points(&h->shm)[id].name[0] = '\0';
                irt_seqlock_write_end(&hdr->write_seq, s2);
                break;
            }
            set_error(irc == INDURTDB_ERR_FULL ? "index full" : "index busy");
            return irc;
        }
        return irc;
    }
    set_error("busy, retry"); return INDURTDB_ERR_BUSY;
}
/* v3.8 兼容薄封装：按句柄默认分区（初值 0）注册。 */
int indurtdb_h_create_point(indurtdb_t* h, uint32_t id, const char* name, int type, int access) {
    return indurtdb_h_create_point_in(h, h_default_partition(h), id, name, type, access);
}

/* v3.7 B4：启用 delta 日志（追加写）。path 为 NULL / 打开失败 → 保持未启用。
 * 默认不启用：既有部署的重启语义完全不变（运行时点位仍"重启即丢"）。 */
int indurtdb_h_enable_delta(indurtdb_t* h, const char* path)
{
    ENSURE_H(h);
    if (!path) { set_error("null delta path"); return INDURTDB_ERR_ARG; }
    if (h->delta_fd >= 0) { close(h->delta_fd); h->delta_fd = -1; }
    int fd = irt_delta_open_append(path);
    if (fd < 0) { set_error("cannot open delta file"); return INDURTDB_ERR_ARG; }
    h->delta_fd = fd;
    return INDURTDB_OK;
}

int indurtdb_h_delete_point_in(indurtdb_t* h, uint32_t partition, uint32_t id)
{
    ENSURE_H(h);
    if (id >= h->shm.max_points) { set_error("id out of range"); return INDURTDB_ERR_ARG; }
    irt_header_t* hdr = irt_shm_header(&h->shm);
    if (!hdr) return INDURTDB_ERR_ARG;

    for (int attempt = 0; attempt < IRT_SEQLOCK_MAX_RETRY; ++attempt) {
        uint64_t seq0 = irt_seqlock_write_begin(&hdr->write_seq);
        if (seq0 & 1ULL) { sched_yield(); continue; }
        indurtdb_point_t* p = &irt_shm_points(&h->shm)[id];
        if (p->name[0] == '\0') {
            irt_seqlock_write_end(&hdr->write_seq, seq0);
            set_error("point not found"); return INDURTDB_ERR_NOT_FOUND;
        }
        /* 分区创建后固定：形参分区与点位分区不符 → 视作未找到，且不改动任何状态。 */
        if (p->partition != partition) {
            irt_seqlock_write_end(&hdr->write_seq, seq0);
            set_error("point not found in partition"); return INDURTDB_ERR_NOT_FOUND;
        }
        char old[64];
        memcpy(old, p->name, sizeof(old));
        uint32_t ppart = p->partition;
        /* 顺序要紧: remove_locked 用「槽指向点位的 name」判等，故必须**先**注销
         * （此时 p->name 仍是旧名）**再**清名。反序会让注销静默失败，留下永不
         * 释放的索引槽且 index_count 虚高，最终使后续 insert 提前返回 FULL
         * （回归用例: tests/unit/test_c_api_v2.cpp ApiV2.DeleteReleasesIndexSlot）。 */
        irt_index_remove_locked(&h->shm, ppart, old);
        p->name[0] = '\0';                      /* 后标记空闲 */
        irt_seqlock_write_end(&hdr->write_seq, seq0);
        delta_log(h, IRT_DELTA_OP_DELETE, id, 0, 0, NULL);
        return INDURTDB_OK;
    }
    set_error("busy, retry"); return INDURTDB_ERR_BUSY;
}
/* v3.8 兼容薄封装：按句柄默认分区（初值 0）删除。 */
int indurtdb_h_delete_point(indurtdb_t* h, uint32_t id) {
    return indurtdb_h_delete_point_in(h, h_default_partition(h), id);
}

int indurtdb_h_rename_point_in(indurtdb_t* h, uint32_t partition, uint32_t id, const char* name)
{
    ENSURE_H(h);
    if (!name || name[0] == '\0') { set_error("empty name"); return INDURTDB_ERR_ARG; }
    if (id >= h->shm.max_points) { set_error("id out of range"); return INDURTDB_ERR_ARG; }

    /* 重名检查限于本分区：同名可存在于其他分区。 */
    uint32_t exist = 0;
    if (irt_index_lookup(&h->shm, partition, name, &exist) == 0 && exist != id) {
        set_error("name already exists"); return INDURTDB_ERR_ARG;
    }

    irt_header_t* hdr = irt_shm_header(&h->shm);
    if (!hdr) return INDURTDB_ERR_ARG;

    for (int attempt = 0; attempt < IRT_SEQLOCK_MAX_RETRY; ++attempt) {
        uint64_t seq0 = irt_seqlock_write_begin(&hdr->write_seq);
        if (seq0 & 1ULL) { sched_yield(); continue; }
        indurtdb_point_t* p = &irt_shm_points(&h->shm)[id];
        /* 点位不存在，或其分区与形参不符（分区不可移动）→ NOT_FOUND */
        if (p->name[0] == '\0' || p->partition != partition) {
            irt_seqlock_write_end(&hdr->write_seq, seq0);
            set_error("point not found"); return INDURTDB_ERR_NOT_FOUND;
        }
        if (strncmp(p->name, name, sizeof(p->name)) == 0) {  /* 同名(同 id) 幂等 */
            irt_seqlock_write_end(&hdr->write_seq, seq0);
            return INDURTDB_OK;
        }
        /* 先更新索引（新名插入、旧名删除），再改点位名，全程持锁 → 原子。
         * 分区取形参（已与 p->partition 相等）：改名不换分区。 */
        int irc = irt_index_insert_locked(&h->shm, partition, name, id);
        if (irc != 0) {
            irt_seqlock_write_end(&hdr->write_seq, seq0);
            set_error("index full"); return INDURTDB_ERR_FULL;
        }
        irt_index_remove_locked(&h->shm, partition, p->name);
        strncpy(p->name, name, sizeof(p->name) - 1);
        p->name[sizeof(p->name) - 1] = '\0';
        irt_seqlock_write_end(&hdr->write_seq, seq0);
        delta_log(h, IRT_DELTA_OP_RENAME, id, p->type, p->access, name);
        return INDURTDB_OK;
    }
    set_error("busy, retry"); return INDURTDB_ERR_BUSY;
}
/* v3.8 兼容薄封装：按句柄默认分区（初值 0）改名。 */
int indurtdb_h_rename_point(indurtdb_t* h, uint32_t id, const char* name) {
    return indurtdb_h_rename_point_in(h, h_default_partition(h), id, name);
}

/* v3.7 B4：delta 回放 —— 把历史运行时变更重新施加到点位表。
 * 回放中的失败（如 base 已删该点、索引满）只 WARN 式跳过，不致命：
 * delta 是"尽力恢复"的增量，不应让一次坏记录导致整个实例起不来。 */
static int delta_apply(const irt_delta_rec_t* rec, void* ctx)
{
    indurtdb_t* h = (indurtdb_t*)ctx;
    if (!h) return -1;

    switch (rec->op) {
    case IRT_DELTA_OP_CREATE:
        /* delta 记录无 partition 字段（不属 T4 范围），回放固定落分区 0，
         * 与写入端默认分区一致；用显式 _in(0) 以免受句柄默认分区影响。 */
        if (indurtdb_h_create_point_in(h, 0u, rec->point_id, rec->name,
                                       rec->type, rec->access) == INDURTDB_ERR_FULL)
            return 0;
        return 0;
    case IRT_DELTA_OP_DELETE:
        (void)indurtdb_h_delete_point_in(h, 0u, rec->point_id);   /* 不存在则忽略 */
        return 0;
    case IRT_DELTA_OP_RENAME:
        (void)indurtdb_h_rename_point_in(h, 0u, rec->point_id, rec->name);
        return 0;
    default:
        return -1;
    }
}

int indurtdb_h_delta_replay(indurtdb_t* h, const char* path)
{
    ENSURE_H(h);
    if (!path) { set_error("null delta path"); return INDURTDB_ERR_ARG; }

    /* 回放期间**必须**抑制记录追加。
     * delta_apply 走的是真实 CRUD，成功后照常 delta_log()；若此时 delta 已启用，
     * 就会把记录追加进"正在被读取的同一个文件" —— 回放随即读到自己刚写的记录，
     * 无限循环并持续 fsync 打满磁盘（实测 10 秒 4.7MB 后挂死）。
     * 故先把 delta_fd 摘下并置 -1，回放结束再恢复。 */
    int saved_fd = h->delta_fd;
    h->delta_fd = -1;

    int n = irt_delta_replay(path, delta_apply, h);

    h->delta_fd = saved_fd;
    if (n < 0) { set_error("delta replay failed"); return INDURTDB_ERR_ARG; }
    return n;   /* 已应用记录数 */
}

/* ---- 校验/统计 ---- */
int indurtdb_h_check_timeouts(indurtdb_t* h, uint64_t timeout_ns) {
    ENSURE_H(h);
    return irt_pm_check_timeouts(&h->pm, timeout_ns);
}
uint64_t indurtdb_h_get_write_count(indurtdb_t* h) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) return 0;
    return irt_pm_write_count(&h->pm);
}
uint64_t indurtdb_h_get_timeout_count(indurtdb_t* h) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) return 0;
    return irt_pm_timeout_count(&h->pm);
}
uint64_t indurtdb_h_get_scan_skipped(indurtdb_t* h) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) return 0;
    irt_header_t* hdr = irt_shm_header(&h->shm);
    return hdr ? __atomic_load_n(&hdr->scan_skipped, __ATOMIC_RELAXED) : 0;
}
int indurtdb_h_self_check(indurtdb_t* h) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) {
        set_error("self_check: instance not initialized");
        return INDURTDB_HEALTH_UNHEALTHY;
    }
    irt_header_t* hdr = irt_shm_header(&h->shm);
    if (!hdr) {
        set_error("self_check: shm header unavailable");
        return INDURTDB_HEALTH_UNHEALTHY;
    }
    /* 纯读校验：magic / version 不匹配一律 UNHEALTHY（绝不按新布局解释旧段）。 */
    if (__atomic_load_n(&hdr->magic, __ATOMIC_RELAXED) != IRT_MAGIC) {
        set_error("self_check: bad magic");
        return INDURTDB_HEALTH_UNHEALTHY;
    }
    if (__atomic_load_n(&hdr->version, __ATOMIC_RELAXED) != IRT_SHM_VERSION) {
        set_error("self_check: shm version mismatch");
        return INDURTDB_HEALTH_UNHEALTHY;
    }
    return INDURTDB_HEALTH_OK;
}
int indurtdb_self_check(void) {
    return indurtdb_h_self_check(g_default);
}

/* ==== v3.7 主题B B3：配置校验（纯函数 + 遍历，不改写任何状态） ==== */

/* 元数据 flags 已知位掩码（主题A 定义的三个位 + v3.10 timeout） */
#define IRT_META_FLAG_KNOWN                                             \
    ((uint32_t)(INDURTDB_META_FLAG_EUR | INDURTDB_META_FLAG_DEADBAND | \
                INDURTDB_META_FLAG_DEADBAND_PCT | INDURTDB_META_FLAG_TIMEOUT))

int indurtdb_validate_point_meta(const indurtdb_meta_t* m, uint32_t* err_field)
{
    if (err_field) *err_field = INDURTDB_CFG_FLD_NONE;
    if (!m) return INDURTDB_CFG_ERR_NULL;

    /* flags 只允许已知位（拼写错误/未来位误用在此拦下） */
    if (m->flags & ~IRT_META_FLAG_KNOWN) {
        if (err_field) *err_field = INDURTDB_CFG_FLD_FLAGS;
        return INDURTDB_CFG_ERR_FLAGS;
    }

    /* 注：刻意**不**要求「置了百分比死区就必须启用量程」。
     * 百分比死区只是借用 eur_min/eur_max 作为跨度基准（阈值 = deadband% × span），
     * 与「是否在 quality 上置量程位」是正交的两件事，二者不应互相强制。
     * span <= 0 时阈值退化为 0（永不触发），属可观测的静默失效，用
     * indurtdb_meta_pct_without_range() 给出提示而非致命拒绝。 */

    /* 启用量程时上下限必须有序（NaN 亦非法：NaN 的任何比较都返回 false，会绕过校验） */
    if (m->flags & INDURTDB_META_FLAG_EUR) {
        if (!isfinite(m->eur_min) || !isfinite(m->eur_max) || !(m->eur_min < m->eur_max)) {
            if (err_field) *err_field = (m->eur_min >= m->eur_max)
                                          ? INDURTDB_CFG_FLD_EUR_MIN
                                          : INDURTDB_CFG_FLD_EUR_MAX;
            return INDURTDB_CFG_ERR_EUR_RANGE;
        }
    }

    /* 死区阈值非负（用 !(x >= 0) 而非 x < 0，使 NaN 一并被拒） */
    if (!(m->deadband >= 0.0f)) {
        if (err_field) *err_field = INDURTDB_CFG_FLD_DEADBAND;
        return INDURTDB_CFG_ERR_DEADBAND;
    }

    /* 百分比死区限定 [0,100]（同样用 !(x <= 100) 拒 NaN） */
    if ((m->flags & INDURTDB_META_FLAG_DEADBAND_PCT) && !(m->deadband <= 100.0f)) {
        if (err_field) *err_field = INDURTDB_CFG_FLD_DEADBAND;
        return INDURTDB_CFG_ERR_DEADBAND_PCT;
    }

    /* v3.10: per-point timeout 校验
     * - flag 置位 ⇔ timeout_ms > 0（二者必须一致）
     * - reserved[4..7] 必须为 0 */
    if (m->flags & INDURTDB_META_FLAG_TIMEOUT) {
        uint32_t timeout_ms = 0;
        memcpy(&timeout_ms, m->reserved, sizeof(timeout_ms));
        if (timeout_ms == 0) {
            if (err_field) *err_field = INDURTDB_CFG_FLD_FLAGS;
            return INDURTDB_CFG_ERR_FLAGS;
        }
    } else {
        uint32_t timeout_ms = 0;
        memcpy(&timeout_ms, m->reserved, sizeof(timeout_ms));
        if (timeout_ms != 0) {
            if (err_field) *err_field = INDURTDB_CFG_FLD_FLAGS;
            return INDURTDB_CFG_ERR_FLAGS;
        }
    }
    if (m->reserved[4] != 0 || m->reserved[5] != 0 ||
        m->reserved[6] != 0 || m->reserved[7] != 0) {
        if (err_field) *err_field = INDURTDB_CFG_FLD_FLAGS;
        return INDURTDB_CFG_ERR_FLAGS;
    }

    return INDURTDB_CFG_OK;
}

const char* indurtdb_cfg_error_reason(int err_code)
{
    switch (err_code) {
    case INDURTDB_CFG_OK:               return "ok";
    case INDURTDB_CFG_ERR_NULL:         return "meta pointer is NULL";
    case INDURTDB_CFG_ERR_EUR_RANGE:    return "EUR enabled but eur_min >= eur_max";
    case INDURTDB_CFG_ERR_DEADBAND:     return "deadband is negative";
    case INDURTDB_CFG_ERR_DEADBAND_PCT: return "percent deadband not in [0,100]";
    case INDURTDB_CFG_ERR_FLAGS:        return "meta flags contains unknown bits";
    case INDURTDB_CFG_ERR_TYPE:         return "point type out of range";
    case INDURTDB_CFG_ERR_NAME:         return "point name is empty";
    case INDURTDB_CFG_ERR_ACCESS:       return "point access is neither read-only nor read-write";
    default:                            return "unknown validation error";
    }
}

bool indurtdb_meta_pct_without_range(const indurtdb_meta_t* m)
{
    if (!m) return false;
    if (!(m->flags & INDURTDB_META_FLAG_DEADBAND_PCT)) return false;
    /* 跨度来自 eur_min/eur_max，与是否置 EUR 位无关（EUR 位只管 quality 量程位）。
     * 跨度 <= 0 时百分比阈值退化为 0，死区永不触发 —— 静默失效，值得提示。 */
    return !(m->eur_max > m->eur_min);
}

int indurtdb_validate_config(uint32_t* bad_id, uint32_t* err_field,
                             const char** err_reason)
{
    if (bad_id)     *bad_id     = 0;
    if (err_field)  *err_field  = INDURTDB_CFG_FLD_NONE;
    if (err_reason) *err_reason = indurtdb_cfg_error_reason(INDURTDB_CFG_OK);

    if (!g_default || !__atomic_load_n(&g_default->initialized, __ATOMIC_ACQUIRE)) {
        if (err_reason) *err_reason = indurtdb_cfg_error_reason(INDURTDB_CFG_ERR_NULL);
        return INDURTDB_CFG_ERR_NULL;
    }
    irt_header_t* hdr = irt_shm_header(&g_default->shm);
    if (!hdr) {
        if (err_reason) *err_reason = "shm header unavailable";
        return INDURTDB_CFG_ERR_NULL;
    }
    uint32_t max_points = __atomic_load_n(&hdr->max_points, __ATOMIC_RELAXED);

    for (uint32_t id = 0; id < max_points; ++id) {
        indurtdb_point_t pt;
        /* 用 _h_ 变体：v1 已标注弃用，库内部不得使用自身弃用接口 */
        if (indurtdb_h_read_point(g_default, id, &pt) != 0) continue;  /* 未注册 */
        if (pt.name[0] == '\0') continue;                /* 空名视为未注册 */

        int rc = INDURTDB_CFG_OK;
        if (pt.type > INDURTDB_TYPE_FLOAT) {
            rc = INDURTDB_CFG_ERR_TYPE;
            if (err_field) *err_field = INDURTDB_CFG_FLD_TYPE;
        } else if (pt.access != INDURTDB_ACCESS_READ_ONLY &&
                   pt.access != INDURTDB_ACCESS_READ_WRITE) {
            rc = INDURTDB_CFG_ERR_ACCESS;
            if (err_field) *err_field = INDURTDB_CFG_FLD_ACCESS;
        } else {
            indurtdb_meta_t m;
            memset(&m, 0, sizeof(m));
            (void)indurtdb_h_get_meta(g_default, id, &m);
            rc = indurtdb_validate_point_meta(&m, err_field);
        }

        if (rc != INDURTDB_CFG_OK) {
            if (bad_id)     *bad_id     = id;
            if (err_reason) *err_reason = indurtdb_cfg_error_reason(rc);
            return rc;
        }
    }
    return INDURTDB_CFG_OK;
}

int indurtdb_h_validate_id(indurtdb_t* h, uint32_t id) {
    if (!h || !__atomic_load_n(&h->initialized, __ATOMIC_ACQUIRE)) return 0;
    return irt_pm_validate_id(&h->pm, id) ? 1 : 0;
}

/* ============ API v1 (默认句柄 g_default 的薄封装, 行为不变) ============ */

int indurtdb_initialize(const char* instance_id,
                        uint32_t max_points, uint32_t max_subscribers) {
    /* fork 后子进程自动重置 (沿用 v3.1 的 owner 检测逻辑) */
    if (g_default && __atomic_load_n(&g_default->initialized, __ATOMIC_ACQUIRE)) {
        if (g_default->owner_pid != 0
            && g_default->owner_pid != (int32_t)getpid()) {
            g_default->shm.os.owner = false;
            inst_shutdown(g_default);
        } else {
            set_error("already initialized");
            return INDURTDB_ERR_ARG;
        }
    }
    if (!g_default) {
        g_default = inst_alloc();
        if (!g_default) { set_error("instance slots exhausted"); return INDURTDB_ERR_FULL; }
    }
    int rc = inst_init(g_default, instance_id, max_points, max_subscribers);
    if (rc != 0) { inst_free(g_default); g_default = NULL; }
    return rc;
}

void indurtdb_shutdown(void) {
    if (!g_default) return;
    indurtdb_h_close(g_default);   /* 内部会复位 g_default */
}

/* v3.7 B3：脱离但**保留共享内存段**（不 shm_unlink）。
 * 供 rtdbd fail-fast 退出等「放弃接管但保留数据」场景使用：
 * owner 关闭时默认会 unlink 段（POSIX 语义），若配置校验失败就把段删掉，
 * 会连带销毁运行时注册的点位与已写入的值——对工业 RTDB 不可接受。 */
void indurtdb_detach(void) {
    if (!g_default) return;
    indurtdb_h_detach(g_default);
}

bool indurtdb_is_initialized(void) {
    return indurtdb_h_is_initialized(g_default);
}

int indurtdb_write_bool(uint32_t id, bool value) {
    return v1_int(indurtdb_h_write_bool(g_default, id, value));
}
int indurtdb_write_int32(uint32_t id, int32_t value) {
    return v1_int(indurtdb_h_write_int32(g_default, id, value));
}
int indurtdb_write_double(uint32_t id, double value) {
    return v1_int(indurtdb_h_write_double(g_default, id, value));
}
int indurtdb_write_string(uint32_t id, const char* value) {
    return v1_int(indurtdb_h_write_string(g_default, id, value));
}
int indurtdb_write_int64(uint32_t id, int64_t value) {
    return v1_int(indurtdb_h_write_int64(g_default, id, value));
}
int indurtdb_write_uint32(uint32_t id, uint32_t value) {
    return v1_int(indurtdb_h_write_uint32(g_default, id, value));
}
int indurtdb_write_float(uint32_t id, float value) {
    return v1_int(indurtdb_h_write_float(g_default, id, value));
}
int indurtdb_write_bool_ts(uint32_t id, bool value, uint64_t ts) {
    return v1_int(indurtdb_h_write_bool_ts(g_default, id, value, ts));
}
int indurtdb_write_int32_ts(uint32_t id, int32_t value, uint64_t ts) {
    return v1_int(indurtdb_h_write_int32_ts(g_default, id, value, ts));
}
int indurtdb_write_double_ts(uint32_t id, double value, uint64_t ts) {
    return v1_int(indurtdb_h_write_double_ts(g_default, id, value, ts));
}
int indurtdb_write_string_ts(uint32_t id, const char* value, uint64_t ts) {
    return v1_int(indurtdb_h_write_string_ts(g_default, id, value, ts));
}
int indurtdb_write_int64_ts(uint32_t id, int64_t value, uint64_t ts) {
    return v1_int(indurtdb_h_write_int64_ts(g_default, id, value, ts));
}
int indurtdb_write_uint32_ts(uint32_t id, uint32_t value, uint64_t ts) {
    return v1_int(indurtdb_h_write_uint32_ts(g_default, id, value, ts));
}
int indurtdb_write_float_ts(uint32_t id, float value, uint64_t ts) {
    return v1_int(indurtdb_h_write_float_ts(g_default, id, value, ts));
}

/* v3.7 主题A：质量感知写入口（写权威 rtdbd 使用）v1 全局封装 */
int indurtdb_write_quality_ts(uint32_t id, uint8_t type, const void* value,
                              uint64_t source_ts_ns, uint8_t quality) {
    return v1_int(indurtdb_h_write_quality_ts(g_default, id, type, value, source_ts_ns, quality));
}
int indurtdb_read_bool(uint32_t id, bool* value) {
    return v1_int(indurtdb_h_read_bool(g_default, id, value));
}
int indurtdb_read_int32(uint32_t id, int32_t* value) {
    return v1_int(indurtdb_h_read_int32(g_default, id, value));
}
int indurtdb_read_double(uint32_t id, double* value) {
    return v1_int(indurtdb_h_read_double(g_default, id, value));
}
int indurtdb_read_string(uint32_t id, char* buffer, size_t buffer_size) {
    return v1_int(indurtdb_h_read_string(g_default, id, buffer, buffer_size));
}
int indurtdb_read_int64(uint32_t id, int64_t* value) {
    return v1_int(indurtdb_h_read_int64(g_default, id, value));
}
int indurtdb_read_uint32(uint32_t id, uint32_t* value) {
    return v1_int(indurtdb_h_read_uint32(g_default, id, value));
}
int indurtdb_read_float(uint32_t id, float* value) {
    return v1_int(indurtdb_h_read_float(g_default, id, value));
}
int indurtdb_read_point(uint32_t id, indurtdb_point_t* out) {
    return v1_int(indurtdb_h_read_point(g_default, id, out));
}
const indurtdb_point_t* indurtdb_peek(uint32_t id) {
    return indurtdb_h_peek(g_default, id);   /* 未初始化返回 NULL, 与 v1 一致 */
}
int indurtdb_read_range(uint32_t start_id, uint16_t count,
                        indurtdb_point_t* out_buf, uint16_t out_cap) {
    return v1_int(indurtdb_h_read_range(g_default, start_id, count, out_buf, out_cap));
}
int indurtdb_write_range_bool(uint32_t start_id, const bool* values, uint16_t count) {
    return v1_int(indurtdb_h_write_range_bool(g_default, start_id, values, count));
}
int indurtdb_write_range_int32(uint32_t start_id, const int32_t* values, uint16_t count) {
    return v1_int(indurtdb_h_write_range_int32(g_default, start_id, values, count));
}
int indurtdb_write_range_double(uint32_t start_id, const double* values, uint16_t count) {
    return v1_int(indurtdb_h_write_range_double(g_default, start_id, values, count));
}
int indurtdb_subscribe(uint32_t id, indurtdb_callback_t cb, void* user_data) {
    return v1_int(indurtdb_h_subscribe(g_default, id, cb, user_data));
}
int indurtdb_unsubscribe(uint32_t id) {
    return v1_int(indurtdb_h_unsubscribe(g_default, id));
}
int indurtdb_load_config(const char* config_path) {
    return v1_int(indurtdb_h_load_config(g_default, config_path));
}
int indurtdb_set_quality(uint32_t id, uint8_t quality) {
    return v1_int(indurtdb_h_set_quality(g_default, id, quality));
}
void indurtdb_update_heartbeat(void) {
    indurtdb_h_update_heartbeat(g_default);
}
int indurtdb_find_by_name(const char* name, uint32_t* out_id) {
    return v1_int(indurtdb_h_find_by_name(g_default, name, out_id));
}
int indurtdb_get_meta(uint32_t id, indurtdb_meta_t* meta) {
    return v1_int(indurtdb_h_get_meta(g_default, id, meta));
}
int indurtdb_set_meta(uint32_t id, const indurtdb_meta_t* meta) {
    return v1_int(indurtdb_h_set_meta(g_default, id, meta));
}
int indurtdb_create_point(uint32_t id, const char* name, int type, int access) {
    return v1_int(indurtdb_h_create_point(g_default, id, name, type, access));
}
int indurtdb_enable_delta(const char* path) {
    return v1_int(indurtdb_h_enable_delta(g_default, path));
}
int indurtdb_delete_point(uint32_t id) {
    return v1_int(indurtdb_h_delete_point(g_default, id));
}
int indurtdb_delta_replay(const char* path) {
    return v1_int(indurtdb_h_delta_replay(g_default, path));
}
int indurtdb_rename_point(uint32_t id, const char* name) {
    return v1_int(indurtdb_h_rename_point(g_default, id, name));
}
int indurtdb_check_timeouts(uint64_t timeout_ns) {
    return v1_int(indurtdb_h_check_timeouts(g_default, timeout_ns));
}
uint64_t indurtdb_get_write_count(void) {
    return indurtdb_h_get_write_count(g_default);   /* 未初始化返回 0, 与 v1 一致 */
}
uint64_t indurtdb_get_timeout_count(void) {
    return indurtdb_h_get_timeout_count(g_default);
}
uint64_t indurtdb_get_scan_skipped(void) {
    return indurtdb_h_get_scan_skipped(g_default);
}
int indurtdb_validate_id(uint32_t id) {
    return v1_int(indurtdb_h_validate_id(g_default, id));
}
const char* indurtdb_get_last_error(void) {
    return g_last_error;
}

/* ==== v3.4 T6: 质量语义与 OPC UA 映射（纯函数，无状态） ====
 * 映射表参考 OPC UA Part 4 的 StatusCode；base 码决定 severity + 子状态，
 * limit 位映射到 StatusCode 保留位(bit28-29)——远离 severity(bit30-31)，且避开
 * OPC UA 已定义位(bit24 StructureChanged / bit25 SemanticsChanged)，不污染 severity 与
 * code(bit0-15)。未知 StatusCode 回退为 BAD。映射表可按现场需求调整。 */
static const struct {
    uint8_t  base;
    uint32_t sc;
} k_quality_to_sc[] = {
    { INDURTDB_QUALITY_GOOD,           0x00000000u }, /* Good */
    { INDURTDB_QUALITY_BAD,            0x80000000u }, /* Bad */
    { INDURTDB_QUALITY_TIMEOUT,        0x408F0000u }, /* Uncertain_SensorNotAccurate */
    { INDURTDB_QUALITY_SUBSTITUTED,    0x00D90000u }, /* Good_LocalOverride */
    { INDURTDB_QUALITY_UNCERTAIN,      0x40000000u }, /* Uncertain */
    { INDURTDB_QUALITY_NOT_INITIALIZED,0x408D0000u }, /* Uncertain_InitialValue */
    { INDURTDB_QUALITY_OUT_OF_SERVICE, 0x808D0000u }, /* Bad_OutOfService */
    { INDURTDB_QUALITY_COMM_FAILURE,   0x80870000u }, /* Bad_NoCommunication */
    { INDURTDB_QUALITY_SENSOR_FAILURE, 0x808A0000u }, /* Bad_SensorFailure */
    { INDURTDB_QUALITY_LAST_KNOWN,     0x40900000u }, /* Uncertain_LastUsableValue */
    { INDURTDB_QUALITY_CONFIG_ERROR,   0x80A10000u }, /* Bad_ConfigurationError */
};

uint32_t indurtdb_quality_to_status_code(uint8_t quality) {
    uint8_t  base  = INDURTDB_QUALITY_BASE(quality);
    uint8_t  limit = INDURTDB_QUALITY_LIMIT(quality);
    uint32_t sc    = 0x80000000u; /* 默认 Bad */
    for (size_t i = 0; i < sizeof(k_quality_to_sc) / sizeof(k_quality_to_sc[0]); i++) {
        if (k_quality_to_sc[i].base == base) { sc = k_quality_to_sc[i].sc; break; }
    }
    /* 量程位放进 StatusCode 保留位(bit28-29)，与 severity(bit30-31)/code(bit0-15) 正交 */
    sc |= ((uint32_t)limit & 0x3u) << 28;
    return sc;
}

uint8_t indurtdb_status_code_to_quality(uint32_t status_code) {
    uint8_t  limit = (uint8_t)((status_code >> 28) & 0x3u);
    uint32_t raw   = status_code & ~((uint32_t)0x3u << 28);  /* 抹去我们的 limit 位(bit28-29) */
    uint8_t  base  = INDURTDB_QUALITY_BAD;                    /* 默认 Bad */
    for (size_t i = 0; i < sizeof(k_quality_to_sc) / sizeof(k_quality_to_sc[0]); i++) {
        if (k_quality_to_sc[i].sc == raw) { base = k_quality_to_sc[i].base; break; }
    }
    return INDURTDB_QUALITY_MAKE(base, limit);
}

bool indurtdb_quality_is_usable(uint8_t quality) {
    return INDURTDB_QUALITY_BASE(quality) == INDURTDB_QUALITY_GOOD;
}
