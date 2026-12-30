/**
 * @file rtdbd_embed.h
 * @brief rtdbd 可嵌入运行时公共 API（issue #42 + issue #44）
 *
 * 同一份 rtdbd 运行时支持两种形态：
 *   1) 独立进程：`rtdbd` 可执行（CLI 解析/supervisor/信号 → 本 API）；
 *   2) 嵌入宿主：链接 `rtdbd_embed` 静态库，按
 *        cfg_init → (start | prepare → 目录校验/注册 → start_prepared)
 *        → 循环 poll（可用 wakeup 跨线程唤醒）→ stop(keep_shm) → destroy
 *      在宿主进程内承载 dispatch 写权威、policy、UDS 兼容面与可选 VSOA/同步面。
 *
 * 线程/重入契约（必须遵守）：
 *   - 进程内同一时刻只允许一个活动 runtime（模块状态沿用进程级单例）；
 *   - 单线程串行：prepare/start_prepared/start/poll/stop/destroy/dump_stats/health、
 *     所有数据面/目录 API 及回调必须在同一线程调用，或由宿主将调用串行化到该
 *     runtime 线程；内部主循环零锁；
 *   - 唯一例外：`rtdbd_embed_wakeup()` 可被任意线程调用（仅唤醒阻塞的 poll，
 *     内部以轻量锁保护 self-pipe fd 生命周期；与 stop/destroy 的可重入竞态见该函数说明）；
 *   - 回调（log_fn / change_fn）在调用 poll/start/start_prepared 的线程同步执行；
 *     回调内禁止再次调用任何 rtdbd_embed_* API（可投递到宿主自己的队列）；
 *   - 本库不安装/不修改任何进程级信号处理（SIGPIPE 发送用 MSG_NOSIGNAL）。
 *
 * 资源（实测 Release x86_64）：OFF 构建 rtdbd 总 BSS 约 0.95MB；VSOA 构建
 *   （INDURTDB_ENABLE_VSOA=ON）总 BSS 约 67MB（adapter ~34.9MB + connector
 *   ~34.6MB 大表同步静态缓冲），无需 VSOA 的宿主应使用 OFF 构建；共享内存段
 *   由配置点位容量决定（262144 点约 46MB）。单线程栈参考：栈上大缓冲已移静态，
 *   poll/start 单帧约 1.0~1.4KB，OFF 典型请求链约 2.2KB，不建议在 4KiB 线程栈
 *   直接调用；ON 构建另含 libvsoa 调用栈，须在目标环境实测。
 */
#ifndef RTDBD_EMBED_H_
#define RTDBD_EMBED_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <rtdbd/protocol.h>   /* rtdbd_health_t / RTDBD_HEALTH_* / RTDBD_LOG_* / POD */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rtdbd_runtime rtdbd_runtime_t;   /* 不透明运行时句柄 */

/* 公共头/结构 ABI 版本：1 = #43 初始布局（未定义宏）；2 = #44 宿主数据面 +
 * change 事件后缀字段扩展；3 = #45 宿主写带基础质量扩展（新增结构/函数，既有 v2
 * 布局与语义不变）。严格追加字段/只增不改既有前缀，使用方应以本宏门禁。 */
#define RTDBD_EMBED_ABI_VERSION 3u

/* 能力位（rtdbd_embed_capabilities）：编译期能力矩阵，供宿主 fail-closed 门禁。
 * VSOA 相关位仅在 INDURTDB_ENABLE_VSOA=ON 构建中置位；前端是否启用仍由 cfg 控制。 */
