/**
 * @file rtdbd_embed.h
 * @brief rtdbd 可嵌入运行时公共 API（issue #42）
 *
 * 同一份 rtdbd 运行时支持两种形态：
 *   1) 独立进程：`rtdbd` 可执行（CLI 解析/supervisor/信号 → 本 API）；
 *   2) 嵌入宿主：链接 `rtdbd_embed` 静态库，按
 *        cfg_init → start → 循环 poll → stop(keep_shm) → destroy
 *      在宿主进程内承载 dispatch 写权威、policy、UDS 兼容面与可选 VSOA/同步面。
 *
 * 线程/重入契约（必须遵守）：
 *   - 进程内同一时刻只允许一个活动 runtime（模块状态沿用进程级单例）；
 *   - 单线程串行：start/poll/stop/dump_stats/health 及所有回调必须在同一线程调用，
 *     或由宿主将调用串行化到该 runtime 线程；内部零锁；
 *   - 回调（log_fn / change_fn）在调用 poll/start 的线程同步执行；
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

#include <rtdbd/protocol.h>   /* rtdbd_health_t / RTDBD_HEALTH_* / RTDBD_LOG_* */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct rtdbd_runtime rtdbd_runtime_t;   /* 不透明运行时句柄 */

/* 结构化返回码：1..4 对齐 rtdbd CLI 退出码语义（RTDBD_EXIT_*）。 */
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

/* 日志回调：level 同 protocol.h RTDBD_LOG_INFO/WARN/ERROR；msg 为 NUL 结尾。
 * 设置后替代 logbuf 默认 stdout/stderr 输出（环形缓冲仍保留供 OP_GET_LOG）。 */
typedef void (*rtdbd_embed_log_fn)(void* ctx, int level, const char* msg);

/* 变更事件：写权威成功提交（dispatch 写或同步 apply 实际写入）后回调。
 * 载荷布局与线缆 NOTIFY 对齐（value_bits 为 8B 位模式；STRING 不在写路径支持）。 */
typedef struct {
    uint32_t point_id;
    uint8_t  type;          /* rtdbd 协议类型（RTDBD_TYPE_*） */
    uint8_t  quality;       /* INDURTDB_QUALITY_* */
    uint8_t  reserved[2];
    uint64_t value_bits;
    uint64_t timestamp_ns;  /* 入库时刻（墙钟） */
    uint64_t source_ts_ns;  /* 采集时刻（可为归一化后的值） */
} rtdbd_embed_change_t;

typedef void (*rtdbd_embed_change_fn)(void* ctx, const rtdbd_embed_change_t* ch);

typedef struct {
    /* ---- 实例与路径（字符串由 start 深拷贝，调用返回后可释放） ----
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

/* 填充默认配置（调用后按需覆盖字段）。 */
void rtdbd_embed_cfg_init(rtdbd_embed_cfg_t* cfg);

/* 初始化并启动运行时（同步完成：校验配置、打开 shm、绑定监听、启动前端）。
 * 成功返回 RTDBD_EMBED_OK 且 *out 非 NULL；失败返回结构化错误且 *out=NULL，
 * 已清理临时资源（配置/自检失败时保留既有 shm 段，与 CLI fail-fast 语义一致）。 */
int rtdbd_embed_start(const rtdbd_embed_cfg_t* cfg, rtdbd_runtime_t** out);

/* 推进一轮事件循环（含 poll(timeout_ms)、UDS/VSOA/connector I/O、定时器、
 * 延迟动作与快照应用）。timeout_ms < 0 使用内部默认（500ms；拉取在途 5ms）。
 * 返回 RTDBD_EMBED_OK / RTDBD_EMBED_ERR_ARG / RTDBD_EMBED_ERR_IO。 */
int rtdbd_embed_poll(rtdbd_runtime_t* rt, int timeout_ms);

/* 优雅停止：排空出站队列、关闭连接与前端、unlink 自己创建的 socket/端口文件；
 * keep_shm=true 时保留共享内存段（indurtdb_h_detach 语义），false 时 owner 关闭删段。
 * 幂等（已停止再次调用返回 OK）；调用后其它 API（poll/health/dump_stats）返回
 * ERR_ARG，需 destroy 后重新 start。 */
int rtdbd_embed_stop(rtdbd_runtime_t* rt, bool keep_shm);

/* 释放运行时句柄（若仍在运行会先 stop(false)）。 */
void rtdbd_embed_destroy(rtdbd_runtime_t* rt);

/* 健康检查：返回 RTDBD_EMBED_OK 并在 out 非 NULL 时填充 72B 字节健康快照；
 * out->health 为 RTDBD_HEALTH_OK/DEGRADED/UNHEALTHY。 */
int rtdbd_embed_health(const rtdbd_runtime_t* rt, rtdbd_health_t* out);

/* 显式统计 dump（替代独立进程的 SIGUSR1）：path=NULL 用 cfg.stats_file。
 * 返回 RTDBD_EMBED_OK 或错误码。 */
int rtdbd_embed_dump_stats(rtdbd_runtime_t* rt, const char* path);

/* 错误码文本（静态字符串）。 */
const char* rtdbd_embed_strerror(int status);

#ifdef __cplusplus
}
#endif

#endif /* RTDBD_EMBED_H_ */