#define RTDBD_EMBED_CAP_UDS             (1ULL << 0)
#define RTDBD_EMBED_CAP_VSOA            (1ULL << 1)
#define RTDBD_EMBED_CAP_VSOA_ADMIN      (1ULL << 2)
#define RTDBD_EMBED_CAP_VSOA_PEER       (1ULL << 3)
#define RTDBD_EMBED_CAP_NORMALIZE_TS    (1ULL << 4)
#define RTDBD_EMBED_CAP_STRING          (1ULL << 5)
#define RTDBD_EMBED_CAP_READ            (1ULL << 6)
#define RTDBD_EMBED_CAP_BATCH_READ      (1ULL << 7)
#define RTDBD_EMBED_CAP_LIST            (1ULL << 8)
#define RTDBD_EMBED_CAP_META            (1ULL << 9)
#define RTDBD_EMBED_CAP_FIND_BY_NAME    (1ULL << 10)
#define RTDBD_EMBED_CAP_DISPATCH_WRITE  (1ULL << 11)
#define RTDBD_EMBED_CAP_CATALOG         (1ULL << 12)
#define RTDBD_EMBED_CAP_WAKEUP          (1ULL << 13)
#define RTDBD_EMBED_CAP_CHANGE_SOURCE   (1ULL << 14)

#define RTDBD_EMBED_VALUE_STR_MAX 32u
#define RTDBD_EMBED_NAME_MAX      64u
/* 分页枚举结束哨兵（catalog_scan / list 的 next_offset）。 */
#define RTDBD_EMBED_CURSOR_END    0xFFFFFFFFu

/* 结构化生命周期返回码：1..4 对齐 rtdbd CLI 退出码语义（RTDBD_EXIT_*）。 */
typedef enum {
    RTDBD_EMBED_OK           = 0,
    RTDBD_EMBED_ERR_GENERAL  = 1,  /* 通用启动/IO 错误（含 socket bind 失败） */
    RTDBD_EMBED_ERR_CONFIG   = 2,  /* 配置校验失败（policy/YAML/容量越界/同步配置） */
    RTDBD_EMBED_ERR_SHM      = 3,  /* 共享内存段初始化/打开失败 */
    RTDBD_EMBED_ERR_SELFCHECK = 4, /* 启动自检失败 */
    RTDBD_EMBED_ERR_ARG      = 5,  /* API 参数非法 / 未编译 VSOA 却请求 VSOA */
    RTDBD_EMBED_ERR_STATE    = 6,  /* 生命周期状态非法（如跨线程/重复 start） */
    RTDBD_EMBED_ERR_IO       = 7   /* poll/IO 失败 */
} rtdbd_embed_status_t;

/* 数据面/目录逐项结果码（与生命周期 status 分开，返回 int 并可与枚举比较）。 */
typedef enum {
    RTDBD_EMBED_RESULT_OK = 0,
    RTDBD_EMBED_RESULT_NOT_FOUND = 1,        /* 越界 id / 按名未找到 */
    RTDBD_EMBED_RESULT_DENIED = 2,           /* policy 或分区白名单拒绝 */
    RTDBD_EMBED_RESULT_READ_ONLY = 3,        /* 只读点拒写 */
    RTDBD_EMBED_RESULT_TYPE_MISMATCH = 4,    /* 请求类型与已注册点类型不符 */
    RTDBD_EMBED_RESULT_INVALID_ARG = 5,      /* 参数/名称/类型/容量/ID 连续性非法 */
    RTDBD_EMBED_RESULT_BUSY = 6,             /* seqlock/索引忙 */
    RTDBD_EMBED_RESULT_INTERNAL = 7,         /* 内部失败 */
    RTDBD_EMBED_RESULT_NOT_READY = 8,        /* 运行时未处于 API 所需阶段 */
    RTDBD_EMBED_RESULT_STRING_TOO_LONG = 9,  /* string 无 NUL 或 >31B */
    RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL = 10,/* 输出缓冲不足（validate） */
    RTDBD_EMBED_RESULT_UNREGISTERED = 11,    /* 槽位存在但未注册（name 为空） */
    RTDBD_EMBED_RESULT_FULL = 12,            /* 索引/表容量满 */
    RTDBD_EMBED_RESULT_DUPLICATE = 13,       /* 批内/与旧段 ID 或名称冲突 */
    RTDBD_EMBED_RESULT_UNSUPPORTED = 14,     /* 未支持的类型/能力 */
    RTDBD_EMBED_RESULT_STATE = 15            /* 生命周期状态非法 */
} rtdbd_embed_result_t;

/* 日志回调：level 同 protocol.h RTDBD_LOG_INFO/WARN/ERROR；msg 为 NUL 结尾。
 * 设置后替代 logbuf 默认 stdout/stderr 输出（环形缓冲仍保留供 OP_GET_LOG）。 */
typedef void (*rtdbd_embed_log_fn)(void* ctx, int level, const char* msg);

/* 变更来源（rtdbd_embed_change_t.source）。 */
typedef enum {
    RTDBD_EMBED_CHANGE_SRC_DISPATCH  = 0,  /* dispatch 写权威提交（UDS/VSOA/宿主 API） */
    RTDBD_EMBED_CHANGE_SRC_SYNC_APPLY = 1  /* 集群同步快照 apply 成功 */
} rtdbd_embed_change_source_t;

/* 变更事件：写权威成功提交（dispatch 写或同步 apply 实际写入）后回调。
 * ABI v2：前 32B 与 #43 布局一致，尾部追加 value_str/source/value_len（总 72B）。
 * value_str 仅在 type==RTDBD_TYPE_STRING 时有意义（NUL 结尾，≤31B）；
 * value_len 为 string 字节长度（非 string 为 0）；数值类型 value_bits 为 8B 位模式。 */
typedef struct {
    uint32_t point_id;
    uint8_t  type;          /* rtdbd 协议类型（RTDBD_TYPE_*） */
    uint8_t  quality;       /* INDURTDB_QUALITY_* */
    uint8_t  reserved[2];
    uint64_t value_bits;
    uint64_t timestamp_ns;  /* 入库时刻（墙钟） */
    uint64_t source_ts_ns;  /* 采集时刻（可为归一化后的值） */
    /* ---- ABI v2 追加 ---- */
    char     value_str[RTDBD_EMBED_VALUE_STR_MAX]; /* STRING 值；非 string 清零 */
    uint8_t  source;        /* rtdbd_embed_change_source_t */
    uint8_t  value_len;     /* STRING 字节长度（0..31） */
    uint8_t  reserved2[6];
} rtdbd_embed_change_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_embed_change_t) == 72, "rtdbd_embed_change_t must be 72B");
RTDBD_STATIC_ASSERT(offsetof(rtdbd_embed_change_t, source_ts_ns) == 24,
                    "change v1 prefix source_ts_ns offset");
RTDBD_STATIC_ASSERT(offsetof(rtdbd_embed_change_t, value_str) == 32,
                    "change v2 value_str offset");
RTDBD_STATIC_ASSERT(offsetof(rtdbd_embed_change_t, source) == 64,
                    "change v2 source offset");

typedef void (*rtdbd_embed_change_fn)(void* ctx, const rtdbd_embed_change_t* ch);

typedef struct {
    /* ---- 实例与路径（字符串由 prepare/start 深拷贝，调用返回后可释放） ----
     * instance：必填；NULL/空返回 ERR_ARG（cfg_init 置默认 "default"）。
     * socket_path：NULL/空 => 默认 "/run/indurtdb/default.sock"（enable_uds 时使用）。
     * stats_file：NULL/空 => 默认 "/tmp/rtdbd.stats"。
     * policy_path/config_path/delta_file：NULL/空 => 未配置（策略 deny by default、
     *   无 YAML、不启用 delta），不会回落到某个默认文件。 */
    const char* instance;          /* 共享内存段 /indurtdb_<instance> */
    const char* socket_path;
    const char* policy_path;       /* 鉴权策略；NULL = deny by default */
    const char* config_path;       /* 点位/容量/分区/同步 YAML */
    const char* stats_file;
    const char* delta_file;        /* 运行时变更 delta 日志；NULL = 关闭 */

    /* ---- 容量（容量项为 0 表示按 YAML/default 解析；CLI 显式值优先） ---- */
    uint32_t max_points;           /* 默认 10000 */
    uint32_t max_clients;          /* 0=auto（默认 128） */
    uint32_t initial_clients;      /* 0=auto（默认 32） */
    uint32_t max_subs;             /* 0=auto（默认 10000） */
    uint32_t initial_subs;         /* 0=auto（默认 1024） */
    uint32_t max_batch;            /* 0=auto（默认 1024） */
    uint32_t timeout_ms;           /* 全局默认超时毫秒；0=不启用 */

    /* ---- 同步 / VSOA（与 CLI 选项一一对应） ---- */
    const char* sync_node_id;
    const char* sync_self_addr;
    const char* peers_file;
    const char* pull_evidence_file;
    const char* epoch_file;
    uint16_t    vsoa_port;         /* admin VSOA 端口；0=系统分配 */
    const char* vsoa_port_file;
    const char* vsoa_token_file;
    const char* vsoa_bind;         /* peer 绑定 IPv4（拒 0.0.0.0）；NULL=loopback */
    uint16_t    vsoa_peer_port;    /* peer VSOA 端口；默认 18998 */
    const char* vsoa_peer_port_file;
    const char* vsoa_peer_token_file;
    const char* peer_token;
    const char* peer_service;

    /* ---- 前端启停开关 ---- */
    bool enable_uds;               /* 默认 true */
    bool enable_vsoa_admin;        /* 默认 false（需 VSOA 构建） */
    bool enable_vsoa_peer;         /* 默认 false（需 VSOA 构建） */
    bool normalize_source_ts_ns;   /* true：写入口 source_ts_ns==0 归一化为墙钟 */

    /* ---- 回调 ---- */
    rtdbd_embed_log_fn    log_fn;
    void*                 log_ctx;
    rtdbd_embed_change_fn change_fn;
    void*                 change_ctx;
} rtdbd_embed_cfg_t;

/* ---- 宿主数据面写/读结构（issue #44） ---- */

/* 宿主 dispatch 写请求：语义与 UDS/VSOA 写入口等价（写权威/policy/epoch/sink），
 * 额外支持 STRING（value_str，≤31B + NUL）与逐项细分错误。
 * uid + partition 显式用于 policy 与分区白名单；deny-by-default 不绕过。 */
typedef struct {
    uint32_t point_id;
    uint8_t  type;          /* RTDBD_TYPE_*（0..6，含 STRING） */
    uint8_t  reserved[3];
    uint64_t value_bits;    /* 数值类型位模式（与 indurtdb_point_t.value 一致） */
    char     value_str[RTDBD_EMBED_VALUE_STR_MAX]; /* STRING 值 */
    uint64_t source_ts_ns;  /* 采集时刻；0 且 normalize_source_ts_ns=true 时归一化 */
    uint32_t uid;           /* 写主体 uid（policy 匹配） */
    uint32_t partition;     /* 请求/连接级分区（policy 与分区白名单匹配） */
} rtdbd_embed_write_req_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_embed_write_req_t) == 64,
                    "rtdbd_embed_write_req_t must be 64B");

/* 带基础质量的宿主写请求（ABI v3）：base 与既有请求同形；base_quality 为
 * INDURTDB_QUALITY_GOOD(0)..INDURTDB_QUALITY_CONFIG_ERROR(10)，量程位由 rtdbd
 * 根据点元数据 EURange 合成；reserved 必须为 0。 */
typedef struct {
    rtdbd_embed_write_req_t base;   /* 64B，与既有请求一致 */
    uint8_t  base_quality;          /* 基础质量码 0..10（不含量程位） */
    uint8_t  reserved[7];           /* 必须为 0 */
} rtdbd_embed_write_req_ex_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_embed_write_req_ex_t) == 72,
                    "rtdbd_embed_write_req_ex_t must be 72B");

/* 逐项写响应：status 为 rtdbd_embed_result_t；失败时 effective_source_ts_ns=0。 */
typedef struct {
    uint32_t point_id;
    uint16_t status;
    uint16_t reserved;
    uint64_t effective_source_ts_ns; /* 归一化后实际落库的采集时刻（成功时） */
    uint64_t timestamp_ns;           /* 入库墙钟时刻（成功时） */
    uint8_t  type;                   /* 实际点位类型（成功时） */
    uint8_t  quality;                /* 实际质量（含量程位，成功时） */
    uint8_t  reserved2[6];
} rtdbd_embed_write_resp_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_embed_write_resp_t) == 32,
                    "rtdbd_embed_write_resp_t must be 32B");

/* 目录点定义（catalog_scan / catalog_validate / catalog_register）。 */
typedef struct {
    char     name[RTDBD_EMBED_NAME_MAX]; /* NUL 结尾，1..63 字节 */
    uint32_t point_id;
    uint32_t partition;
    uint8_t  type;                       /* RTDBD_TYPE_* */
    uint8_t  access;                     /* INDURTDB_ACCESS_READ_ONLY/READ_WRITE */
    uint8_t  reserved[2];
} rtdbd_embed_point_def_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_embed_point_def_t) == 76,
                    "rtdbd_embed_point_def_t must be 76B");

/* 目录差异类型与字段掩码。 */
typedef enum {
    RTDBD_EMBED_CATALOG_DIFF_MISSING  = 1, /* 期望有，旧段缺失 */
    RTDBD_EMBED_CATALOG_DIFF_EXTRA    = 2, /* 旧段有，期望无 */
    RTDBD_EMBED_CATALOG_DIFF_MISMATCH = 3  /* 同 ID 但字段不同（见 fields） */
} rtdbd_embed_catalog_diff_kind_t;

#define RTDBD_EMBED_DIFF_F_NAME      (1u << 0)
#define RTDBD_EMBED_DIFF_F_TYPE      (1u << 1)
#define RTDBD_EMBED_DIFF_F_ACCESS    (1u << 2)
#define RTDBD_EMBED_DIFF_F_PARTITION (1u << 3)

typedef struct {
    uint8_t kind;                      /* rtdbd_embed_catalog_diff_kind_t */
    uint8_t fields;                    /* MISMATCH 时的字段掩码 */
    uint8_t reserved[2];
    rtdbd_embed_point_def_t actual;    /* 旧段点（MISSING 时为零值） */
    rtdbd_embed_point_def_t expected;  /* 期望点（EXTRA 时为零值） */
} rtdbd_embed_catalog_diff_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_embed_catalog_diff_t) == 156,
                    "rtdbd_embed_catalog_diff_t must be 156B");

/* ---- 生命周期 ---- */

/* 填充默认配置（调用后按需覆盖字段）。 */
void rtdbd_embed_cfg_init(rtdbd_embed_cfg_t* cfg);

/* 两阶段生命周期第一阶段：完成配置/策略/容量/peers 校验、打开/创建 SHM 与 epoch
 * 恢复，进入 prepared 状态。不绑定 UDS/VSOA、不启动 connector/sync、不加载 YAML
 * points/delta、不分配连接池。成功返回 OK 且 *out 非 NULL；失败返回结构化错误且
 * *out=NULL，既有旧段保留。prepared 状态允许目录 scan/validate/register 与只读查询；
 * poll/health/dump_stats/数据面写需 start_prepared 进入 running。 */
int rtdbd_embed_prepare(const rtdbd_embed_cfg_t* cfg, rtdbd_runtime_t** out);

/* 两阶段生命周期第二阶段：在 prepared 状态执行 YAML points 加载、delta 回放/启用、
 * 配置校验、自检，随后启动 UDS/VSOA 前端、连接池、定时器与唤醒管道并进入 running。
 * 成功后失效 prepared；失败返回错误并清理（保留既有 shm 段），句柄不可继续使用。 */
int rtdbd_embed_start_prepared(rtdbd_runtime_t* rt);

/* 初始化并启动运行时（等价 prepare + start_prepared；保留 #43 兼容语义）。
 * 成功返回 RTDBD_EMBED_OK 且 *out 非 NULL；失败返回结构化错误且 *out=NULL，
 * 已清理临时资源（配置/自检失败时保留既有 shm 段，与 CLI fail-fast 语义一致）。 */
int rtdbd_embed_start(const rtdbd_embed_cfg_t* cfg, rtdbd_runtime_t** out);

/* 推进一轮事件循环（含 poll(timeout_ms)、UDS/VSOA/connector I/O、定时器、
 * 延迟动作与快照应用）。timeout_ms < 0 使用内部默认（500ms；拉取在途 5ms）。
 * 仅 running 状态可调用；prepared 返回 ERR_STATE。可被 rtdbd_embed_wakeup()
 * 从其它线程提前唤醒。返回 OK / ERR_ARG / ERR_STATE / ERR_IO。 */
int rtdbd_embed_poll(rtdbd_runtime_t* rt, int timeout_ms);

/* 跨线程唤醒阻塞在 rtdbd_embed_poll() 的 runtime 线程。任意线程可调用；
 * 仅 running 状态有效（其它状态/已停止返回 ERR_STATE，空/错误句柄 ERR_ARG）。
 * 多次唤醒允许合并（self-pipe 写满返回 OK）；与 stop/destroy 通过内部轻量锁
 * 串行化 fd 生命周期，stop 返回后调用只会得到 ERR_STATE，不会写入已关闭 fd。
 * 仍禁止在 log_fn/change_fn 回调内调用（回调禁重入）；stop/destroy 本身必须在
 * runtime 线程调用（宿主须先停止调用 wakeup 再 destroy）。 */
int rtdbd_embed_wakeup(rtdbd_runtime_t* rt);

/* 优雅停止：排空出站队列、关闭连接与前端、unlink 自己创建的 socket/端口文件；
 * keep_shm=true 时保留共享内存段（indurtdb_h_detach 语义），false 时 owner 关闭删段。
 * 幂等（已停止再次调用返回 OK）；支持 prepared/running 状态；调用后 poll/health/dump_stats
 * 返回 ERR_ARG、wakeup 返回 ERR_STATE，数据面/目录 API 返回 RTDBD_EMBED_RESULT_NOT_READY，
 * 需 destroy 后重新 prepare/start。 */
int rtdbd_embed_stop(rtdbd_runtime_t* rt, bool keep_shm);

/* 释放运行时句柄（若仍在运行/已 prepare 会先停止；prepared 时若挂接既有段则保段）。 */
void rtdbd_embed_destroy(rtdbd_runtime_t* rt);

/* 健康检查：仅 running；返回 OK 并在 out 非 NULL 时填充 72B 字节健康快照；
 * out->health 为 RTDBD_HEALTH_OK/DEGRADED/UNHEALTHY。 */
int rtdbd_embed_health(const rtdbd_runtime_t* rt, rtdbd_health_t* out);

/* 显式统计 dump（替代独立进程的 SIGUSR1）：仅 running；path=NULL 用 cfg.stats_file。
 * 返回 OK 或错误码。 */
int rtdbd_embed_dump_stats(rtdbd_runtime_t* rt, const char* path);

/* 错误码文本（静态字符串）。 */
const char* rtdbd_embed_strerror(int status);
const char* rtdbd_embed_result_strerror(int result);

/* 能力矩阵：返回 RTDBD_EMBED_CAP_* 位集合（编译期能力；rt 可为 NULL，供启动前
 * 编译期能力门禁；传入运行中句柄当前返回同一编译期能力集合，便于统一调用）。 */
uint64_t rtdbd_embed_capabilities(const rtdbd_runtime_t* rt);

/* ---- 宿主数据面 API（issue #44；runtime 线程/宿主串行调用） ---- */

/* 宿主 dispatch 写：单点/批量（1..RTDBD_BATCH_MAX 且 ≤cfg.max_batch）。
 * 仅 running 状态；逐项语义与 UDS/VSOA 写入口一致（policy/epoch/change sink），
 * 另支持 STRING（≤31B）并校验已注册点/类型匹配。多个请求逐项提交，部分失败不回滚。
 * 顶层返回 OK（批次已处理，逐项看 out[i].status）或 INVALID_ARG/NOT_READY 等。 */
int rtdbd_embed_dispatch_write(rtdbd_runtime_t* rt,
                               const rtdbd_embed_write_req_t* reqs,
                               size_t count,
                               rtdbd_embed_write_resp_t* out);

/* 宿主 dispatch 写（ABI v3，带基础质量）：逐项校验 base_quality ∈ [0,10] 且
 * reserved 全 0，非法项 status=INVALID_ARG 且不写入、继续处理其余项；
 * 其余语义与 rtdbd_embed_dispatch_write 完全一致，质量基础码取 base_quality，
 * 量程位由 rtdbd 根据点元数据 EURange 计算合成。 */
int rtdbd_embed_dispatch_write_ex(rtdbd_runtime_t* rt,
                                  const rtdbd_embed_write_req_ex_t* reqs,
                                  size_t count,
                                  rtdbd_embed_write_resp_t* out);

/* 单点读（复用 GET 语义）：7 类型含 STRING；越界/未注册均返回 NOT_FOUND。
 * prepared/running 可调用；错误：INVALID_ARG/NOT_FOUND/INTERNAL/NOT_READY
 * （进入读路径后失败时 out 清零；参数/状态提前返回不清零）。 */
int rtdbd_embed_read(rtdbd_runtime_t* rt, uint32_t point_id,
                     rtdbd_get_resp_t* out);

/* 批量读（1..RTDBD_BATCH_MAX 且 ≤cfg.max_batch）：out_status[i] 为逐项结果码，
 * 失败项 out[i] 清零；顶层返回 OK（批次已处理）或参数/状态错误。 */
int rtdbd_embed_batch_read(rtdbd_runtime_t* rt, const uint32_t* point_ids,
                           size_t count, rtdbd_get_resp_t* out,
                           uint16_t* out_status);

/* 分页列出命名点位：从 offset 起扫描按 ID 升序，最多 cap 条；*out_count 为实际条数，
 * *next_offset 为下一游标（无更多时 RTDBD_EMBED_CURSOR_END）。partition 白名单语义
 * 同 UDS LIST（非法具体分区返回 OK+空；RTDBD_PARTITION_ALL 不过滤）。 */
int rtdbd_embed_list(rtdbd_runtime_t* rt, uint32_t partition, uint32_t offset,
                     rtdbd_point_info_t* out, size_t cap,
                     size_t* out_count, uint32_t* next_offset);

/* 读取点位元数据（32B）；未注册/越界点返回 NOT_FOUND；元数据读取 BUSY 折叠为 INTERNAL。 */
int rtdbd_embed_get_meta(rtdbd_runtime_t* rt, uint32_t point_id,
                         rtdbd_meta_payload_t* out);

/* 设置点位元数据（ABI v3）：prepared/running 可调；点须已注册（否则 NOT_FOUND）；
 * flags 仅允许 INDURTDB_META_FLAG_*，reserved[4..7] 须为 0，否则 INVALID_ARG。 */
int rtdbd_embed_set_meta(rtdbd_runtime_t* rt, uint32_t point_id,
                         const rtdbd_meta_payload_t* meta);

/* 本地初始化写（ABI v3）：prepared/running 可调；仅校验已注册点/类型/string 长度/
 * base_quality 范围与 reserved，不经 policy/dispatch，不归一化 0 时间戳、不推进
 * epoch、不触发 change sink、不发线缆 NOTIFY；量程位恒 0。逐项 status 给出结果。 */
int rtdbd_embed_local_init_write(rtdbd_runtime_t* rt,
                                 const rtdbd_embed_write_req_ex_t* reqs,
                                 size_t count,
                                 rtdbd_embed_write_resp_t* out);

/* 按 (partition, name) 查点位 ID；分区白名单拒绝按 NOT_FOUND；
 * name 为空或长度 ≥64 返回 INVALID_ARG。 */
int rtdbd_embed_find_by_name(rtdbd_runtime_t* rt, uint32_t partition,
                             const char* name, uint32_t* out_point_id);

/* ---- 程序化点表注册与预启动旧段目录校验（issue #44） ---- */

/* 分页枚举旧段全部命名点（含额外/残留/不同分区），按 point_id 升序从 start_offset
 * 起扫描；cap 必须 >0。*next_offset 为下次游标或无更多时 RTDBD_EMBED_CURSOR_END。
 * prepared/running 可调用。 */
int rtdbd_embed_catalog_scan(rtdbd_runtime_t* rt, uint32_t start_offset,
                             rtdbd_embed_point_def_t* out, size_t cap,
                             size_t* out_count, uint32_t* next_offset);

/* 全量比对旧段目录与期望目录：
 *   - 期望目录先经与 register 相同的合法性/去重/ID 连续性/分区白名单校验，
 *     非法返回 INVALID_ARG/DENIED/DUPLICATE 且 *out_diff_count=0；
 *   - 旧段所有命名点按 point_id 对齐期望：缺失→MISSING，额外→EXTRA，
 *     同 ID 字段差异→MISMATCH（fields 位掩码 NAME/TYPE/ACCESS/PARTITION）；
 *   - 差异总数写入 *out_diff_count；最多 diffs_cap 条写入 diffs。若总数 > diffs_cap
 *     且返回 BUFFER_TOO_SMALL（已写入前 diffs_cap 条），宿主可扩容重试；
 *     diffs==NULL 且 diffs_cap==0 可用于查询差异总数。
 * prepared/running 可调用。 */
int rtdbd_embed_catalog_validate(rtdbd_runtime_t* rt,
                                 const rtdbd_embed_point_def_t* expected,
                                 size_t expected_count,
                                 rtdbd_embed_catalog_diff_t* diffs,
                                 size_t diffs_cap,
                                 size_t* out_diff_count);

/* 批量注册新点位（仅 prepared 状态；running 返回 STATE，其它未就绪返回 NOT_READY）。
 * 整批预校验：name/type/access/id/容量/分区白名单、批内 ID 与同分区重名唯一、
 * ID 连续（排序后无空洞，允许任意起点）、与旧段已有槽位/(partition,name) 不冲突；
 * 任一失败返回错误且零副作用（不创建任何点/不改旧段）。全部通过后逐点创建，
 * 若落库阶段意外失败则逆序回滚本批已创建点。count==0 返回 OK。 */
int rtdbd_embed_catalog_register(rtdbd_runtime_t* rt,
                                 const rtdbd_embed_point_def_t* defs,
                                 size_t count);

/* 运行期目录追加（ABI v3）：prepared/running 可调；仅追加新点，ID 必须从当前
 * 最大已注册 ID+1 起连续（无已注册点时从 0 起）；校验/冲突/容量失败零副作用；
 * 不写值、不推进 epoch、不触发 change sink、不发线缆 NOTIFY。 */
int rtdbd_embed_catalog_append(rtdbd_runtime_t* rt,
                               const rtdbd_embed_point_def_t* defs,
                               size_t count);

#ifdef __cplusplus
}
#endif

#endif /* RTDBD_EMBED_H_ */
