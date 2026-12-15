/**
 * @file rtdbd.c
 * @brief rtdbd —— 写权威服务进程（控制面 OT）
 *
 * T1 骨架：UDS 监听 + 协议解析 + 串行处理。
 * 当前为 TDD 的「红」阶段骨架：WRITE 返回 NOT_IMPLEMENTED，
 * 待 T1 实现提交后替换为真实写入路径（串行写 + 鉴权 + 审计）。
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <indurtdb/indurtdb.h>
#include <rtdbd/protocol.h>

#include "audit.h"
#include "cluster/rtdbd_peer_table.h"
#include "cluster/rtdbd_peers_global.h"
#include "cluster/rtdbd_defer_global.h"
#include "cluster/rtdbd_defer_actions.h"
#include "cluster/rtdbd_sub_snapshot.h" /* h-A：断链订阅快照 */
#include "dispatch/rtdbd_dispatch.h"
#include "hB_audit_adapter.h" /* h-B：生产审计回调（独立可测 TU） */
#ifdef INDURTDB_ENABLE_VSOA
#include "vsoa/vsoa_adapter.h"
#include "vsoa/vsoa_connector.h" /* S2b：peer connector fd 合并 */
#include "cluster/rtdbd_select_source.h" /* P10/P11：选源 */
#include "cluster/rtdbd_snapshot_apply.h" /* P10/P11：S5e apply */
#include <arpa/inet.h>    /* S2b：--vsoa-bind 具体 IPv4 校验 */
#include <sys/select.h>   /* FD_SETSIZE / fd_set：§8.3-3 单线程统一 poll 用 */
#endif
#include "policy.h"
#include "rtdbd_conf.h"
#include "logbuf.h"
#include "session/rtdbd_session.h"
#include "subtab.h"
#include "cluster/rtdbd_epoch.h" /* P10/P11：epoch + sidecar */
#include "cluster/rtdbd_sync_logic.h" /* epoch 分离：rtdbd_pull_decide 纯判据 */
#include "stats.h"

/* 线结构 rtdbd_meta_payload_t 与库结构 indurtdb_meta_t 必须逐字节同尺寸，
 * 否则 rtdbd.c 的 memcpy(&m, &s.meta, sizeof(m)) 会越界/截断（protocol.h:108）。 */
RTDBD_STATIC_ASSERT(sizeof(rtdbd_meta_payload_t) == sizeof(indurtdb_meta_t),
               "rtdbd_meta_payload_t must match indurtdb_meta_t size");

#define RTDBD_MAX_CLIENTS 128
#define RTDBD_INITIAL_CLIENTS 32
#define RTDBD_SHUTDOWN_DELAY_SEC 1
/* h-A：UDS 断链快照键 = 该高位基 | slot idx，与 VSOA 服务端 session_id（从 1 递增、
 * 远小于 2^63）隔离，防两通道键冲突。UDS 非 G2 主路径、按 slot 同槽恢复。 */
#define RTDBD_UDS_SNAP_KEY_BASE 0x8000000000000000ULL

/* --max-points 的硬上限（B3 参数校验）：点位区按 128B/点计算，
 * 100 万点 ≈ 128MB；再大既无实用意义，也会让 layout 的 uint32 偏移与
 * mmap/ftruncate 规模失控。用于挡住 -1 → UINT32_MAX 之类的非法输入。 */
#define RTDBD_MAX_POINTS_LIMIT 1000000u

/* 语义退出码（v3.7 主题B B2/B3）：区分致命错误，供 supervisor/systemd 判定。
 * 2（配置）与 4（自检）为致命：supervisor 停止 respawn，避免坏配置无限重启。 */
#define RTDBD_EXIT_OK        0
#define RTDBD_EXIT_ERROR     1  /* 通用 / 启动错误（参数解析、policy 加载失败等） */
#define RTDBD_EXIT_CONFIG    2  /* 配置校验失败（B3 fail-fast） */
#define RTDBD_EXIT_SHM       3  /* 共享内存损坏 / 初始化失败 */
#define RTDBD_EXIT_SELFCHECK 4  /* 启动自检失败 */

static volatile sig_atomic_t g_stop = 0;
/* v3.7 主题B B1：SIGUSR1 请求 dump 运行统计。handler 只置标志，
 * 实际 dump 在主循环内执行（信号安全：handler 内不得做 IO/格式化）。 */
static volatile sig_atomic_t g_dump_stats = 0;
/* dump 输出路径（--stats-file 可配，默认 /tmp/rtdbd.stats） */
static char g_stats_file[256] = "/tmp/rtdbd.stats";

/* 监控 LIST 用的实例点位上限与分片缓冲（rtdbd 串行处理，静态缓冲安全） */
static uint32_t g_max_points = 0;
#define RTDBD_LIST_CHUNK 1024u
static uint8_t g_list_buf[RTDBD_LIST_CHUNK * sizeof(rtdbd_point_info_t)];

/* v3.9 T5：进程唯一实例句柄（句柄 API）。所有库调用经此句柄；
 * 分区感知 API（_in 族）只存在于句柄层，故 rtdbd 必须持句柄。
 * 启动后立刻赋值，服务期只读。 */
static indurtdb_t* g_h = NULL;

/* ---- v3.12 M3.3 方案 A（§8.3-3 题 3）：VSOA adapter 接入生产主循环 ----
 * OFF 构建下以下代码全部被预处理裁掉，行为零变化。 */
static const char* g_sync_node_id_global = NULL; /* P10/P11：sync_tick 用（OFF 构建 case 1009 也赋值） */
static const char* g_epoch_file = NULL; /* P11：epoch sidecar（OFF/ON 构建均可用） */
#ifdef INDURTDB_ENABLE_VSOA
static rtdbd_vsoa_adapter_t* g_vsoa = NULL;
static rtdbd_vsoa_adapter_t* g_vsoa_peer = NULL; /* S2c：sync_peer 专用 server */
static bool     g_vsoa_enabled = false;
static uint16_t g_vsoa_port = 0;
static const char* g_vsoa_port_file = NULL;
static const char* g_vsoa_bind = NULL; /* S2c：仅 peer server 绑定地址（NULL=loopback，拒 0.0.0.0） */
static uint16_t g_vsoa_peer_port = 18998u; /* S2c：peer server 端口 */
static const char* g_vsoa_peer_port_file = NULL;
static const char* g_vsoa_peer_token_file = NULL;
static const char* g_peer_token = NULL;  /* S2b：connector sync_peer token（运行时传入，不入文档） */
static const char* g_peer_service = NULL;
static const char* g_pull_evidence_file = NULL;
static char g_pull_source_node_id[64] = {0};
static uint64_t g_pull_source_epoch = 0u; /* P10/P11：拉全量文件证据路径 */
#ifdef INDURTDB_ENABLE_VSOA
static rtdbd_connector_t* g_connector = NULL; /* S2b：peer connector（主循环 fd 合并） */
#endif

/* 兜底 handler 走**共享 dispatch**（与 UDS 前端同一函数，transport 无关）。
 * adapter 已内联处理 /caps /point/get /select /subscribe /point/write，
 * 其余镜像能力（如 /ping）由此进入，未实现 opcode 显式回 NOT_IMPLEMENTED。 */
static int vsoa_main_handler(void* ctx, uint16_t opcode,
                             const uint8_t* req, size_t req_len,
                             uint8_t* resp, size_t resp_cap, size_t* resp_len)
{
    (void)ctx;
    return (int)rtdbd_dispatch(opcode, req, req_len, resp, resp_cap, resp_len);
}
static const char* g_vsoa_token_file = NULL;

/* token 文件每行：token uid partition service_id role
 * （role = plc | sync_admin | sync_peer）；# 开头为注释。
 * 用文件而非命令行参数传 token，避免凭据出现在 ps/日志里（§8.3-4）。
 * 定长栈缓冲逐行解析，token 表 32 条上限由 adapter 保证，零动态分配。 */
/* S2c：want_role -1 = 全部；否则只装指定角色（peer server 只装 sync_peer）。 */
static int load_vsoa_token_file_ex(const char* path, rtdbd_vsoa_adapter_t* a, int want_role)
{
    FILE* f = fopen(path, "r");
    if (!f) return -1;
    char line[256];
    int loaded = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char tok[64] = {0}, sid[64] = {0}, role_s[16] = {0};
        unsigned uid = 0, part = 0;
        if (sscanf(line, "%63s %u %u %63s %15s", tok, &uid, &part, sid, role_s) != 5) {
            fclose(f); return -1;
        }
        rtdbd_session_role_t role;
        if      (strcmp(role_s, "plc") == 0)        role = RTDBD_ROLE_PLC;
        else if (strcmp(role_s, "sync_admin") == 0) role = RTDBD_ROLE_SYNC_ADMIN;
        else if (strcmp(role_s, "sync_peer") == 0)  role = RTDBD_ROLE_SYNC_PEER;
        else { fclose(f); return -1; }
        if (want_role >= 0 && (int)role != want_role) continue; /* S2c：按角色过滤 */
        if (rtdbd_vsoa_adapter_add_token(a, tok, (uint32_t)uid, (uint32_t)part,
                                         sid, role) != 0) {
            fclose(f); return -1;
        }
        ++loaded;
    }
    fclose(f);
    return loaded;
}
#endif

/* 运行日志环形缓冲 + GET_LOG 导出缓冲（定长，无堆分配） */
static irt_logbuf_t      g_logbuf;
static rtdbd_log_entry_t g_log_out[RTDBD_LOG_CAPACITY];

/* SET_SUBS 读取 id 数组的静态缓冲（BSS，单线程串行处理，无并发） */
static uint32_t g_set_subs_ids[RTDBD_SUB_MAX];

/* v3.11 批量 I/O 静态缓冲：单线程串行处理，禁止在处理路径 malloc。
 * 读响应 4+1024*72=73,732B；写请求 4+1024*24=24,580B；写响应 4+1024*8=8,196B。 */
static uint8_t g_batch_read_resp[4 + RTDBD_BATCH_MAX * sizeof(rtdbd_batch_read_item_t)];
static uint8_t g_batch_write_req[4 + RTDBD_BATCH_MAX * sizeof(rtdbd_write_req_t)];
static uint8_t g_batch_write_resp[4 + RTDBD_BATCH_MAX * sizeof(rtdbd_batch_write_item_t)];

/* v3.10 T5：1 Hz 超时扫描状态。g_quality 记录上一轮质量，只有
 * “非 TIMEOUT → TIMEOUT”才推送，避免每个扫描周期重复通知。 */
#define RTDBD_TIMEOUT_MAX_POINTS 50000u
#define RTDBD_TIMEOUT_SCAN_PERIOD_NS 1000000000ULL
static uint8_t  g_quality[RTDBD_TIMEOUT_MAX_POINTS];
static bool     g_timeout_disabled = false;
static uint64_t g_last_scan_mono_ns = 0;

/* 单调时钟纳秒；仅用于 1 Hz 扫描节拍（点位超时本身用 REALTIME，
 * 与写入 timestamp_ns 保持同一时钟）。 */
static uint64_t mono_now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}


static void on_signal(int sig)
{
    /* 信号处理器只置 volatile sig_atomic_t 标志（信号安全：不做 IO、不格式化） */
    if (sig == SIGUSR1) { g_dump_stats = 1; return; }
    g_stop = 1;
}

static int send_all(int fd, const void* buf, size_t len)
{
    const char* p = (const char*)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int recv_all(int fd, void* buf, size_t len)
{
    char* p = (char*)buf;
    while (len > 0) {
        ssize_t n = recv(fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1; /* 对端关闭 */
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ---- 连接状态：每连接的订阅表 + 出站队列（定长，无堆分配） ---- */

/* 每连接出站通知队列容量（v3.7 主题B B2 背压）。
 * 定长环形队列：队列满时丢最旧（保序），绝不无限增长拖垮服务端。 */
#define RTDBD_OUTQ_CAP 2048u
#define RTDBD_SNAPSHOT_QUEUE_MAX 767u
#define RTDBD_SNAPSHOT_PUMP_BATCH 64u
/* 单次 outq_flush 最多拼 64 帧（64×44=2816B）再 send：
 * 高频通知下把每帧一次 send 的 syscall 降为每 64 帧一次。 */
#define RTDBD_OUTQ_FLUSH_BATCH 64u

typedef struct {
    uint16_t opcode;
    uint16_t payload_len;
    union {
        rtdbd_notify_t        notify;
        rtdbd_snapshot_done_t done;
    } u;
} rtdbd_outq_frame_t;

RTDBD_STATIC_ASSERT(sizeof(rtdbd_outq_frame_t) == 40, "outq frame must be 40B");

typedef struct {
    int      fd;
    /* 连接级状态**真源**：传输无关（doc 13 §8.3-3）。UDS 侧只用其传输无关部分
     * （partition / 订阅+RBE / CAPS 位 / 快照态 / 凭据）；VSOA 前端将来复用同一份
     * 会话语义（另加 service_id / epoch / role / 发送句柄）。 */
    rtdbd_session_t session;
    /* A2：槽位 generation（每次 conn_init 递增）。延迟动作入队时记录，
     * drain 时比对，防止「连接关闭后槽位复用」导致旧 CLOSE/REBUILD 误伤新连接。
     * 0 保留为「不校验」哨兵，故真实 generation 从 1 起。 */
    uint32_t generation;
    /* 传输细节：出站环形队列与快照帧**出站预算**（属 UDS 出站，不进 session）。
     * 出站通知环形队列（B2 背压）：写成功只入队，由主循环 POLLOUT 时 flush。
     * 慢消费者 socket 缓冲满 → POLLOUT 不就绪 → 不 flush（不阻塞他人），
     * 队列填满则丢最旧并计 notify_drop。
     * outq_sent：队首帧已发出的字节数（部分发送进度），非阻塞 flush 用。 */
    uint32_t snap_outq_count; /* 当前队列中的快照帧数，用于 767 槽预算 */
    rtdbd_outq_frame_t outq[RTDBD_OUTQ_CAP];
    uint16_t           outq_head;
    uint16_t           outq_tail;
    uint16_t           outq_count;
    uint16_t           outq_sent;
} rtdbd_conn_t;

/* 一帧通知/完成屏障的线缆长度：请求头 12B + 负载 32B/8B */
#define RTDBD_NOTIFY_FRAME_LEN (sizeof(rtdbd_req_hdr_t) + sizeof(rtdbd_notify_t))
#define RTDBD_DONE_FRAME_LEN   (sizeof(rtdbd_req_hdr_t) + sizeof(rtdbd_snapshot_done_t))

/* v3.12 M3.2 ②：成员表**进程级单例**（rtdbd_ctx_t 每请求栈上构造，不能挂 ctx；
 * 主循环单线程，零锁）。静态存储期零初始化已等价 rtdbd_peer_table_init()。
 * 本节点地址由 --sync-self-addr 配置（M3.3 接线），未配置时不校验自地址；
 * 纯逻辑校验由 IR4_PeersRuntime / test_peers_global 覆盖。 */
/* M3.3：成员表与 self_addr 已下沉为 cluster 模块**进程级单例**；
 * UDS / VSOA 两前端共用同一张表（rtdbd_peers_global.h）。 */

/* v3.12 M3.2 ③：延迟动作队列**进程级单例**（rtdbd_ctx_t 每请求栈上构造，
 * 不能挂 ctx；主循环单线程，零锁）。静态零初始化等价 rtdbd_defer_queue_init()，
 * main 里仍显式调一次以便将来扩展。 */
/* M3.3 切片 C：延迟队列与旧表快照已下沉为 cluster 单例，UDS/VSOA 共用。 */
static uint64_t g_defer_executed = 0;     /* 循环尾真正执行数 */
static uint64_t g_defer_stale = 0;        /* 目标已失效 → no-op 数 */
static uint64_t g_defer_unavailable = 0;  /* 执行器缺失（动作未实现）数 */

/* 全局连接表：启动时按 initial_clients 预创建连接结构，其余槽位首次接入时
 * 按需分配。空闲槽位保留内存（连接高水位），避免反复 accept 造成分配抖动。 */
static uint32_t      g_max_clients = RTDBD_MAX_CLIENTS;
static uint32_t      g_initial_clients = RTDBD_INITIAL_CLIENTS;
static uint32_t      g_initial_sub_cap = RTDBD_SUBTAB_MIN_CAP;
static rtdbd_conn_t* g_conn_pool = NULL;
static rtdbd_conn_t* g_conns[RTDBD_MAX_CLIENTS];
static int           g_conn_high = 0;   /* 最高活跃槽位 + 1；广播/轮询只扫到这里 */

static bool conn_init(rtdbd_conn_t* c)
{
    c->fd = -1;
    c->generation++;
    if (c->generation == 0u) c->generation = 1u; /* 溢出后跳过 0 哨兵 */
    c->session.cred.pid = 0;
    c->session.cred.uid = 0;
    c->session.cred.cred_ok = false;
    c->session.partition = 0;   /* v3.9 T5：连接默认分区复位（断开/复用槽位时清） */
    c->session.nsubs = 0;
    c->session.caps_negotiated = false;
    c->session.snap_active = false;
    c->session.snap_next = 0;
    c->session.snap_emitted = 0;
    c->snap_outq_count = 0;
    if (!c->session.sub.slots) {
        if (!rtdbd_subtab_init(&c->session.sub, g_initial_sub_cap)) return false;
    } else {
        rtdbd_subtab_clear(&c->session.sub);
    }
    c->outq_head  = 0;
    c->outq_tail  = 0;
    c->outq_count = 0;
    c->outq_sent  = 0;
    return true;
}

static rtdbd_conn_t* conn_slot_acquire(int idx)
{
    rtdbd_conn_t* c = g_conns[idx];
    if (!c) {
        if (idx < (int)g_initial_clients) {
            c = &g_conn_pool[idx];
        } else {
            c = (rtdbd_conn_t*)calloc(1, sizeof(*c));
            if (!c) { g_stats.conn_alloc_fail++; return NULL; }
        }
        g_conns[idx] = c;
    }
    if (!conn_init(c)) {
        g_stats.conn_alloc_fail++;
        if (idx >= (int)g_initial_clients) {
            free(c);
            g_conns[idx] = NULL;
        }
        return NULL;
    }
    return c;
}

static void conn_note_closed(int idx)
{
    if (idx + 1 != g_conn_high) return;
    while (g_conn_high > 0) {
        rtdbd_conn_t* c = g_conns[g_conn_high - 1];
        if (c && c->fd >= 0) break;
        g_conn_high--;
    }
}

static void conn_pool_free(void)
{
    for (int i = 0; i < RTDBD_MAX_CLIENTS; ++i) {
        rtdbd_conn_t* c = g_conns[i];
        if (!c) continue;
        rtdbd_subtab_free(&c->session.sub);
        if (i >= (int)g_initial_clients) free(c);
        g_conns[i] = NULL;
    }
    free(g_conn_pool);
    g_conn_pool = NULL;
    g_initial_clients = 0;
    g_initial_sub_cap = RTDBD_SUBTAB_MIN_CAP;
}

static bool conn_pool_init(uint32_t initial_clients, uint32_t initial_subs)
{
    for (int i = 0; i < RTDBD_MAX_CLIENTS; ++i) g_conns[i] = NULL;
    g_conn_high = 0;

    g_initial_clients = initial_clients;
    uint32_t cap = RTDBD_SUBTAB_MIN_CAP;
    while (cap < initial_subs * 2u && cap < RTDBD_SUBTAB_MAX_CAP) cap <<= 1u;
    g_initial_sub_cap = cap;

    g_conn_pool = (rtdbd_conn_t*)calloc(initial_clients, sizeof(*g_conn_pool));
    if (!g_conn_pool) return false;

    for (uint32_t i = 0; i < initial_clients; ++i) {
        g_conns[i] = &g_conn_pool[i];
        if (!conn_init(g_conns[i])) {
            conn_pool_free();
            return false;
        }
    }
    return true;
}

static bool conn_has_sub(const rtdbd_conn_t* c, uint32_t point_id)
{
    return rtdbd_session_subs_contains(&c->session, point_id);
}

static int conn_add_sub(rtdbd_conn_t* c, uint32_t point_id, uint32_t max_subs)
{
    /* session 是订阅状态的唯一真源：有序视图与 RBE 合并表由同一处维护，
     * 两份视图不会漂移。幂等语义与既有 UDS 行为一致（已订阅返回 0，非失败）。 */
    rtdbd_subs_add_result_t r = rtdbd_session_subs_add(&c->session, point_id, max_subs);
    return (r == RTDBD_SUBS_ADD_FAIL) ? -1 : 0;
}

static void conn_del_sub(rtdbd_conn_t* c, uint32_t point_id)
{
    /* 退订同步清 RBE 状态（重新订阅首值必发）+ 从有序视图移除。 */
    rtdbd_session_subs_remove(&c->session, point_id);
}

/* 丢弃某连接的整个出站队列（连接关闭 / flush 失败）。
 * 丢弃量必须并入 notify_drop，否则运维看到 n_writes 在涨、却既没收到通知、
 * notify_drop 又是 0，排查会被直接带偏（不可观测的静默丢失）。 */
static void conn_discard_outq(rtdbd_conn_t* c)
{
    if (c->outq_count > 0) {
        g_stats.notify_drop += c->outq_count;
        /* 丢弃未送达的通知是错误类事件：不计入窗口的话，运维会看到
         * n_writes 在涨、通知收不到、而 health 仍是 OK，排查被带偏。 */
        rtdbd_stats_note_error();
    }
    c->outq_count = 0;
    c->outq_head  = 0;
    c->outq_tail  = 0;
    c->outq_sent  = 0;
    c->session.snap_active = false;
    c->snap_outq_count = 0;
}

/* SET_SUBS 替换订阅集时的软清理：仅复位出站队列指针，**不**计入 notify_drop、
 * **不**调用 rtdbd_stats_note_error()。用于整组替换时丢弃旧快照/待发通知，
 * 这属正常业务流程而非背压丢弃。 */
static void conn_clear_outq_soft(rtdbd_conn_t* c)
{
    c->outq_count = 0;
    c->outq_head  = 0;
    c->outq_tail  = 0;
    c->outq_sent  = 0;
    c->session.snap_active = false;
    c->snap_outq_count = 0;
}

/* 实时帧 = NOTIFY 且未置快照标志；控制/快照帧永不因队列压力淘汰。 */
static bool outq_frame_is_live(const rtdbd_outq_frame_t* f)
{
    return f->opcode == RTDBD_OP_NOTIFY &&
           (f->u.notify.reserved[1] & RTDBD_NOTIFY_F_SNAPSHOT) == 0;
}

static bool outq_frame_is_snapshot(const rtdbd_outq_frame_t* f)
{
    return f->opcode == RTDBD_OP_NOTIFY &&
           (f->u.notify.reserved[1] & RTDBD_NOTIFY_F_SNAPSHOT) != 0;
}

/* 队列满时仅允许淘汰“未开始发送且为实时”的队首。
 * 队首已部分上线时淘汰会破坏帧边界（旧前缀 + 新帧后缀），必须拒绝。 */
static bool outq_make_room(rtdbd_conn_t* c)
{
    if (c->outq_count < RTDBD_OUTQ_CAP) return true;
    if (c->outq_sent != 0) return false;
    if (!outq_frame_is_live(&c->outq[c->outq_head])) return false;

    c->outq_head = (uint16_t)((c->outq_head + 1u) % RTDBD_OUTQ_CAP);
    c->outq_count--;
    g_stats.notify_drop++;
    g_stats.notify_drop_live++;
    rtdbd_stats_note_error();
    return true;
}

static void outq_append(rtdbd_conn_t* c, const rtdbd_outq_frame_t* f)
{
    c->outq[c->outq_tail] = *f;
    c->outq_tail = (uint16_t)((c->outq_tail + 1u) % RTDBD_OUTQ_CAP);
    c->outq_count++;
}

static void outq_push_notify(rtdbd_conn_t* c, const rtdbd_notify_t* nt)
{
    if (!outq_make_room(c)) {
        g_stats.notify_drop++;
        g_stats.notify_drop_live++;
        rtdbd_stats_note_error();
        return;
    }

    rtdbd_outq_frame_t f;
    f.opcode      = RTDBD_OP_NOTIFY;
    f.payload_len = (uint16_t)sizeof(rtdbd_notify_t);
    f.u.notify    = *nt;
    outq_append(c, &f);
    g_stats.n_notifies++;   /* 成功入队计数；丢弃的实时帧不计数 */
}

/* 快照通知与 SNAPSHOT_DONE 走控制帧路径：可淘汰未发送的实时帧，
 * 但绝不淘汰已部分发送的队首，也不互相淘汰。 */
static bool outq_push_control(rtdbd_conn_t* c, const rtdbd_outq_frame_t* f)
{
    if (!outq_make_room(c)) return false;
    outq_append(c, f);
    return true;
}

static bool outq_push_snapshot(rtdbd_conn_t* c, const rtdbd_notify_t* nt)
{
    rtdbd_outq_frame_t f;
    f.opcode      = RTDBD_OP_NOTIFY;
    f.payload_len = (uint16_t)sizeof(rtdbd_notify_t);
    f.u.notify    = *nt;
    f.u.notify.reserved[1] |= RTDBD_NOTIFY_F_SNAPSHOT;

    if (!outq_push_control(c, &f)) {
        g_stats.notify_drop_snapshot++;
        rtdbd_stats_note_error();
        return false;
    }
    c->snap_outq_count++;
    g_stats.n_notifies++;
    return true;
}

/* 快照完成屏障：仅对发过 OP_CAPS 的连接发送。 */
static bool outq_push_done(rtdbd_conn_t* c, uint32_t count)
{
    rtdbd_outq_frame_t f;
    memset(&f, 0, sizeof(f));
    f.opcode      = RTDBD_OP_SNAPSHOT_DONE;
    f.payload_len = (uint16_t)sizeof(rtdbd_snapshot_done_t);
    f.u.done.count = count;
    f.u.done.flags = RTDBD_SNAPSHOT_DONE_F_COMPLETE;
    if (!outq_push_control(c, &f)) {
        g_stats.notify_drop_snapshot++;
        rtdbd_stats_note_error();
        return false;
    }
    return true;
}

/* 排空单个连接的出站队列，**非阻塞**。
 *
 * 用 MSG_DONTWAIT 逐段发送并记录 outq_sent 进度：
 * POLLOUT 就绪只保证发送缓冲有*部分*空间，不保证容纳得下整帧
 * （帧长 44B × CAP 64 = 2816B）。嵌入式（SylixOS）socket 缓冲常只有数 KB，
 * 若沿用阻塞 send_all，单个慢消费者会卡住整个单线程服务端——恰好在 B2
 * 要解决的场景下失效。故此处必须做到「能发多少发多少，剩下下轮再续」。
 *
 * 返回 0 = 已排空或本轮发不动（保留队列待下轮 POLLOUT）；-1 = 连接失效。
 */
static int outq_flush(rtdbd_conn_t* c)
{
    uint8_t  batch[RTDBD_OUTQ_FLUSH_BATCH * RTDBD_NOTIFY_FRAME_LEN];
    uint16_t frame_len[RTDBD_OUTQ_FLUSH_BATCH];

    while (c->outq_count > 0) {
        uint16_t idx = c->outq_head;
        uint16_t nframes = 0;
        size_t   used = 0;

        while (nframes < RTDBD_OUTQ_FLUSH_BATCH && nframes < c->outq_count) {
            const rtdbd_outq_frame_t* f = &c->outq[idx];
            if (f->payload_len > sizeof(f->u)) {
                conn_discard_outq(c);
                g_stats.notify_send_fail++;
                rtdbd_stats_note_error();
                return -1;
            }

            size_t frame_len_bytes = sizeof(rtdbd_req_hdr_t) + f->payload_len;
            rtdbd_req_hdr_t nh;
            memset(&nh, 0, sizeof(nh));
            nh.magic       = RTDBD_MAGIC;
            nh.version     = RTDBD_PROTO_VERSION;
            nh.opcode      = f->opcode;
            nh.payload_len = f->payload_len;
            memcpy(batch + used, &nh, sizeof(nh));
            memcpy(batch + used + sizeof(nh), &f->u, f->payload_len);

            frame_len[nframes] = (uint16_t)frame_len_bytes;
            used += frame_len_bytes;
            nframes++;
            idx = (uint16_t)((idx + 1u) % RTDBD_OUTQ_CAP);
        }

        size_t want = used - c->outq_sent;
        ssize_t n = send(c->fd, batch + c->outq_sent, want, MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;  /* 下轮再试 */
            conn_discard_outq(c);
            g_stats.notify_send_fail++;
            rtdbd_stats_note_error();
            return -1;
        }
        if (n == 0) return 0;   /* 理论上不会：非阻塞 send 返回 0 视为无进展 */

        size_t sent = c->outq_sent + (size_t)n;
        uint16_t consumed = 0;
        while (consumed < nframes && sent >= frame_len[consumed]) {
            const rtdbd_outq_frame_t* f = &c->outq[c->outq_head];
            if (outq_frame_is_snapshot(f) && c->snap_outq_count > 0)
                c->snap_outq_count--;
            c->outq_head = (uint16_t)((c->outq_head + 1u) % RTDBD_OUTQ_CAP);
            c->outq_count--;
            sent -= frame_len[consumed];
            consumed++;
        }
        c->outq_sent = (uint16_t)sent;
        if (c->outq_sent != 0) return 0;   /* 部分发送：下轮续 */
    }
    return 0;
}

/* 写成功后向所有订阅了该点位的连接**入队**变更通知。
 * v3.7 主题A T1：经 RBE 门控——死区未越过则抑制本次入队（值仍已落库）。
 * v3.7 主题B B2：不再阻塞直发，改为入队 + 主循环 POLLOUT flush（背压）。 */
static void notify_broadcast(indurtdb_t* h, rtdbd_conn_t* const* conns, int n,
                             const rtdbd_write_req_t* w,
                             const indurtdb_meta_t* meta)
{
    bool subscribed[RTDBD_MAX_CLIENTS] = {false};
    bool any = false;

    for (int i = 0; i < n; ++i) {
        rtdbd_conn_t* c = conns[i];
        if (!c || c->fd < 0) continue;
        if (!conn_has_sub(c, w->point_id)) continue;
        subscribed[i] = true;
        any = true;
    }
    if (!any) return;

    /* 通知帧组装与 RBE 门控已迁入 transport 无关 dispatch（共享语义）：
     * VSOA 侧须逐连接**定向**投递同一份帧（§8.3-5，禁用 publish），
     * 故帧内容与 RBE 抑制状态机必须两端一致。 */
    rtdbd_notify_t nt;
    if (rtdbd_dispatch_notify(h, w, &nt) != RTDBD_ST_OK) {
        return;
    }

    for (int i = 0; i < n; ++i) {
        if (!subscribed[i]) continue;
        rtdbd_conn_t* c = conns[i];

        /* RBE 门控：死区未越过则抑制本次通知 */
        if (!rtdbd_dispatch_notify_rbe(&c->session.sub, w, meta)) continue;

        outq_push_notify(c, &nt);
    }
}

/* 质量跃迁通知：跳过 RBE，保证 TIMEOUT 一定送达（RBE 只用于值变化门控）。 */
static void notify_quality_transition(rtdbd_conn_t* const* conns, int n, uint32_t point_id)
{
    indurtdb_point_t pt;
    if (indurtdb_h_read_point(g_h, point_id, &pt) != 0) return;
    if (pt.name[0] == '\0') return;

    rtdbd_notify_t nt;
    memset(&nt, 0, sizeof(nt));
    nt.point_id    = point_id;
    nt.type        = pt.type;
    nt.reserved[0] = pt.quality;
    if (pt.type != RTDBD_TYPE_STRING)
        memcpy(&nt.value_bits, &pt.value, sizeof(nt.value_bits));
    nt.timestamp_ns   = pt.timestamp_ns;
    nt.source_ts_ns   = pt.source_timestamp_ns;

    for (int i = 0; i < n; ++i) {
        rtdbd_conn_t* c = conns[i];
        if (!c || c->fd < 0) continue;
        if (!conn_has_sub(c, point_id)) continue;
        outq_push_notify(c, &nt);
    }
}

/* 1 Hz 扫描：标记超时并只对“非 TIMEOUT → TIMEOUT”的跃迁推送。
 * 恢复方向不在此推送；写路径的 notify_broadcast 已带 GOOD。 */
static void scan_timeouts(rtdbd_conn_t* const* conns, int n, uint64_t timeout_ns)
{
    if (g_timeout_disabled) return;

    uint64_t now = mono_now_ns();
    if (now == 0) return;
    if (g_last_scan_mono_ns != 0 &&
        now - g_last_scan_mono_ns < RTDBD_TIMEOUT_SCAN_PERIOD_NS) return;
    g_last_scan_mono_ns = now;

    (void)indurtdb_h_check_timeouts(g_h, timeout_ns);

    for (uint32_t id = 0; id < g_max_points; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) != 0) continue;
        uint8_t q = pt.quality;
        if (INDURTDB_QUALITY_BASE(g_quality[id]) != INDURTDB_QUALITY_TIMEOUT &&
            INDURTDB_QUALITY_BASE(q) == INDURTDB_QUALITY_TIMEOUT) {
            notify_quality_transition(conns, n, id);
        }
        g_quality[id] = q;
    }
}

/* 启动时建立质量基线；无全局/每点超时或超过扫描上限则整体禁用。 */
static void init_timeout_scan(uint64_t timeout_ns)
{
    g_last_scan_mono_ns = mono_now_ns();
    if (g_max_points > RTDBD_TIMEOUT_MAX_POINTS) {
        g_timeout_disabled = true;
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                        "rtdbd: max_points=%u 超过超时扫描上限 %u，超时扫描已禁用",
                        (unsigned)g_max_points,
                        (unsigned)RTDBD_TIMEOUT_MAX_POINTS);
        return;
    }

    bool any_timeout = (timeout_ns != 0);
    for (uint32_t id = 0; id < g_max_points; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) == 0)
            g_quality[id] = pt.quality;
        if (!any_timeout) {
            indurtdb_meta_t m;
            if (indurtdb_h_get_meta(g_h, id, &m) == 0 &&
                (m.flags & INDURTDB_META_FLAG_TIMEOUT)) {
                uint32_t ms = 0;
                memcpy(&ms, m.reserved, sizeof(ms));
                if (ms > 0) any_timeout = true;
            }
        }
    }
    if (!any_timeout) g_timeout_disabled = true;
}

/* v3.7 主题B B1：连接表完整性检查。
 * 空闲槽（fd<0）不应残留任何订阅（否则退订/断开清理有漏，幽灵订阅会持续收通知）；
 * 已连接槽的订阅数不得超过 RTDBD_SUB_MAX。返回 0 = 完好，-1 = 异常。 */
static int conn_table_check(rtdbd_conn_t* const* conns, int n)
{
    for (int i = 0; i < n; ++i) {
        rtdbd_conn_t* c = conns[i];
        if (!c) continue;
        if (c->session.nsubs > RTDBD_SUB_MAX) return -1;
        if (c->fd < 0 && c->session.nsubs != 0) return -1;  /* 空闲槽有残留订阅 */
    }
    return 0;
}

/* v3.7 主题B B1：自检 = 核心段头 + 计数分类（stats.c）。
 * 连接表完整性需连接表指针，由调用点（HEALTH opcode / SIGUSR1 dump，均在
 * conns 作用域内）叠加 conn_table_check()，避免把连接表提升为全局。
 * 结果写入 g_stats.health 并返回 RTDBD_HEALTH_*。 */
int rtdbd_self_check(void)
{
    return rtdbd_self_check_core(g_h);
}

/* v3.9 T5：rtdbd 私有配置校验。
 * 库内 `indurtdb_validate_config` 只有 v1 单例版（内部固定 g_default），无句柄版；
 * 而 T5 已迁移到句柄 API 且**不得改公共 API**，故在 rtdbd 侧用句柄接口复刻其行为：
 * 逐点读回，校验 type/access 合法 + 元数据语义。语义与库内实现等价。
 * 用法不变：返回 INDURTDB_CFG_OK 表示全合法；否则返回错误码并写 *bad_id。 */
static int rtdbd_validate_config(indurtdb_t* h, uint32_t* bad_id,
                                 uint32_t* err_field, const char** err_reason)
{
    if (bad_id)     *bad_id     = 0;
    if (err_field)  *err_field  = INDURTDB_CFG_FLD_NONE;
    if (err_reason) *err_reason = indurtdb_cfg_error_reason(INDURTDB_CFG_OK);

    if (!h || !indurtdb_h_is_initialized(h)) {
        if (err_reason) *err_reason = indurtdb_cfg_error_reason(INDURTDB_CFG_ERR_NULL);
        return INDURTDB_CFG_ERR_NULL;
    }

    for (uint32_t id = 0; id < g_max_points; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(h, id, &pt) != 0) continue;  /* 未注册 */
        if (pt.name[0] == '\0') continue;                      /* 空名视为未注册 */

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
            (void)indurtdb_h_get_meta(h, id, &m);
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

/* 取对端进程凭据（pid / uid），用于鉴权与审计 */
static int peer_cred(int fd, uint32_t* pid, uint32_t* uid)
{
#ifdef INDURTDB_OS_SYLIXOS
    /* SylixOS 无 SO_PEERCRED：UDS 本机连接按 token/策略层鉴权，
     * 凭据
     * 仅用于审计来源标识，不能因为取不到就关闭连接（否则所有 UDS 命令无响应）。 */
    (void)fd;
    *pid = 0u;
    *uid = 0u;
    return 0;
#else
    struct ucred cr;
    socklen_t    len = sizeof(cr);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0) return -1;
    *pid = (uint32_t)cr.pid;
    *uid = (uint32_t)cr.uid;
    return 0;
#endif
}

static int conn_peer_cred(const rtdbd_conn_t* c, uint32_t* pid, uint32_t* uid)
{
    if (!c || !c->session.cred.cred_ok) return -1;
    *pid = c->session.cred.pid;
    *uid = c->session.cred.uid;
    return 0;
}

/* 执行一次点位写入（携带采集时刻）。返回 0 成功，非 0 失败。
 * 同步计算 EURange 量程位并经质量感知入口落值；meta 在返回时填充（供通知侧 RBE 门控复用）。
 *
 * 采集时刻由客户端经协议传入；为 0 表示"未提供"，库侧退化为仅记录入库时刻。 */
/* 返回 0 表示连接可继续保持；非 0 表示需关闭连接 */
/* ---- v3.5 监控只读通道：GET / LIST（读免鉴权） ---- */

/* 读取单点当前值快照；成功返回 0，失败（id 无效/未注册）返回 -1 */
/* 读点位当前值并组装 rtdbd_get_resp_t —— 业务语义已迁入 transport 无关 dispatch
 * （rtdbd_dispatch_get）：UDS 与 VSOA 两前端读同一点位得到字节一致的响应体。
 * 鉴权语义不变：/point/get 属 v3.5 监控只读通道（读免鉴权，同 GET_LOG 定位）。 */
/* h-C 前置：do_list 扫描逻辑已迁入 rtdbd_dispatch_list_snapshot（dispatch.c），
 * UDS op_list 与 VSOA /point/list 共用同一纯函数，删除本处重复实现。 */

/* ---- v3.9 T5：请求上下文 + 分发表 --------------------------------
 * 处理过程需要句柄、policy、audit、连接、连接表、分区白名单；原先
 * handle_request 用一串 `if (opcode==...)` 串起、参数逐层手传。这里把公共
 * 状态收进 rtdbd_ctx_t，各 opcode 处理体抽成 op_* 函数，由 kOps 表按
 * opcode 分发。**纯机械重构**：每个 op_* 的响应状态/负载/发送顺序与原实现
 * 逐字保持，对外契约不变；语义改动仅在新增分区维度处。 */
typedef struct {
    indurtdb_t*            h;       /* v3.9 句柄（分区感知 API 入口） */
    irt_policy_t*          policy;
    irt_audit_t*           audit;
    rtdbd_conn_t*          conn;    /* 当前连接（承载默认分区） */
    rtdbd_conn_t**         conns;   /* 连接表（广播/健康用） */
    int                    nconns;
    const rtdbd_conf_t*    conf;    /* v3.9 分区白名单（可为空配置） */
    uint32_t               max_subs;   /* v3.10：每连接订阅上限（--max-subs） */
    uint32_t               initial_subs; /* v3.11：CAPS 上报的初始订阅容量 */
    uint32_t               max_batch;  /* v3.11：CAPS 上报的批量上限 */
    uint64_t               timeout_ns; /* v3.10：全局默认超时（--timeout-ms 换算） */
    const rtdbd_req_hdr_t* req;     /* 本次请求头（生命周期 = handle_request 栈） */
    rtdbd_resp_hdr_t       resp;    /* 本次响应头（magic/version 已置） */
} rtdbd_ctx_t;

/* 校验单个 point_id 是否可订阅。
 * 返回 0 表示可订阅；否则返回对应的状态码（NOT_FOUND/DENIED/BAD_REQUEST）。
 * 成功时通过输出参数返回 point 的 partition、uid 与点位快照。 */
static int point_subscribable(rtdbd_ctx_t* cx, uint32_t id,
                              uint32_t* out_partition, uint32_t* out_uid,
                              indurtdb_point_t* out_point)
{
    if (id >= g_max_points) return RTDBD_ST_NOT_FOUND;

    indurtdb_point_t pt;
    if (indurtdb_h_read_point(cx->h, id, &pt) != 0) return RTDBD_ST_NOT_FOUND;
    if (pt.name[0] == '\0') return RTDBD_ST_NOT_FOUND;

    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) return RTDBD_ST_INTERNAL;

    /* 鉴权（点位存在性 + 策略 + 点位分区）已迁入 transport 无关 dispatch：
     * VSOA 前端须与 UDS **同一函数**、同一 deny-by-default（§8.3-4）。 */
    uint16_t st = rtdbd_dispatch_subscribe_authz(cx->h, cx->policy, cx->conf, uid, id);
    if (st != RTDBD_ST_OK) return (int)st;

    if (out_partition) *out_partition = pt.partition;
    if (out_uid) *out_uid = uid;
    if (out_point) *out_point = pt;
    return 0;
}

/* 原子替换订阅集：先在临时表中构建完整集合，全部成功后再交换；
 * 任一步失败释放临时表，旧订阅集保持不变。 */
static bool conn_install_subs(rtdbd_conn_t* c, const uint32_t* ids, uint32_t n)
{
    /* 原子替换：session 内部先在临时合并表构建完整集合，全部成功后再交换；
     * 任一步失败释放临时表，旧订阅集保持不变（统计口径与既有实现一致：
     * 一次失败计一次 subs_alloc_fail）。 */
    if (!rtdbd_session_install_subs(&c->session, ids, n)) {
        g_stats.subs_alloc_fail++;
        return false;
    }
    return true;
}

/* 启动快照流：主循环按 64 帧/轮推进，避免一次性占满出站队列。
 * 快照帧上限 767，留出 256 个实时帧 + 1 个控制帧预算。 */
static void conn_start_snapshot(rtdbd_conn_t* c)
{
    c->session.snap_next      = 0;
    c->session.snap_emitted   = 0;
    c->snap_outq_count = 0;
    c->session.snap_active    = true;
}

static void conn_snapshot_pump(rtdbd_conn_t* c, indurtdb_t* h)
{
    if (!c || !c->session.snap_active || c->fd < 0) return;

    uint32_t scanned = 0;
    while (c->session.snap_active && c->session.snap_next < c->session.nsubs &&
           c->snap_outq_count < RTDBD_SNAPSHOT_QUEUE_MAX &&
           scanned < RTDBD_SNAPSHOT_PUMP_BATCH) {
        uint32_t id = c->session.subs[c->session.snap_next++];
        scanned++;

        indurtdb_point_t pt;
        if (indurtdb_h_read_point(h, id, &pt) != 0) continue;
        if (pt.name[0] == '\0') continue;

        indurtdb_meta_t m;
        memset(&m, 0, sizeof(m));
        (void)indurtdb_h_get_meta(h, id, &m);
        double v = 0.0;
        if (pt.type != RTDBD_TYPE_STRING)
            v = indurtdb_value_to_double(pt.type, &pt.value);
        (void)rtdbd_subtab_decide(&c->session.sub, id, v, &m);

        rtdbd_notify_t nt;
        memset(&nt, 0, sizeof(nt));
        nt.point_id     = id;
        nt.type         = pt.type;
        nt.reserved[0]  = pt.quality;
        if (pt.type != RTDBD_TYPE_STRING)
            memcpy(&nt.value_bits, &pt.value, sizeof(nt.value_bits));
        nt.timestamp_ns   = pt.timestamp_ns;
        nt.source_ts_ns   = pt.source_timestamp_ns;

        if (!outq_push_snapshot(c, &nt)) break;
        c->session.snap_emitted++;
    }

    if (c->session.snap_active && c->session.snap_next >= c->session.nsubs) {
        if (c->session.caps_negotiated) {
            if (!outq_push_done(c, c->session.snap_emitted)) return;
            rtdbd_stats_note_caps_only_done(); /* T4c/P9：UDS caps-only DONE 真生产路径 */
        }
        c->session.snap_active = false;
    }
}

/* 处理器签名只带 fd 与上下文；请求头经 cx->req 取。这样分发签名里不会出现
 * 用不到的形参，也就无需以 (void) 消警（工程约定禁 (void) 消警）。 */
typedef int (*rtdbd_handler_fn)(int fd, rtdbd_ctx_t* cx);

static int op_ping(int fd, rtdbd_ctx_t* cx)
{
    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

static int op_audit_dump(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_audit_entry_t out[RTDBD_AUDIT_CAPACITY];
    uint32_t n = irt_audit_dump(cx->audit, out, RTDBD_AUDIT_CAPACITY);

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = n * (uint32_t)sizeof(rtdbd_audit_entry_t);
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    if (n > 0 && send_all(fd, out, cx->resp.payload_len) != 0) return 1;
    return 0;
}

/* 单点写入的公共路径：鉴权 → do_write → 审计/计数。
 * 不发送响应、不广播通知；调用方负责保持既有响应/通知顺序。 */
static uint16_t write_one(rtdbd_ctx_t* cx, const rtdbd_write_req_t* w,
                          uint32_t pid, uint32_t uid, uint32_t partition,
                          indurtdb_meta_t* out_meta)
{
    /* 鉴权 + 落值 + 统计已迁入 transport 无关 dispatch（rtdbd_dispatch_write）：
     * UDS 与 VSOA 两前端用**同一函数**、同一 deny-by-default（§8.3-4），
     * 且写权威路径唯一（§8.3-1）。
     * **审计**是前端特有副作用（依赖前端自己的 audit 对象），故留在 UDS 侧；
     * 变更通知同理留在 op_write（VSOA 侧须定向投递，§8.3-5）。
     * 顺序说明：原实现为「落值 → 审计 → n_writes++」，现为「落值 → n_writes++（dispatch
     * 内）→ 审计」。二者无因果依赖（irt_audit_record 无返回值、不影响统计），故
     * 可观测行为不变。 */
    uint16_t st = rtdbd_dispatch_write(cx->h, cx->policy, cx->conf, w,
                                       uid, partition, out_meta);
    if (st == RTDBD_ST_OK) {
        irt_audit_record(cx->audit, pid, uid, partition, w->point_id, now_ns());
    }
    return st;
}

static int op_write(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_write_req_t w;
    if (cx->req->payload_len != sizeof(w) || recv_all(fd, &w, sizeof(w)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) {
        cx->resp.status      = RTDBD_ST_INTERNAL;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* 鉴权：deny by default。分区取连接默认值（OP_SELECT 设置，T5）。 */
    indurtdb_meta_t m;
    uint16_t st = write_one(cx, &w, pid, uid, cx->conn->session.partition, &m);
    cx->resp.status      = st;
    cx->resp.payload_len = 0;
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    if (st != RTDBD_ST_OK) return 0;

    /* 变更通知：写成功后广播给订阅者（含写者自身，若它也订阅了）；RBE 门控在内部 */
    notify_broadcast(cx->h, cx->conns, cx->nconns, &w, &m);
    return 0;
}

/* ---- v3.11 BATCH_READ：count 个点，逐项返回 status + GET 结果 ---- */
static int op_batch_read(int fd, rtdbd_ctx_t* cx)
{
    uint32_t count = 0;
    if (cx->req->payload_len < sizeof(count) ||
        recv_all(fd, &count, sizeof(count)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    if (count == 0 || count > cx->max_batch || count > RTDBD_BATCH_MAX ||
        cx->req->payload_len != sizeof(count) + count * sizeof(uint32_t)) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;  /* 负载未读，关闭连接避免流错位 */
    }

    g_stats.n_batch_read_reqs++;
    uint32_t out_count = count;
    memcpy(g_batch_read_resp, &out_count, sizeof(out_count));
    rtdbd_batch_read_item_t* out =
        (rtdbd_batch_read_item_t*)(g_batch_read_resp + sizeof(out_count));

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = 0;
        if (recv_all(fd, &id, sizeof(id)) != 0) return 1;

        memset(&out[i], 0, sizeof(out[i]));
        out[i].point_id = id;
        uint8_t item_buf[sizeof(rtdbd_get_resp_t)];
        size_t item_len = 0;
        if (rtdbd_dispatch_get(cx->h, id, item_buf, sizeof(item_buf), &item_len) != RTDBD_ST_OK) {
            out[i].status = RTDBD_ST_NOT_FOUND;
            memset(&out[i].value, 0, sizeof(out[i].value));
        } else {
            memcpy(&out[i].value, item_buf, sizeof(out[i].value));
            out[i].status = RTDBD_ST_OK;
        }
    }

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = sizeof(out_count) +
                           count * (uint32_t)sizeof(rtdbd_batch_read_item_t);
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, g_batch_read_resp, cx->resp.payload_len);
}

/* ---- v3.11 BATCH_WRITE：跨分区逐项鉴权，部分失败不回滚 ---- */
static int op_batch_write(int fd, rtdbd_ctx_t* cx)
{
    uint32_t count = 0;
    if (cx->req->payload_len < sizeof(count) ||
        recv_all(fd, &count, sizeof(count)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    if (count == 0 || count > cx->max_batch || count > RTDBD_BATCH_MAX ||
        cx->req->payload_len != sizeof(count) + count * sizeof(rtdbd_write_req_t)) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;  /* 负载未读，关闭连接避免流错位 */
    }

    uint32_t req_bytes = count * (uint32_t)sizeof(rtdbd_write_req_t);
    memcpy(g_batch_write_req, &count, sizeof(count));
    if (recv_all(fd, g_batch_write_req + sizeof(count), req_bytes) != 0) return 1;

    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) {
        cx->resp.status      = RTDBD_ST_INTERNAL;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    g_stats.n_batch_write_reqs++;
    uint32_t out_count = count;
    memcpy(g_batch_write_resp, &out_count, sizeof(out_count));
    rtdbd_batch_write_item_t* out =
        (rtdbd_batch_write_item_t*)(g_batch_write_resp + sizeof(out_count));
    const rtdbd_write_req_t* req =
        (const rtdbd_write_req_t*)(g_batch_write_req + sizeof(count));

    for (uint32_t i = 0; i < count; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].point_id = req[i].point_id;

        indurtdb_point_t pt;
        if (req[i].point_id >= g_max_points ||
            indurtdb_h_read_point(cx->h, req[i].point_id, &pt) != 0 ||
            pt.name[0] == '\0') {
            out[i].status = RTDBD_ST_NOT_FOUND;
            continue;
        }

        indurtdb_meta_t m;
        out[i].status = write_one(cx, &req[i], pid, uid, pt.partition, &m);
        if (out[i].status == RTDBD_ST_OK)
            notify_broadcast(cx->h, cx->conns, cx->nconns, &req[i], &m);
    }

    cx->resp.status      = RTDBD_ST_OK;  /* 整包成功；逐项状态在 item.status */
    cx->resp.payload_len = sizeof(out_count) +
                           count * (uint32_t)sizeof(rtdbd_batch_write_item_t);
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, g_batch_write_resp, cx->resp.payload_len);
}

static int op_subscribe(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_sub_req_t s;
    if (cx->req->payload_len != sizeof(s) || recv_all(fd, &s, sizeof(s)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    if (cx->req->opcode == RTDBD_OP_SUBSCRIBE) {
        /* 校验：点位已注册、策略允许、分区白名单允许、未超 max_subs */
        int rc = point_subscribable(cx, s.point_id, NULL, NULL, NULL);
        if (rc != 0) {
            cx->resp.status      = (uint16_t)rc;
            cx->resp.payload_len = 0;
            return send_all(fd, &cx->resp, sizeof(cx->resp));
        }
        rc = conn_add_sub(cx->conn, s.point_id, cx->max_subs);
        cx->resp.status      = (rc == 0) ? RTDBD_ST_OK : RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    } else {
        /* UNSUBSCRIBE：无需校验，直接删除 */
        conn_del_sub(cx->conn, s.point_id);
        cx->resp.status      = RTDBD_ST_OK;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
}

/* ---- v3.4 T9：按名查找（读，无需鉴权）；v3.9：名字域为 (partition, name) ---- */
static int op_find_by_name(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_find_req_t f;
    if (cx->req->payload_len != sizeof(f) || recv_all(fd, &f, sizeof(f)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    f.name[sizeof(f.name) - 1] = '\0';

    /* h-C 前置：核心语义走共享纯函数（与 VSOA 同一函数、错误码一致）。 */
    uint32_t found_id = 0;
    uint16_t pst = rtdbd_dispatch_find(cx->h, cx->conf, f.partition, f.name, &found_id);
    if (pst != RTDBD_ST_OK) {
        cx->resp.status      = (uint8_t)pst;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }

    rtdbd_find_resp_t r;
    memset(&r, 0, sizeof(r));
    r.point_id = found_id;
    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = (uint32_t)sizeof(r);
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, &r, sizeof(r));
}

/* ---- v3.4 T9：读取元数据（读，无需鉴权） ---- */
static int op_get_meta(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_meta_req_t m;
    if (cx->req->payload_len != sizeof(m) || recv_all(fd, &m, sizeof(m)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* h-C 前置：核心语义走共享纯函数；rtdbd_meta_payload_t 与库结构逐字节同尺寸
     * （本文件 :47 static_assert），故响应字节不变。 */
    rtdbd_meta_payload_t meta;
    memset(&meta, 0, sizeof(meta));
    uint16_t pst = rtdbd_dispatch_meta(cx->h, m.point_id, &meta);
    if (pst != RTDBD_ST_OK) {
        cx->resp.status      = (uint8_t)pst;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = (uint32_t)sizeof(meta);
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, &meta, sizeof(meta));
}

/* ---- v3.4 T9：写入元数据（管控写，须鉴权） ---- */
static int op_set_meta(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_set_meta_req_t s;
    if (cx->req->payload_len != sizeof(s) || recv_all(fd, &s, sizeof(s)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) {
        cx->resp.status      = RTDBD_ST_INTERNAL;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* 鉴权：deny by default；元数据写入属管控操作。分区取连接默认值（T5）。 */
    uint32_t partition = cx->conn->session.partition;
    if (!irt_policy_allows(cx->policy, uid, partition, s.point_id)) {
        cx->resp.status      = RTDBD_ST_DENIED;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    if (!rtdbd_conf_partition_allowed(cx->conf, partition)) {
        cx->resp.status      = RTDBD_ST_DENIED;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }

    indurtdb_meta_t m;
    memcpy(&m, &s.meta, sizeof(m)); /* 线结构 → 库结构（布局一致） */
    int rc = indurtdb_h_set_meta(cx->h, s.point_id, &m);
    if (rc == INDURTDB_ERR_NOT_FOUND) {
        cx->resp.status      = RTDBD_ST_NOT_FOUND;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    if (rc == INDURTDB_ERR_ARG) {   /* 越界 id 属请求错误，非"未找到" */
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    if (rc != 0) {
        cx->resp.status      = RTDBD_ST_INTERNAL;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }

    irt_audit_record(cx->audit, pid, uid, partition, s.point_id, now_ns());
    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

/* ---- v3.6 管控写通道：点位 CRUD（管控写，须鉴权，deny by default）
 *      v3.9：以请求携带的 partition 为目标分区（(partition,name) 唯一键） ---- */
static int op_create_point(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_create_req_t c;
    if (cx->req->payload_len != sizeof(c) || recv_all(fd, &c, sizeof(c)) != 0) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST; cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp)); return 1;
    }
    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) {
        cx->resp.status = RTDBD_ST_INTERNAL; cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp)); return 1;
    }
    if (!irt_policy_allows(cx->policy, uid, c.partition, c.point_id)) {
        cx->resp.status = RTDBD_ST_DENIED; cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    if (!rtdbd_conf_partition_allowed(cx->conf, c.partition)) {
        cx->resp.status = RTDBD_ST_DENIED; cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    c.name[sizeof(c.name) - 1] = '\0';
    int rc = indurtdb_h_create_point_in(cx->h, c.partition, c.point_id, c.name, c.type, c.access);
    if (rc == INDURTDB_ERR_ARG || rc == INDURTDB_ERR_FULL)
        cx->resp.status = RTDBD_ST_BAD_REQUEST;
    else if (rc == INDURTDB_ERR_NOT_FOUND)
        cx->resp.status = RTDBD_ST_NOT_FOUND;
    else if (rc != 0)
        cx->resp.status = RTDBD_ST_INTERNAL;
    else {
        irt_audit_record(cx->audit, pid, uid, c.partition, c.point_id, now_ns());
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "create point id=%u name=%s partition=%u (uid=%u)",
                        c.point_id, c.name, c.partition, uid);
        cx->resp.status = RTDBD_ST_OK;
    }
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

static int op_delete_point(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_delete_req_t d;
    if (cx->req->payload_len != sizeof(d) || recv_all(fd, &d, sizeof(d)) != 0) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST; cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp)); return 1;
    }
    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) {
        cx->resp.status = RTDBD_ST_INTERNAL; cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp)); return 1;
    }
    if (!irt_policy_allows(cx->policy, uid, d.partition, d.point_id)) {
        cx->resp.status = RTDBD_ST_DENIED; cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    if (!rtdbd_conf_partition_allowed(cx->conf, d.partition)) {
        cx->resp.status = RTDBD_ST_DENIED; cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    int rc = indurtdb_h_delete_point_in(cx->h, d.partition, d.point_id);
    if (rc == INDURTDB_ERR_NOT_FOUND)
        cx->resp.status = RTDBD_ST_NOT_FOUND;
    else if (rc == INDURTDB_ERR_ARG)
        cx->resp.status = RTDBD_ST_BAD_REQUEST;
    else if (rc != 0)
        cx->resp.status = RTDBD_ST_INTERNAL;
    else {
        irt_audit_record(cx->audit, pid, uid, d.partition, d.point_id, now_ns());
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "delete point id=%u partition=%u (uid=%u)",
                        d.point_id, d.partition, uid);
        cx->resp.status = RTDBD_ST_OK;
    }
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

static int op_rename_point(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_rename_req_t r;
    if (cx->req->payload_len != sizeof(r) || recv_all(fd, &r, sizeof(r)) != 0) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST; cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp)); return 1;
    }
    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) {
        cx->resp.status = RTDBD_ST_INTERNAL; cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp)); return 1;
    }
    if (!irt_policy_allows(cx->policy, uid, r.partition, r.point_id)) {
        cx->resp.status = RTDBD_ST_DENIED; cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    if (!rtdbd_conf_partition_allowed(cx->conf, r.partition)) {
        cx->resp.status = RTDBD_ST_DENIED; cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    r.name[sizeof(r.name) - 1] = '\0';
    int rc = indurtdb_h_rename_point_in(cx->h, r.partition, r.point_id, r.name);
    if (rc == INDURTDB_ERR_NOT_FOUND)
        cx->resp.status = RTDBD_ST_NOT_FOUND;
    else if (rc == INDURTDB_ERR_ARG || rc == INDURTDB_ERR_FULL)
        cx->resp.status = RTDBD_ST_BAD_REQUEST;
    else if (rc != 0)
        cx->resp.status = RTDBD_ST_INTERNAL;
    else {
        irt_audit_record(cx->audit, pid, uid, r.partition, r.point_id, now_ns());
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "rename point id=%u -> %s partition=%u (uid=%u)",
                        r.point_id, r.name, r.partition, uid);
        cx->resp.status = RTDBD_ST_OK;
    }
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

/* ---- v3.5 监控：读取单点当前值（读，无需鉴权） ---- */
static int op_get(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_get_req_t g;
    if (cx->req->payload_len != sizeof(g) || recv_all(fd, &g, sizeof(g)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    uint8_t get_buf[sizeof(rtdbd_get_resp_t)];
    size_t get_len = 0;
    if (rtdbd_dispatch_get(cx->h, g.point_id, get_buf, sizeof(get_buf), &get_len) != RTDBD_ST_OK) {
        cx->resp.status      = RTDBD_ST_NOT_FOUND; /* 越界/未注册均按未找到 */
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = (uint32_t)get_len;
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, get_buf, get_len);
}

/* ---- v3.5 监控：枚举已注册点位（读，无需鉴权）；v3.9：按分区过滤 ---- */
static int op_list(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_list_req_t l;
    if (cx->req->payload_len != sizeof(l) || recv_all(fd, &l, sizeof(l)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* h-C 前置：白名单 + do_list 扫描统一走共享纯函数（max_points 注入），
     * UDS 传原 g_max_points 与 g_list_buf 容量，输出字节不变。 */
    size_t len = 0;
    uint16_t pst = rtdbd_dispatch_list_snapshot(cx->h, cx->conf, l.partition,
                                                l.max, l.offset, g_max_points,
                                                g_list_buf, sizeof(g_list_buf), &len);
    cx->resp.status      = (uint8_t)pst;
    cx->resp.payload_len = (uint32_t)len;
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    if (len > 0 && send_all(fd, g_list_buf, len) != 0) return 1;
    return 0;
}

/* ---- v3.6 运行日志（只读；与 AUDIT_DUMP 同类，无点位维度故不按 point 鉴权） ---- */
static int op_get_log(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_log_req_t q;
    if (cx->req->payload_len != sizeof(q) || recv_all(fd, &q, sizeof(q)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    /* h-C 前置：日志环形快照走共享纯函数（logbuf 指针注入），单页快照无游标。
     * UDS 传 g_log_out 容量 16384B（128 条），max 语义与输出不变。 */
    size_t len = 0;
    uint16_t pst = rtdbd_dispatch_log_snapshot(&g_logbuf, q.max,
                                               (uint8_t *)g_log_out, sizeof(g_log_out), &len);
    cx->resp.status      = (uint8_t)pst;
    cx->resp.payload_len = (uint32_t)len;
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    if (len > 0 && send_all(fd, g_log_out, cx->resp.payload_len) != 0) return 1;
    return 0;
}

/* ---- v3.7 主题B B1：健康快照（只读、免鉴权，同 GET_LOG 定位） ---- */
static int op_health(int fd, rtdbd_ctx_t* cx)
{
    if (cx->req->payload_len != 0) {
        g_stats.decode_fail++;
        rtdbd_stats_note_error();
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* h-B：72B 健康快照走共享真纯函数（所有时变/传输输入由本调用方注入）。
     * UDS 侧语义保持：self_check_core 刷新核心段+计数分类+uptime；连接表完整性
     * 由 conn_table_check 注入布尔（异常抬 UNHEALTHY，并写回 g_stats.health 供
     * 运维/SIGUSR1 dump 读取——纯函数本身不碰全局）。 */
    int health = rtdbd_self_check_core(cx->h);
    bool conn_table_ok = (conn_table_check(cx->conns, (int)g_max_clients) == 0);
    if (!conn_table_ok && health != RTDBD_HEALTH_UNHEALTHY) {
        g_stats.health = RTDBD_HEALTH_UNHEALTHY;
    }
    rtdbd_health_counts_t counts;
    memset(&counts, 0, sizeof(counts));
    counts.n_writes         = g_stats.n_writes;
    counts.n_notifies       = g_stats.n_notifies;
    counts.decode_fail      = g_stats.decode_fail;
    counts.write_rejected   = g_stats.write_rejected;
    counts.write_error      = g_stats.write_error;
    counts.notify_drop      = g_stats.notify_drop;
    counts.notify_send_fail = g_stats.notify_send_fail;
    counts.uptime_ns        = g_stats.uptime_ns;
    uint32_t nc = 0;
    for (int i = 0; i < cx->nconns; ++i) {
        rtdbd_conn_t* c = cx->conns[i];
        if (c && c->fd >= 0) nc++;
    }
    rtdbd_health_t h;
    rtdbd_dispatch_health_fill(health, &counts, nc, conn_table_ok, &h);

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = (uint32_t)sizeof(h);
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, &h, sizeof(h));
}

/* ---- v3.9 T5：选择连接默认分区（uint32 负载，白名单校验） ----
 * 成功：更新 conn->session.partition 并回 OK；分区非法：回 DENIED **不改**连接状态。
 * 负载长度错误同其它 op 的 BAD_REQUEST：回包后关闭连接（返回 1）。 */
static int op_select(int fd, rtdbd_ctx_t* cx)
{
    if (cx->req->payload_len != sizeof(uint32_t)) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    uint32_t p = 0;
    if (recv_all(fd, &p, sizeof(p)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    if (!rtdbd_conf_partition_allowed(cx->conf, p)) {
        cx->resp.status      = RTDBD_ST_DENIED;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    cx->conn->session.partition = p;
    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

/* ---- v3.11：能力协商。空请求；成功后本连接才接收 SNAPSHOT_DONE。 ---- */
static int op_caps(int fd, rtdbd_ctx_t* cx)
{
    if (cx->req->payload_len != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* 业务语义已迁入 transport 无关 dispatch：UDS 与 VSOA 两前端调用**同一**
     * 实现，故 /caps 的 32B 响应体在两端字节一致（§8.3-3 / §7.4）。 */
    rtdbd_dispatch_cfg_t cfg;
    cfg.max_clients           = g_max_clients;
    cfg.initial_clients       = g_initial_clients;
    cfg.max_subs_per_conn     = cx->max_subs;
    cfg.initial_subs_per_conn = cx->initial_subs;
    cfg.max_batch             = cx->max_batch;

    uint8_t caps_buf[sizeof(rtdbd_caps_t)];
    size_t caps_len = 0;
    uint16_t caps_st = rtdbd_dispatch_caps(&cfg, caps_buf, sizeof(caps_buf), &caps_len);
    if (caps_st != RTDBD_ST_OK) {
        cx->resp.status      = caps_st;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = (uint32_t)caps_len;
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    if (send_all(fd, caps_buf, caps_len) != 0) return 1;
    if (!cx->conn->session.caps_negotiated) rtdbd_stats_note_caps_reset_ok();
    cx->conn->session.caps_negotiated = true;
    return 0;
}

/* ---- v3.10 T4：SET_SUBS 批量订阅整组替换 + 当前值快照 ----
 * 请求：u32 count; u32 ids[count]
 * 响应：空负载，status=OK 表示成功
 * 成功后：清空出站队列（不计 notify_drop），替换订阅集，按 id 升序推送快照 NOTIFY
 * 失败：旧订阅集保持不变，返回对应错误码 */
static int cmp_u32_asc(const void* a, const void* b)
{
    uint32_t x = *(const uint32_t*)a;
    uint32_t y = *(const uint32_t*)b;
    return (x > y) - (x < y);
}

static int op_set_subs(int fd, rtdbd_ctx_t* cx)
{
    /* 最小负载：4 字节 count；超过 4+4*RTDBD_SET_SUBS_MAX 直接断连
     * （无法安全 drain，也避免恶意超大 payload 让服务端空读）。 */
    if (cx->req->payload_len < 4 ||
        cx->req->payload_len > 4 + 4 * RTDBD_SET_SUBS_MAX) return 1;

    uint32_t count = 0;
    if (recv_all(fd, &count, sizeof(count)) != 0) {
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* count 超过单次 SET_SUBS 上限 */
    if (count > RTDBD_SET_SUBS_MAX) {
        /* 安全 drain 剩余 payload */
        uint8_t drain_buf[256];
        uint32_t remaining = cx->req->payload_len - 4;
        while (remaining > 0) {
            uint32_t chunk = remaining > sizeof(drain_buf) ? sizeof(drain_buf) : remaining;
            if (recv_all(fd, drain_buf, chunk) != 0) break;
            remaining -= chunk;
        }
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* payload_len 必须精确匹配 4 + 4*count */
    uint32_t expected_len = 4 + 4 * count;
    if (cx->req->payload_len != expected_len) {
        /* 安全 drain */
        uint8_t drain_buf[256];
        uint32_t remaining = cx->req->payload_len - 4;
        while (remaining > 0) {
            uint32_t chunk = remaining > sizeof(drain_buf) ? sizeof(drain_buf) : remaining;
            if (recv_all(fd, drain_buf, chunk) != 0) break;
            remaining -= chunk;
        }
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }

    /* count 超过连接订阅上限 */
    if (count > cx->max_subs) {
        uint8_t drain_buf[256];
        uint32_t remaining = cx->req->payload_len - 4;
        while (remaining > 0) {
            uint32_t chunk = remaining > sizeof(drain_buf) ? sizeof(drain_buf) : remaining;
            if (recv_all(fd, drain_buf, chunk) != 0) break;
            remaining -= chunk;
        }
        cx->resp.status      = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 0;  /* 保持连接，旧订阅不变 */
    }

    /* 读取所有 id 到静态缓冲 */
    for (uint32_t i = 0; i < count; ++i) {
        if (recv_all(fd, &g_set_subs_ids[i], sizeof(uint32_t)) != 0) {
            cx->resp.status      = RTDBD_ST_BAD_REQUEST;
            cx->resp.payload_len = 0;
            (void)send_all(fd, &cx->resp, sizeof(cx->resp));
            return 1;
        }
    }

    /* 排序后相邻去重：10k 订阅下 O(n log n)，避免 O(n^2) 卡住单线程服务端。 */
    qsort(g_set_subs_ids, count, sizeof(uint32_t), cmp_u32_asc);
    for (uint32_t i = 1; i < count; ++i) {
        if (g_set_subs_ids[i] == g_set_subs_ids[i - 1]) {
            cx->resp.status      = RTDBD_ST_BAD_REQUEST;
            cx->resp.payload_len = 0;
            (void)send_all(fd, &cx->resp, sizeof(cx->resp));
            return 0;  /* 旧订阅不变 */
        }
    }

    /* 逐个校验每个 id（注册/策略/分区白名单） */
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = g_set_subs_ids[i];
        int rc = point_subscribable(cx, id, NULL, NULL, NULL);
        if (rc != 0) {
            cx->resp.status      = (uint16_t)rc;
            cx->resp.payload_len = 0;
            (void)send_all(fd, &cx->resp, sizeof(cx->resp));
            return 0;  /* 旧订阅不变 */
        }
    }

    /* 全部校验通过：原子替换订阅集，再取消旧队列并启动流式快照。 */
    if (!conn_install_subs(cx->conn, g_set_subs_ids, count)) {
        cx->resp.status      = RTDBD_ST_NO_MEM;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    conn_clear_outq_soft(cx->conn);
    conn_start_snapshot(cx->conn);

    cx->resp.status      = RTDBD_ST_OK;
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

/* ---- v3.12 M3.2 ②：成员管控 opcode 23/24（尾部可加，既有 22 个零改动） ----
 * 鉴权模板照 op_set_meta：SO_PEERCRED + irt_policy_allows + conf_partition_allowed，
 * deny-by-default；成员管控无点位维度，用 point_id=0 作管控哨兵。
 * 请求/响应同为 rtdbd_peers_resp_t（4104B 定长，protocol.h 已锁布局）。
 */
static int peers_authz(rtdbd_ctx_t* cx, uint32_t* out_pid, uint32_t* out_uid,
                       uint32_t* out_partition)
{
    uint32_t pid = 0, uid = 0;
    if (conn_peer_cred(cx->conn, &pid, &uid) != 0) return RTDBD_ST_INTERNAL;
    uint32_t partition = cx->conn->session.partition;
    if (!irt_policy_allows(cx->policy, uid, partition, 0)) return RTDBD_ST_DENIED;
    if (!rtdbd_conf_partition_allowed(cx->conf, partition)) return RTDBD_ST_DENIED;
    if (out_pid) *out_pid = pid;
    if (out_uid) *out_uid = uid;
    if (out_partition) *out_partition = partition;
    return RTDBD_ST_OK;
}

static int op_set_peers(int fd, rtdbd_ctx_t* cx)
{
    static rtdbd_peers_resp_t req; /* 4104B：静态缓冲，主循环单线程 */
    if (cx->req->payload_len != sizeof(req) || recv_all(fd, &req, sizeof(req)) != 0) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    if (req.count > RTDBD_PEER_MAX) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    uint32_t pid = 0, uid = 0, partition = 0;
    uint16_t st = (uint16_t)peers_authz(cx, &pid, &uid, &partition);
    if (st != RTDBD_ST_OK) {
        cx->resp.status = st;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    /* M3.3 切片 C：UDS 与 VSOA 共用**同一**整组替换 + diff 入队实现，
     * 避免两前端出现两套成员表语义（§8.3-3 共享业务语义）。 */
    if (rtdbd_peers_apply_set(req.peers, req.count) != 0) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST;  /* 失败旧表不变 */
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    irt_audit_record(cx->audit, pid, uid, partition, 0, now_ns());
    cx->resp.status = RTDBD_ST_OK;
    cx->resp.payload_len = 0;
    return send_all(fd, &cx->resp, sizeof(cx->resp));
}

static int op_get_peers(int fd, rtdbd_ctx_t* cx)
{
    if (cx->req->payload_len != 0) {
        cx->resp.status = RTDBD_ST_BAD_REQUEST;
        cx->resp.payload_len = 0;
        (void)send_all(fd, &cx->resp, sizeof(cx->resp));
        return 1;
    }
    uint16_t st = (uint16_t)peers_authz(cx, NULL, NULL, NULL);
    if (st != RTDBD_ST_OK) {
        cx->resp.status = st;
        cx->resp.payload_len = 0;
        return send_all(fd, &cx->resp, sizeof(cx->resp));
    }
    rtdbd_peer_table_t *tbl = rtdbd_peers_global();
    static rtdbd_peers_resp_t out;
    memset(&out, 0, sizeof(out));
    out.count = tbl->count;
    if (out.count > 0) {
        memcpy(out.peers, tbl->peers, (size_t)out.count * sizeof(rtdbd_peer_t));
    }
    cx->resp.status = RTDBD_ST_OK;
    cx->resp.payload_len = (uint32_t)sizeof(out); /* 照 op_list：12B 头 + 定长体 */
    if (send_all(fd, &cx->resp, sizeof(cx->resp)) != 0) return 1;
    return send_all(fd, &out, sizeof(out));
}

/* opcode → 处理器。查找失败 = 未知 opcode → BAD_REQUEST + 关连接（同 v2 行为）。 */
static const struct {
    uint16_t         op;
    rtdbd_handler_fn fn;
} kOps[] = {
    { RTDBD_OP_PING,         op_ping         },
    { RTDBD_OP_WRITE,        op_write        },
    { RTDBD_OP_SUBSCRIBE,    op_subscribe    },
    { RTDBD_OP_UNSUBSCRIBE,  op_subscribe    },   /* 同处理器内按 opcode 分派 */
    { RTDBD_OP_AUDIT_DUMP,   op_audit_dump   },
    { RTDBD_OP_FIND_BY_NAME, op_find_by_name },
    { RTDBD_OP_GET_META,     op_get_meta     },
    { RTDBD_OP_SET_META,     op_set_meta     },
    { RTDBD_OP_CREATE_POINT, op_create_point },
    { RTDBD_OP_DELETE_POINT, op_delete_point },
    { RTDBD_OP_RENAME_POINT, op_rename_point },
    { RTDBD_OP_GET,          op_get          },
    { RTDBD_OP_BATCH_READ,   op_batch_read   },
    { RTDBD_OP_BATCH_WRITE,  op_batch_write  },
    { RTDBD_OP_LIST,         op_list         },
    { RTDBD_OP_GET_LOG,      op_get_log      },
    { RTDBD_OP_HEALTH,       op_health       },
    { RTDBD_OP_SELECT,       op_select       },
    { RTDBD_OP_SET_SUBS,     op_set_subs     },
    { RTDBD_OP_CAPS,         op_caps         },
    { RTDBD_OP_SET_PEERS,    op_set_peers    },   /* v3.12 尾部可加，旧客户端无感知 */
    { RTDBD_OP_GET_PEERS,    op_get_peers    },
};

static int handle_request(int fd, rtdbd_ctx_t* cx)
{
    rtdbd_req_hdr_t req;
    if (recv_all(fd, &req, sizeof(req)) != 0) return 1;

    if (req.magic != RTDBD_MAGIC || req.version != RTDBD_PROTO_VERSION) {
        /* 版本不匹配：不静默，直接关闭连接 */
        g_stats.decode_fail++;
        rtdbd_stats_note_error();
        return 1;
    }

    cx->req = &req;
    memset(&cx->resp, 0, sizeof(cx->resp));
    cx->resp.magic   = RTDBD_MAGIC;
    cx->resp.version = RTDBD_PROTO_VERSION;

    for (size_t i = 0; i < sizeof(kOps) / sizeof(kOps[0]); ++i) {
        if (kOps[i].op == req.opcode) return kOps[i].fn(fd, cx);
    }

    cx->resp.status      = RTDBD_ST_BAD_REQUEST;
    cx->resp.payload_len = 0;
    (void)send_all(fd, &cx->resp, sizeof(cx->resp));
    return 1;
}

/* v3.12 G2：supervisor（-S 模式）依赖 fork/execv/waitpid + /proc/self/exe，
 * SylixOS 无 fork（G1 实证），整段条件编译隔离；Linux 分支行为零变化。 */
#ifdef INDURTDB_OS_LINUX
/* 写 worker pid 文件，供运维与测试观测当前 worker */
static void write_pidfile(const char* path, pid_t pid)
{
    if (!path) return;
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%d\n", (int)pid);
    fclose(f);
}

/* 终止并回收一个子进程：SIGTERM → 有界等待 → 超时 SIGKILL → 最终回收。
 *
 * 为什么不能只发 SIGTERM 就走：worker 可能正阻塞在 recv_all() 里，而
 * recv_all 的 EINTR 分支是 `continue` 重试 recv、并不检查 g_stop——
 * 此时 SIGTERM 只是打断了 recv，进程根本不会回到 poll 循环去看 g_stop，
 * 于是**永远不退出**而成孤儿（占着 shm 段、socket，且继承的 stdout/stderr
 * 管道写端不关闭，会把等 EOF 的调用方永久挂住）。故必须 SIGKILL 兜底。
 *
 * 返回 0 = 已确认回收；-1 = 仍无法回收（ECHILD 等，视为已不存在）。 */
static int terminate_and_reap(pid_t pid)
{
    if (pid <= 0) return -1;

    /* 先试 SIGTERM，给优雅退出（排空出站队列）的机会。
     * 轮询用指数退避而非固定 10ms×200：绝大多数 worker 会在几十毫秒内退出，
     * 固定 2s 预算会把每个"停止 supervisor"的动作都拖慢 2 秒（实测让
     * test_rtdbd_recovery 从 67ms 涨到 15s），故总预算压到 500ms。 */
    kill(pid, SIGTERM);
    {
        int waited_us = 0;
        int step_us   = 200;   /* 0.2ms → 1ms → 5ms → 10ms … */
        while (waited_us < 500000) {
            int st = 0;
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid) return 0;                    /* 已回收 */
            if (r < 0 && errno == ECHILD) return -1;   /* 已不存在 */
            usleep((useconds_t)step_us);
            waited_us += step_us;
            if (step_us < 10000) step_us *= 5;
        }
    }

    /* 仍不退出（阻塞在 recv / 排空卡住）→ SIGKILL 强退并阻塞回收 */
    kill(pid, SIGKILL);
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, 0);
        if (r == pid) return 0;
        if (r < 0 && errno == EINTR) continue;
        return -1;                             /* ECHILD：已不存在 */
    }
}

/* ---- supervisor：worker 挂了立刻拉起，实现"马上起来继续运行"（T2） ----
 * 用 fork + execv 自身（去掉 --supervise）的方式拉起 worker，
 * 保证每次都是干净的进程，避免残留状态。
 */
static int supervise_loop(int argc, char** argv, const char* pidfile,
                          const char* sock_path)
{
    /* 不用 SA_RESTART：确保 SIGTERM 能打断 waitpid */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);   /* 仅置标志：避免 SIGUSR1 默认终止掉 supervisor */
    signal(SIGPIPE, SIG_IGN);

    /* 构造 worker 参数：去掉 --supervise / --pidfile */
    char* wargv[32];
    int   n = 0;
    wargv[n++] = (char*)"/proc/self/exe";
    for (int i = 1; i < argc && n < 31; ++i) {
        if (strcmp(argv[i], "--supervise") == 0) continue;
        if (strcmp(argv[i], "--pidfile") == 0) { i++; continue; }
        wargv[n++] = argv[i];
    }
    wargv[n] = NULL;

    irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO, "rtdbd supervisor started");

    /* cur：当前在管、未被 waitpid 回收的 worker。
     * 必须跨循环保留：EINTR 后 waitpid 未完成，此时若因 g_stop 跳出，
     * 仍须记得杀掉它 —— 否则留下孤儿进程，既占着共享内存段/socket，
     * 又因继承了父进程 stdout/stderr 管道写端而永不 EOF，
     * 会把 ctest 这类「等输出 EOF」的调用方永久挂住。 */
    pid_t cur = -1;

    for (;;) {
        if (g_stop) {
            if (cur > 0) { terminate_and_reap(cur); cur = -1; }
            break;
        }

        pid_t child = fork();
        if (child < 0) {
            usleep(10000);
            continue;
        }
        if (child == 0) {
            execv("/proc/self/exe", wargv);
            _exit(127);
        }

        cur = child;
        write_pidfile(pidfile, child);
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO, "rtdbd worker pid=%d", (int)child);

        /* 内层重试 waitpid：EINTR 只应重试本次等待，不能跳回 fork 层
         * （否则会重新 fork 并覆盖 cur，彻底失去对旧 worker 的追踪）。
         * 但 EINTR 往往正是 SIGTERM 置位 g_stop 造成的 —— 此时必须改为
         * 主动终止并回收，否则会一直阻塞在 waitpid 里，supervisor 永不退出
         * （实测表现为调用方超时后强杀 supervisor，worker 反成孤儿）。 */
        int status = 0;
        for (;;) {
            pid_t r = waitpid(child, &status, 0);
            if (r == child) break;          /* 已回收 */
            if (r < 0 && errno == EINTR) {
                if (g_stop) { terminate_and_reap(child); cur = -1; goto supervisor_done; }
                continue;                   /* 非停止信号：继续等待 */
            }
            /* waitpid 失败（含 ECHILD）：确认回收不了也要收拾掉 worker */
            terminate_and_reap(child);
            cur = -1;
            goto supervisor_done;
        }
        cur = -1;   /* 已回收 */

        if (g_stop) {
            /* 已回收场景下的 g_stop：无需再 kill，直接退出 */
            break;
        }

        /* 致命退出码（2=配置校验失败 / 4=启动自检失败）不 respawn：
         * 坏配置或损坏的段反复重启无意义，只会让系统陷入重启风暴。
         * 其余（含 3=shm 初始化失败，属可恢复的段占用/竞态）仍按原策略 respawn。 */
        if (WIFEXITED(status)) {
            int code = WEXITSTATUS(status);
            if (code == RTDBD_EXIT_CONFIG || code == RTDBD_EXIT_SELFCHECK) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: worker %d exited with fatal code %d, "
                                "not respawning", (int)child, code);
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: supervisor stopped due to fatal config/self-check");
                /* pidfile 与 socket 都要清：worker 是在 bind 之前退出的，
                 * 若只清 pidfile，前一轮遗留的 socket 会残留在文件系统上，
                 * 监控/测试可能仅凭 socket 存在就误判服务已启动。 */
                if (pidfile)    unlink(pidfile);
                if (sock_path)  unlink(sock_path);
                return code;   /* 透传给 systemd */
            }
        }

        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                        "rtdbd: worker %d exited, respawning", (int)child);
        usleep(1000); /* 极短退避，优先保证快速恢复 */
    }

supervisor_done:
    if (pidfile) unlink(pidfile);
    irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO, "rtdbd supervisor stopped");
    return 0;
}
#endif /* INDURTDB_OS_LINUX */

/* 严格解析 CLI 数值参数：拒绝空串、负号、非数字、尾随字符与溢出/超 uint32。
 * 直接用 strtoul(optarg, NULL, 10) 会把 "-1" 变成 UINT32_MAX、把 "abc" 变 0。 */
static int parse_u32_cli(const char* s, uint32_t* out)
{
    if (!s || !out || s[0] == '\0') return -1;
    errno = 0;
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || !end || *end != '\0') return -1;   /* 非数字 / 尾随字符 */
    if (errno == ERANGE || v > UINT32_MAX) return -1;  /* 溢出（含 "-1"） */
    *out = (uint32_t)v;
    return 0;
}

static void usage(FILE* out, const char* prog)
{
    fprintf(out,
            "Usage: %s [options]\n"
            "  -s, --socket PATH          UDS 监听路径（默认 /run/indurtdb/default.sock）\n"
            "  -i, --instance ID          实例 ID（共享内存段 /indurtdb_<ID>）\n"
            "  -p, --policy PATH          策略文件\n"
            "  -c, --config PATH          点位/容量/分区配置 YAML\n"
            "  -m, --max-points N         点位容量（默认 10000）\n"
            "  -b, --max-subs N           每连接订阅上限（默认 10000，范围 1..10000）\n"
            "      --max-clients N        同时连接上限（默认 128，范围 1..128）\n"
            "      --initial-clients N    启动预创建连接数（默认 32，范围 1..max-clients）\n"
            "      --initial-subs N       每连接初始订阅容量（默认 1024，范围 1..max-subs）\n"
            "      --max-batch N          单次批量读写上限（默认 1024，范围 1..1024）\n"
            "  -t, --timeout-ms N         全局默认点位超时毫秒（默认 0，0 = 不给全局默认）\n"
            "  -S, --supervise            以 supervisor 模式运行\n"
            "  -P, --pidfile PATH         supervisor 写入 worker pid 的文件\n"
            "  -F, --stats-file PATH      统计 dump 输出路径（默认 /tmp/rtdbd.stats）\n"
            "  -D, --delta-file PATH      运行时变更 delta 日志\n"
            "      --sync-self-addr IP  本节点地址（SET_PEERS 含该地址即拒绝；IPv4 点分十进制）\n"
#ifdef INDURTDB_ENABLE_VSOA
            "      --vsoa-port N         VSOA 监听端口（0=系统分配；仅 VSOA 构建）\n"
            "      --vsoa-bind IP        VSOA 绑定具体 IPv4（默认 loopback；拒 0.0.0.0）\n"
            "      --vsoa-port-file PATH 写入实际绑定端口（便于端口发现）\n"
            "      --vsoa-token-file PATH 预共享 token 表（token uid partition service_id role）\n"
#endif
            "      --epoch-file PATH    共享内存 epoch sidecar（进程重启恢复）\n"
            "  -h, --help                 显示本帮助\n",
            prog ? prog : "rtdbd");
}

/* ---- v3.12 M3.2 ③：循环尾延迟动作执行器（§8.3-3） ----
 * 执行体在 rtdbd_defer_actions.c（纯逻辑），这里只注入 UDS 侧回调。
 * rtdbd.c 只留这一处接线 + 循环尾一行调用，避免上帝对象继续膨胀
 * （codegraph 评审：本文件 120 节点 / calls 出度 326 / 入度 201）。 */
static uint32_t defer_session_generation(void* owner, uint32_t sid)
{
    (void)owner;
    if (sid >= g_max_clients) return 0u;
    rtdbd_conn_t* c = g_conns[sid];
    return (c && c->fd >= 0) ? c->generation : 0u;
}

static bool defer_session_alive(void* owner, uint32_t sid)
{
    (void)owner;
    if (sid >= g_max_clients) return false;
    rtdbd_conn_t* c = g_conns[sid];
    return c && c->fd >= 0;
}

static void defer_on_close(void* owner, uint32_t sid, uint32_t arg)
{
    (void)owner; (void)arg;
    if (sid >= g_max_clients) return;
    rtdbd_conn_t* c = g_conns[sid];
    if (!c || c->fd < 0) return;
    close(c->fd);
    conn_discard_outq(c);
    conn_init(c);
    conn_note_closed((int)sid);
}

static void defer_on_rebuild_subs(void* owner, uint32_t sid, uint32_t arg)
{
    (void)owner; (void)arg;
    rtdbd_stats_note_callback_reconnect(); /* T4b/P6：callback 实际被尝试执行 */
    /* h-A（s-0 裁决）：RECONNECT/REBUILD_SUBS 的 defer 执行器仍只装空集——
     * 真实订阅恢复已改在「新会话就绪」路径（UDS accept / VSOA rebind），
     * 走订阅快照按稳定 session_id / slot 恢复，不经 defer stale（跨重连会被丢弃）。
     * 本执行器保留供既存 RECONNECT 入队点使用（空集语义=显式无快照可恢复）。 */
    if (sid >= g_max_clients) return;
    rtdbd_conn_t* c = g_conns[sid];
    if (!c || c->fd < 0) return;
    (void)rtdbd_session_install_subs(&c->session, NULL, 0);
}
static void defer_on_peer_add(void* owner, uint32_t sid, uint32_t arg)
{
    (void)owner; (void)sid;
    rtdbd_peer_table_t *tbl = rtdbd_peers_global();
    /* §8.3-6「新 peer 触发 on_join 全量」：全量补齐属 IR1（M3.3+），
     * 这里先落地**可观测**的成员状态 JOINING，避免「入队即假装完成」。 */
    if (arg < tbl->count) {
        tbl->peers[arg].state = RTDBD_PEER_ST_JOINING;
    }
}

static void defer_on_peer_del(void* owner, uint32_t sid, uint32_t arg)
{
    (void)owner; (void)sid; (void)arg;
    /* SET_PEERS 已整组替换，旧成员不在新表中，无需再改表；
     * 由 g_defer_executed 计数证明动作确实在循环尾被执行。 */
}

/* v3.12 继续 M3.3 剩余：成员接纳状态机 JOINING -> ACTIVE 闭环。
 * defer_on_peer_add 把新 peer 置 JOINING（已加入、全量未完）；本执行器在
 * 循环尾把所有 JOINING 推进为 ACTIVE。
 * 诚实边界：真实快照序列化 + 分片推送（IR1：128KB 上限分页）属后续切片；
 * 本系统 peer 是逻辑成员（地址+node_id，无独立连接），故「全量触发」在本
 * 阶段等价于「成员接纳完成」。不声称已做数据同步传输。 */
static void defer_on_trigger_fullsync(void* owner, uint32_t sid, uint32_t arg)
{
    (void)owner; (void)sid; (void)arg;
    rtdbd_peer_table_t *tbl = rtdbd_peers_global();
    for (uint32_t i = 0; i < tbl->count; ++i) {
        if (tbl->peers[i].state == RTDBD_PEER_ST_JOINING) {
            tbl->peers[i].state = RTDBD_PEER_ST_ACTIVE;
        }
    }
}

/* h-A：UDS 断链保存订阅快照（slot 键，高位命名空间与 VSOA session_id 隔离）。
 * 在 close/conn_init 之前调用；只存点集 + 身份（uid/partition），不入队。 */
static void uds_snapshot_save(uint32_t slot, rtdbd_conn_t *c)
{
    if (!c || slot >= RTDBD_MAX_CLIENTS) return;
    if (c->session.nsubs == 0u) return; /* 空订阅无需快照 */
    rtdbd_sub_snap_identity_t ident;
    memset(&ident, 0, sizeof(ident));
    ident.uid = c->session.cred.uid;
    ident.partition = c->session.partition;
    (void)rtdbd_sub_snapshot_save(RTDBD_UDS_SNAP_KEY_BASE | (uint64_t)slot,
                                  &ident, c->session.subs, c->session.nsubs);
}

/* h-A：UDS 新连接（同 slot 复用）按 uid/partition 校验恢复订阅快照。 */
static void uds_snapshot_restore(uint32_t slot, rtdbd_conn_t *c)
{
    if (!c || slot >= RTDBD_MAX_CLIENTS) return;
    rtdbd_sub_snap_identity_t ident;
    memset(&ident, 0, sizeof(ident));
    ident.uid = c->session.cred.uid;
    ident.partition = c->session.partition;
    uint32_t ids[RTDBD_SUB_MAX];
    uint32_t n = 0u;
    if (rtdbd_sub_snapshot_load(RTDBD_UDS_SNAP_KEY_BASE | (uint64_t)slot,
                                &ident, ids, RTDBD_SUB_MAX, &n)) {
        (void)rtdbd_session_install_subs(&c->session, ids, n);
        (void)rtdbd_sub_snapshot_remove(RTDBD_UDS_SNAP_KEY_BASE | (uint64_t)slot);
    }
}

/* P10/P11：拉全量收齐后的 S5e apply 回调（connector 不依赖 indurtdb 句柄）。 */
#ifdef INDURTDB_ENABLE_VSOA
static void rtdbd_pull_apply_cb(void *ctx, const uint32_t *ids,
                                const indurtdb_point_t *pts, uint32_t count, uint64_t epoch)
{
    (void)ctx;
    uint32_t applied = 0u, failed = 0u;
    if (g_h && rtdbd_snapshot_apply(g_h, ids, pts, count, epoch, &applied, &failed)) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "P10/P11 pull_full applied=%u failed=%u skipped=%u epoch=%llu",
                        (unsigned)applied, (unsigned)failed,
                        (unsigned)rtdbd_snapshot_apply_last_skipped(),
                        (unsigned long long)epoch);
        if (g_pull_evidence_file) {
            char js[512];
            if (rtdbd_pull_evidence_json(g_pull_source_node_id[0] ? g_pull_source_node_id : "unknown",
                                         epoch, applied, js, sizeof(js))) {
                FILE* f = fopen(g_pull_evidence_file, "w");
                if (f) { fputs(js, f); fputc('\n', f); fclose(f); }
            }
        }
    }
}
#endif

/* P10/P11：同步 tick——合并主动/被动候选、选源，胜者非本机且 epoch 更高时
 * 主动分页拉取 /sync/snapshot/full（收齐后回调 S5e apply）。 */
#ifdef INDURTDB_ENABLE_VSOA
static void rtdbd_p10p11_sync_tick(void)
{
    if (!g_connector || !g_vsoa) return;
    /* F3b 恢复窗口：先补发 hello 建立候选，再判据/拉取。
     * 旧顺序在 pull_decide 早退后才补发，peer_state 未 valid 时永远到不了补发。 */
    for (uint32_t i = 0u; i < rtdbd_connector_n(g_connector); ++i) {
        const rtdbd_peer_digest_t *st = rtdbd_connector_peer_state(g_connector, i);
        if (rtdbd_sync_hello_needed(rtdbd_connector_hello_ok(g_connector, i),
                                    st && st->valid))
            (void)rtdbd_connector_send_sync_hello(g_connector, i);
    }

    uint32_t hello_count = 0u, valid_count = 0u;
    for (uint32_t i = 0u; i < rtdbd_connector_n(g_connector); ++i) {
        const rtdbd_peer_digest_t *st0 = rtdbd_connector_peer_state(g_connector, i);
        if (rtdbd_connector_hello_ok(g_connector, i)) hello_count++;
        if (st0 && st0->valid) valid_count++;
    }
    rtdbd_peer_digest_t passive[8] = {}, active[8] = {};
    uint32_t np = rtdbd_vsoa_adapter_peer_digests(g_vsoa, passive, 8u);
    if (g_vsoa_peer) np += rtdbd_vsoa_adapter_peer_digests(g_vsoa_peer, passive + np, 8u - np);
    uint32_t na = 0u;
    for (uint32_t i = 0u; i < 8u && na < 8u; ++i) {
        const rtdbd_peer_digest_t *st = rtdbd_connector_peer_state(g_connector, i);
        if (st && st->valid) { active[na++] = *st; }
    }
    rtdbd_source_candidate_t cands[16] = {};
    const char *self = g_sync_node_id_global ? g_sync_node_id_global : "";
    uint32_t nc = rtdbd_sync_candidates_merge(passive, np, active, na, cands, 16u, self);
    rtdbd_sync_stats_set_selection(nc, false, 0u, false);
    if (nc == 0u) return;
    rtdbd_source_result_t res;
    if (!rtdbd_select_source(cands, nc, &res, NULL)) return;
    rtdbd_sync_stats_set_selection(nc, true, res.winner_epoch,
                                   strcmp(res.winner_node_id, self) == 0);
    /* 两门 + 非本机（纯判据函数可单测可证伪）：门1 known_max>current 防御观察点遗漏，
     * 门2 winner>current 主判据；不得化简为 winner<=known_max（会重新堵死拉取）。 */
    const bool decide = rtdbd_pull_decide(rtdbd_epoch_known_max(), rtdbd_epoch_current(),
                                          res.winner_epoch, strcmp(res.winner_node_id, self) == 0);
    rtdbd_sync_stats_update(rtdbd_epoch_current(), rtdbd_epoch_known_max(),
                            hello_count, valid_count, decide, false);
    if (!decide) return;
    /* 主动拉全量：找 winner 对应 peer，发 page 0（多页由回调内 apply_absorb 重组）。 */
    for (uint32_t i = 0u; i < rtdbd_connector_n(g_connector); ++i) {
        const rtdbd_peer_digest_t *st = rtdbd_connector_peer_state(g_connector, i);
        if (st && st->valid && strcmp(st->node_id, res.winner_node_id) == 0) {
            const bool page0_due = rtdbd_pull_page0_due(
                rtdbd_connector_pull_in_flight(g_connector),
                rtdbd_connector_pull_epoch(g_connector), res.winner_epoch);
            if (page0_due) {
                (void)rtdbd_connector_pull_full(g_connector, i, 0u, res.winner_epoch);
            }
            /* 补足 in-flight 窗口。issue #38：512 点/页 ≈65KB（SAR），32 页≈2MB
             * 突发会使 VSOA client 连接周期性重置（真机 430 页拉取中 hello/拉取
             * 状态反复清零、永不完成）；实测窗口 2/4 仍有偶发长恢复，**窗口=1
             * （逐页 ≈65KB）在 126/128 连续重启 3/3 稳定（430 页约 45s）**。
             * 配合 hello 重试/停滞看门狗（停滞即断开重连）/越界空页容错覆盖偶发断链。 */
            for (uint32_t k = 0u; k < 1u; ++k) {
                if (!rtdbd_connector_pull_in_flight(g_connector) ||
                    !rtdbd_connector_pull_window_open(g_connector, 1u)) break;
                (void)rtdbd_connector_pull_full(g_connector, i,
                                                 rtdbd_connector_pull_next_page(g_connector),
                                                 res.winner_epoch);
            }
            strncpy(g_pull_source_node_id, res.winner_node_id, sizeof(g_pull_source_node_id) - 1u);
            g_pull_source_node_id[sizeof(g_pull_source_node_id) - 1u] = '\0';
            g_pull_source_epoch = res.winner_epoch;
            rtdbd_sync_stats_update(rtdbd_epoch_current(), rtdbd_epoch_known_max(),
                                    hello_count, valid_count, true, true);
            break;
        }
    }
}
#endif

static void drain_deferred_actions(void)
{
    rtdbd_defer_exec_t exec;
    memset(&exec, 0, sizeof(exec));
    exec.session_generation = defer_session_generation;
    exec.session_alive      = defer_session_alive;
    exec.on_close           = defer_on_close;
    exec.on_rebuild_subs    = defer_on_rebuild_subs;
    exec.on_peer_add        = defer_on_peer_add;
    exec.on_peer_del        = defer_on_peer_del;
    /* TRIGGER_FULLSYNC 已闭环（JOINING->ACTIVE，成员接纳状态机）。 */
    exec.on_trigger_fullsync = defer_on_trigger_fullsync;
    /* RECONNECT（§8.3-3）：defer 执行器仍复用装空集函数（既存 RECONNECT 入队点用）。
     * h-A 订阅真实重建不走此路——VSOA rebind / UDS accept 的「新会话就绪」路径
     * 按订阅快照恢复，避免 defer stale 在跨重连时丢弃 action。 */
    exec.on_reconnect = defer_on_rebuild_subs;
    exec.executed     = &g_defer_executed;
    exec.stale        = &g_defer_stale;
    exec.unavailable  = &g_defer_unavailable;
    uint64_t before = g_defer_executed;
    (void)rtdbd_defer_actions_drain(rtdbd_defer_global(), RTDBD_DEFER_DRAIN_BUDGET, &exec);
    if (g_defer_executed > before) rtdbd_stats_note_defer_executed();
}

int main(int argc, char** argv)
{
    rtdbd_defer_queue_init(rtdbd_defer_global());
    /* v3.12 M3.3 切片3：启动生成本节点 boot_id（IR6 proc_restart_no_fullsync 判定用）。 */
    rtdbd_peers_set_boot_id(rtdbd_boot_id_generate());
    const char* sock_path  = "/run/indurtdb/default.sock";
    const char* instance   = "default";
    const char* policy_path = NULL;
    const char* config_path = NULL;
    uint32_t    max_points = 10000;
    uint32_t    max_clients = RTDBD_CONF_DEFAULT_MAX_CLIENTS;
    uint32_t    initial_clients = RTDBD_CONF_DEFAULT_INITIAL_CLIENTS;
    uint32_t    max_subs   = RTDBD_CONF_DEFAULT_MAX_SUBS;
    uint32_t    initial_subs = RTDBD_CONF_DEFAULT_INITIAL_SUBS;
    uint32_t    max_batch  = RTDBD_CONF_DEFAULT_MAX_BATCH;
    uint32_t    timeout_ms = 0;
    bool        supervise  = false;
    bool        cli_max_clients = false;
    bool        cli_initial_clients = false;
    bool        cli_max_subs = false;
    bool        cli_initial_subs = false;
    bool        cli_max_batch = false;
    const char* pidfile    = NULL;
#ifndef INDURTDB_OS_LINUX
    /* v3.12 G2：supervisor 隔离后，这两个变量在 SylixOS 下仅被 getopt 写、不再读，
     * 显式 (void) 消除 -Werror=unused-but-set（Linux 侧 supervisor 仍读取，无此问题）。 */
    (void)supervise;
    (void)pidfile;
#endif
    /* v3.7 B4：运行时变更 delta 日志。**默认关闭**（未指定则不启用），
     * 以保持既有部署"运行时点位重启即丢"的语义不变。 */
    const char* delta_path = NULL;
    const char* peers_file_path = NULL;
    const char* sync_node_id = NULL; /* S2：本机同步 node_id（未给取 service_id） */
#ifndef INDURTDB_ENABLE_VSOA
    (void)sync_node_id; /* OFF 构建无 VSOA 注入点，避免 unused-but-set */
#endif

    static struct option long_opts[] = {
        {"socket",     required_argument, 0, 's'},
        {"instance",   required_argument, 0, 'i'},
        {"policy",     required_argument, 0, 'p'},
        {"config",     required_argument, 0, 'c'},
        {"max-points", required_argument, 0, 'm'},
        {"max-subs",   required_argument, 0, 'b'},
        {"max-clients", required_argument, 0, 1000},
        {"initial-clients", required_argument, 0, 1001},
        {"initial-subs", required_argument, 0, 1002},
        {"max-batch", required_argument, 0, 1003},
        {"timeout-ms", required_argument, 0, 't'},
        {"supervise",  no_argument,       0, 'S'},
        {"pidfile",    required_argument, 0, 'P'},
        {"stats-file", required_argument, 0, 'F'},
        {"delta-file", required_argument, 0, 'D'},
        {"sync-self-addr", required_argument, 0, 1004},
        {"sync-node-id",   required_argument, 0, 1009},
        {"peers-file", required_argument, 0, 1008},
#ifdef INDURTDB_ENABLE_VSOA
        {"vsoa-port",      required_argument, 0, 1005},
        {"vsoa-port-file", required_argument, 0, 1006},
        {"vsoa-token-file", required_argument, 0, 1007},
        {"vsoa-bind",      required_argument, 0, 1010},
        {"vsoa-peer-port", required_argument, 0, 1014},
        {"vsoa-peer-port-file", required_argument, 0, 1015},
        {"vsoa-peer-token-file", required_argument, 0, 1016},
        {"peer-token",     required_argument, 0, 1011},
        {"peer-service",   required_argument, 0, 1012},
        {"pull-evidence-file", required_argument, 0, 1013},
        {"epoch-file", required_argument, 0, 1017},
#endif
        {"help",       no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int c;
    while ((c = getopt_long(argc, argv, "s:i:p:c:m:b:t:SP:F:D:h", long_opts, NULL)) != -1) {
        switch (c) {
        case 's': sock_path = optarg; break;
        case 'i': instance = optarg; break;
        case 'p': policy_path = optarg; break;
        case 'c': config_path = optarg; break;
        case 'm':
            if (parse_u32_cli(optarg, &max_points) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-points '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            break;
        case 'b':
            if (parse_u32_cli(optarg, &max_subs) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-subs '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cli_max_subs = true;
            break;
        case 1000:
            if (parse_u32_cli(optarg, &max_clients) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-clients '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cli_max_clients = true;
            break;
        case 1001:
            if (parse_u32_cli(optarg, &initial_clients) != 0) {
                fprintf(stderr, "rtdbd: invalid --initial-clients '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cli_initial_clients = true;
            break;
        case 1002:
            if (parse_u32_cli(optarg, &initial_subs) != 0) {
                fprintf(stderr, "rtdbd: invalid --initial-subs '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cli_initial_subs = true;
            break;
        case 1003:
            if (parse_u32_cli(optarg, &max_batch) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-batch '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cli_max_batch = true;
            break;
        case 't':
            if (parse_u32_cli(optarg, &timeout_ms) != 0) {
                fprintf(stderr, "rtdbd: invalid --timeout-ms '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            break;
#ifdef INDURTDB_ENABLE_VSOA
        case 1005:
            {
                uint32_t vp = 0;
                if (parse_u32_cli(optarg, &vp) != 0 || vp > 65535u) {
                    fprintf(stderr, "rtdbd: invalid --vsoa-port '%s'\n", optarg);
                    return RTDBD_EXIT_ERROR;
                }
                g_vsoa_port = (uint16_t)vp;
                g_vsoa_enabled = true;
            }
            break;
        case 1011: g_peer_token = optarg; break;
        case 1014:
            { uint32_t vp = 0; if (parse_u32_cli(optarg, &vp) != 0 || vp > 65535u) return RTDBD_EXIT_ERROR;
              g_vsoa_peer_port = (uint16_t)vp; g_vsoa_enabled = true; }
            break;
        case 1015: g_vsoa_peer_port_file = optarg; break;
        case 1016: g_vsoa_peer_token_file = optarg; break;
        case 1012: g_peer_service = optarg; break;
        case 1013: g_pull_evidence_file = optarg; break;
        case 1017: g_epoch_file = optarg; break;
        case 1010:
            {
                struct in_addr a;
                if (inet_pton(AF_INET, optarg, &a) != 1u || a.s_addr == htonl(INADDR_ANY)) {
                    fprintf(stderr, "rtdbd: invalid --vsoa-bind '%s' (need concrete IPv4)\n", optarg);
                    return RTDBD_EXIT_ERROR;
                }
                g_vsoa_bind = optarg;
                g_vsoa_enabled = true;
            }
            break;
        case 1006:
            g_vsoa_port_file = optarg;
            g_vsoa_enabled = true;
            break;
        case 1007:
            g_vsoa_token_file = optarg;
            g_vsoa_enabled = true;
            break;
#endif
        case 1004:
            if (!rtdbd_peers_set_self_addr(optarg)) {
                fprintf(stderr, "rtdbd: invalid --sync-self-addr '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            break;
        case 1008:
            peers_file_path = optarg;
            break;
        case 1009:
            sync_node_id = optarg;
            g_sync_node_id_global = optarg; /* P10/P11：sync_tick 用 */
            break;
        case 'S': supervise = true; break;
        case 'P': pidfile = optarg; break;
        case 'F':
            snprintf(g_stats_file, sizeof(g_stats_file), "%s", optarg);
            break;
        case 'D': delta_path = optarg; break;
        case 'h':
            usage(stdout, argv[0]);
            return RTDBD_EXIT_OK;
        default: break;
        }
    }

    g_max_points = max_points; /* 供监控 LIST 遍历点位表使用 */
    const uint64_t timeout_ns = (uint64_t)timeout_ms * 1000000ULL;
    irt_logbuf_init(&g_logbuf);
    rtdbd_stats_mark_start();   /* v3.7 B1：记录启动时刻，供 uptime 计算 */

    /* ---- B3 fail-fast 阶段 1/3：服务参数校验（在 initialize 之前，纯参数、不触 shm） ---- */
    if (!instance || instance[0] == '\0') {
        fprintf(stderr, "rtdbd: invalid --instance (empty)\n");
        return RTDBD_EXIT_ERROR;
    }
    {
        /* instance 会进入共享内存段名 /indurtdb_<id>，须为安全字符集 */
        for (const char* q = instance; *q; ++q) {
            int okc = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') ||
                      (*q >= '0' && *q <= '9') || *q == '_' || *q == '-';
            if (!okc) {
                fprintf(stderr,
                        "rtdbd: invalid --instance '%s' (allowed: [A-Za-z0-9_-])\n", instance);
                return RTDBD_EXIT_ERROR;
            }
        }
    }
    /* --max-points 上界：段布局偏移存在 uint32 字段，且 mmap/ftruncate 规模
     * 直接由点数决定。给一个远大于实用（默认 10000）但不会溢出布局的硬上限，
     * 挡住 --max-points -1（会变 UINT32_MAX）这类输入。 */
    if (max_points == 0 || max_points > RTDBD_MAX_POINTS_LIMIT) {
        fprintf(stderr, "rtdbd: invalid --max-points (must be in [1,%u])\n",
                (unsigned)RTDBD_MAX_POINTS_LIMIT);
        return RTDBD_EXIT_ERROR;
    }
    if (!sock_path || sock_path[0] == '\0' ||
        strlen(sock_path) >= sizeof(((struct sockaddr_un*)0)->sun_path)) {
        fprintf(stderr, "rtdbd: invalid --socket (empty or too long)\n");
        return RTDBD_EXIT_ERROR;
    }

#ifdef INDURTDB_OS_LINUX
    if (supervise) {
        return supervise_loop(argc, argv, pidfile, sock_path);
    }
#endif

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_signal);   /* v3.7 B1：请求 dump 运行统计 */

    /* issue #32：复合 epoch 的节点索引绑定（--sync-node-id 的 FNV-1a 低 16 位）。
     * 并发双向写不再产生相同的 epoch，消除"同 epoch 数据分裂"。
     * 未配置 node_id ⇒ 索引 0（单节点/无同步部署）；多节点部署必须配置唯一
     * node_id。须在 sidecar 恢复上一次 epoch 之前完成绑定。 */
    rtdbd_epoch_bind_node(sync_node_id);
    fprintf(stderr, "rtdbd: epoch node index=%u (node_id=%s)\n",
            (unsigned)rtdbd_epoch_node_index(),
            (sync_node_id && sync_node_id[0]) ? sync_node_id : "(unset)");
    if (peers_file_path && (!sync_node_id || sync_node_id[0] == '\0')) {
        fprintf(stderr,
                "rtdbd: ERROR: --peers-file set but --sync-node-id missing; "
                "epoch node index defaults to 0 and concurrent writes may collide "
                "(issue #32)\n");
    }

    static irt_policy_t policy;
    irt_policy_init(&policy);
    if (policy_path) {
        uint32_t pline = 0;
        int      prc   = irt_policy_load(&policy, policy_path, &pline);
        if (prc != IRT_POLICY_OK) {
            if (pline > 0) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: invalid policy %s: line %u: %s",
                                policy_path, pline, irt_policy_strerror(prc));
            } else {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: failed to load policy %s: %s",
                                policy_path, irt_policy_strerror(prc));
            }
            /* 策略属配置：以配置校验退出码终止，supervisor/systemd 才会
             * 停止 respawn（否则坏策略会触发无限重启循环）。 */
            return RTDBD_EXIT_CONFIG;
        }
    }

    /* v3.12 M3.3 切片 E：加载 --peers-file 初始成员表（配置来源）。
     * self_addr 已在 getopt 阶段经 --sync-self-addr 设好，故自地址校验生效。
     * 加载失败（格式错/含自地址）→ 以配置校验退出码终止，避免无限重启。 */
    if (peers_file_path) {
        if (rtdbd_peers_load_file(peers_file_path) != 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: failed to load --peers-file %s "
                            "(format error or contains self address)",
                            peers_file_path);
            return RTDBD_EXIT_CONFIG;
        }
    }

    static irt_audit_t audit;
    irt_audit_init(&audit);

    /* ---- v3.9 T5：解析分区白名单/别名（与点位同文件的 `points:` 之前键）。
     * 与 policy / 点位段同一 fail-fast 约定：格式错误 → exit 2（保留段）。 ---- */
    static rtdbd_conf_t conf;
    if (config_path) {
        uint32_t cline = 0;
        if (rtdbd_conf_load(&conf, config_path, &cline) != 0) {
            fprintf(stderr, "rtdbd: invalid config '%s': line %u\n",
                    config_path, (unsigned)cline);
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: config invalid at line %u", (unsigned)cline);
            return RTDBD_EXIT_CONFIG;
        }
    } else {
        rtdbd_conf_init(&conf);
    }

    if (!cli_max_clients) max_clients = conf.max_clients;
    if (!cli_initial_clients) {
        initial_clients = conf.initial_clients;
        if (!(conf.caps_present & RTDBD_CONF_HAS_INITIAL_CLIENTS) &&
            initial_clients > max_clients)
            initial_clients = max_clients;
    }
    if (!cli_max_subs) max_subs = conf.max_subs_per_conn;
    if (!cli_initial_subs) {
        initial_subs = conf.initial_subs_per_conn;
        /* 兼容旧的 --max-subs N（N < 默认 initial_subs）：未显式配置初始容量时
         * 收敛到上限，避免只调低每连接订阅数反而启动失败。 */
        if (!(conf.caps_present & RTDBD_CONF_HAS_INITIAL_SUBS) && initial_subs > max_subs)
            initial_subs = max_subs;
    }
    if (!cli_max_batch) max_batch = conf.max_batch;

    if (max_clients == 0 || max_clients > RTDBD_MAX_CLIENTS) {
        fprintf(stderr, "rtdbd: invalid max_clients (must be in [1,%u])\n",
                (unsigned)RTDBD_MAX_CLIENTS);
        return RTDBD_EXIT_CONFIG;
    }
    if (initial_clients == 0 || initial_clients > max_clients) {
        fprintf(stderr, "rtdbd: invalid initial_clients (must be in [1,%u])\n",
                (unsigned)max_clients);
        return RTDBD_EXIT_CONFIG;
    }
    if (max_subs == 0 || max_subs > RTDBD_SUB_MAX_PER_CONN) {
        fprintf(stderr, "rtdbd: invalid %s (must be in [1,%u])\n",
                cli_max_subs ? "--max-subs" : "max_subs_per_conn",
                (unsigned)RTDBD_SUB_MAX_PER_CONN);
        return RTDBD_EXIT_CONFIG;
    }
    if (initial_subs == 0 || initial_subs > max_subs) {
        fprintf(stderr, "rtdbd: invalid initial_subs_per_conn (must be in [1,%u])\n",
                (unsigned)max_subs);
        return RTDBD_EXIT_CONFIG;
    }
    if (max_batch == 0 || max_batch > RTDBD_BATCH_MAX) {
        fprintf(stderr, "rtdbd: invalid max_batch (must be in [1,%u])\n",
                (unsigned)RTDBD_BATCH_MAX);
        return RTDBD_EXIT_CONFIG;
    }
    g_max_clients = max_clients;

    /* v3.9 T5：改用句柄 API 打开实例（分区感知 API 只存在于句柄层）。 */
    indurtdb_cfg_t cfg;
    cfg.max_points      = max_points;
    /* v3.10 D7：段订阅者槽位固定 RTDBD_MAX_CLIENTS，与 --max-subs（每连接上限）无关。 */
    cfg.max_subscribers = RTDBD_MAX_CLIENTS;
    /* P11：检测共享内存段是否已在（owner=新建、attach=进程重启段仍在）。 */
    char shm_name[128] = {0};
    snprintf(shm_name, sizeof(shm_name), "/indurtdb_%s", instance);
    int probe_fd = shm_open(shm_name, O_RDONLY, 0);
    const bool segment_existed = (probe_fd >= 0);
    if (probe_fd >= 0) close(probe_fd);

    if (indurtdb_h_open(&g_h, instance, &cfg) != 0) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: indurtdb_h_open failed: %s", indurtdb_get_last_error());
        return RTDBD_EXIT_SHM;
    }

    /* P11：仅 attach 既有段时恢复 sidecar epoch；整机重启新建段忽略旧 sidecar。 */
    if (g_epoch_file && segment_existed) {
        FILE* ef = fopen(g_epoch_file, "r");
        if (ef) {
            char text[512] = {0};
            size_t got = fread(text, 1u, sizeof(text) - 1u, ef);
            if (got == 0u) { text[0] = '\0'; }
            fclose(ef);
            char einst[64] = {0}, enode[64] = {0};
            uint64_t eepoch = 0u, ecreated = 0u;
            uint32_t efmt = RTDBD_EPOCH_FILE_FMT_LEGACY;
            if (rtdbd_epoch_file_parse(text, einst, sizeof(einst), &eepoch, &efmt,
                                       enode, sizeof(enode), &ecreated) &&
                strcmp(einst, instance) == 0 &&
                rtdbd_epoch_restore_allowed(true, eepoch, rtdbd_epoch_current())) {
                /* issue #32：按 sidecar 显式格式版本恢复（fmt=2 原样；旧纯序号
                 * 才 rebase），不做位型猜测（对端复合值的低位是对端索引）。 */
                const uint64_t restored =
                    rtdbd_epoch_restore_value(efmt, eepoch, rtdbd_epoch_node_index());
                rtdbd_epoch_advance_to(restored);
                rtdbd_sync_stats_set_epoch_restored(true);
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                                "P11 epoch restored=%llu (fmt=%u persisted=%llu) from %s",
                                (unsigned long long)restored, (unsigned)efmt,
                                (unsigned long long)eepoch, g_epoch_file);
            }
        }
    }

    /* ---- B3 fail-fast 阶段 2/3：点位配置校验 ----
     * load_config 失败 → exit 2。
     * 校验严格性分档（向后兼容关键）：
     *   - 给了 --config：本次启动显式应用的语义必须合法，非法即 exit 2；
     *   - 未给 --config：段内 meta 来自历史残留（可能是 v3.6 时代经 SET_META
     *     写入的、当时合法的值），只告警不致命，避免旧部署被"砖化"。 */
    if (config_path && indurtdb_h_load_config(g_h, config_path) != 0) {
        fprintf(stderr, "rtdbd: invalid config '%s': %s\n",
                config_path, indurtdb_get_last_error());
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: load config failed: %s", indurtdb_get_last_error());
        /* 保留段：**不调用** indurtdb_h_close —— 它作为 owner 会 shm_unlink 段；
         * 本进程无 detach，直接返回即可（退出即 unmap，段与点位/值原样保留）。 */
        return RTDBD_EXIT_CONFIG;
    }

    /* ---- B4：回放 delta（在 base 之上叠加运行时变更），随后启用后续追加 ----
     * 顺序**必须**是 load_config(base) → replay(delta) → 校验 → 服务：
     * load_config 会无条件覆盖槽位，若先回放再 load_config，base 会把运行时
     * DELETE 掉的点"复活"、把 RENAME 的结果覆盖回原名 —— B4 的承诺对 base
     * 配置点（最常见的操作对象）完全失效。 */
    if (delta_path) {
        int applied = indurtdb_h_delta_replay(g_h, delta_path);
        if (applied < 0) {
            fprintf(stderr, "rtdbd: delta replay failed for '%s': %s\n",
                    delta_path, indurtdb_get_last_error());
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: delta replay failed: %s", indurtdb_get_last_error());
            return RTDBD_EXIT_CONFIG;   /* 保留段（不 close，避免 unlink） */
        }
        if (indurtdb_h_enable_delta(g_h, delta_path) != INDURTDB_OK) {
            fprintf(stderr, "rtdbd: cannot open delta file '%s': %s\n",
                    delta_path, indurtdb_get_last_error());
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: delta enable failed: %s", indurtdb_get_last_error());
            return RTDBD_EXIT_CONFIG;   /* 保留段（不 close，避免 unlink） */
        }
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "rtdbd: delta '%s' replayed %d record(s)", delta_path, applied);
    }

    {
        uint32_t bad = 0;
        uint32_t vfield = 0;
        const char* vreason = NULL;
        int verr = rtdbd_validate_config(g_h, &bad, &vfield, &vreason);
        if (verr != INDURTDB_CFG_OK && config_path) {
            fprintf(stderr,
                    "rtdbd: invalid point config: point %u: %s (field=%u)\n",
                    (unsigned)bad,
                    vreason ? vreason : "invalid", (unsigned)vfield);
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: config invalid at point %u: %s",
                            (unsigned)bad, vreason ? vreason : "invalid");
            return RTDBD_EXIT_CONFIG;   /* 保留段（不 close，避免 unlink） */
        }
        if (bad != 0) {
            /* 残留段：告警继续服务，避免历史部署无法启动 */
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                            "rtdbd: legacy segment has invalid meta at point %u: %s "
                            "(continuing; fix config or clear segment to remove)",
                            (unsigned)bad, vreason ? vreason : "invalid");
        }

        /* 非致命提示：百分比死区但量程跨度无效 → 阈值退化为 0，死区永不触发。
         * 刻意只告警不拒绝：百分比死区与 EUR 位正交，配置本身合法。 */
        for (uint32_t id = 0; id < g_max_points; ++id) {
            indurtdb_point_t pt;
            if (indurtdb_h_read_point(g_h, id, &pt) != 0 || pt.name[0] == '\0') continue;
            indurtdb_meta_t m;
            memset(&m, 0, sizeof(m));
            (void)indurtdb_h_get_meta(g_h, id, &m);
            if (indurtdb_meta_pct_without_range(&m)) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                                "rtdbd: point %u has percent deadband but invalid EURange "
                                "span (eur_max <= eur_min): deadband never triggers",
                                (unsigned)id);
            }
        }
    }

    /* ---- B3 fail-fast 阶段 3/3：启动自检（段头 magic/version） ---- */
    if (indurtdb_h_self_check(g_h) != INDURTDB_HEALTH_OK) {
        fprintf(stderr, "rtdbd: self-check failed: %s\n", indurtdb_get_last_error());
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: self-check failed: %s", indurtdb_get_last_error());
        return RTDBD_EXIT_SELFCHECK;   /* 保留段（不 close，避免 unlink） */
    }

    init_timeout_scan(timeout_ns);

    unlink(sock_path);

    int listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        perror("socket");
        return 1;
    }

    static struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock_path, sizeof(addr.sun_path) - 1);

    /* 50 个读客户端会同时建连；backlog=8 会在连接风暴下拒绝/丢弃部分
     * 握手（SO_ACCEPTCONN 队列溢出），导致负载端误判为客户端故障。
     * 与连接表容量对齐，避免 accept 队列成为并发上限。 */
    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
        listen(listen_fd, (int)g_max_clients) < 0) {
        perror("bind/listen");
        close(listen_fd);
        return RTDBD_EXIT_ERROR;
    }

    irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                    "rtdbd listening on %s (instance=%s)", sock_path, instance);

    rtdbd_conn_t** conns = g_conns;
    if (!conn_pool_init(initial_clients, initial_subs)) {
        fprintf(stderr, "rtdbd: failed to preallocate connections\n");
        close(listen_fd);
        unlink(sock_path);
        indurtdb_h_close(g_h);
        return RTDBD_EXIT_SHM;
    }
    /* ---- v3.12 M3.3 方案 A（§8.3-3 题 3）：VSOA adapter 接入生产主循环 ----
     * 只在 ON 构建且显式给了 --vsoa-port/--vsoa-port-file 时启动；
     * token 表未配置 → allow_unauthenticated 保持 false，写路径一律 DENIED，
     * 本阶段只提供「双栈可达 + 单线程统一 poll」，不默认放行写。 */
#ifdef INDURTDB_ENABLE_VSOA
    if (g_vsoa_enabled) {
        static rtdbd_vsoa_handler_t vh;
        vh.handle = vsoa_main_handler;
        vh.ctx    = NULL;
        g_vsoa = rtdbd_vsoa_adapter_create(&vh);
        if (!g_vsoa) {
            fprintf(stderr, "rtdbd: failed to create VSOA adapter\n");
            return RTDBD_EXIT_ERROR;
        }
        static rtdbd_dispatch_cfg_t vcfg;
        memset(&vcfg, 0, sizeof(vcfg));
        vcfg.max_clients          = g_max_clients;
        vcfg.initial_clients      = g_initial_clients;
        vcfg.max_subs_per_conn    = RTDBD_SUB_MAX;   /* 保守按协议上限，避免误报容量 */
        vcfg.initial_subs_per_conn = g_initial_sub_cap;
        vcfg.max_batch            = RTDBD_BATCH_MAX;
        rtdbd_vsoa_adapter_set_cfg(g_vsoa, &vcfg);
        rtdbd_vsoa_adapter_set_handle(g_vsoa, g_h);
        rtdbd_vsoa_adapter_set_policy(g_vsoa, &policy);
        rtdbd_vsoa_adapter_set_conf(g_vsoa, &conf);
        /* h-B：生产审计回调注入（t-B 可追溯，service_id 走纯内存 sid 环）。
         * prod_ctx 指向 main 栈上的 &audit（main 全程不返回）与文件域 sid 环。 */
        {
            static hB_audit_sid_ring_t hb_sid_ring;
            static hB_audit_ctx_t hb_ctx;
            hB_audit_sid_ring_init(&hb_sid_ring);
            hb_ctx.audit = &audit;
            hb_ctx.sid_ring = &hb_sid_ring;
            rtdbd_vsoa_adapter_set_audit(g_vsoa, hB_audit_callback, &hb_ctx);
        }
        /* h-C 前置：注入 4 只读 URL 所需 logbuf / max_points（未注入回 NOT_IMPLEMENTED）。 */
        rtdbd_vsoa_adapter_set_readonly_sources(g_vsoa, &g_logbuf, g_max_points);
        /* S2：注入本机同步 node_id（未给时 hello 回退 service_id）。 */
        if (sync_node_id) rtdbd_vsoa_adapter_set_sync_node_id(g_vsoa, sync_node_id);
        /* S2b：从 --peers-file 建 peer connector（建连 + fd 合并；hello RPC 后续切片）。 */
        if (peers_file_path) {
            static char peers_text[8192];
            FILE* pf = fopen(peers_file_path, "r");
            if (pf) {
                size_t got = fread(peers_text, 1u, sizeof(peers_text) - 1u, pf);
                peers_text[got] = '\0';
                fclose(pf);
                rtdbd_connector_peer_t peers[8] = {};
                uint32_t np = rtdbd_connector_parse_peers(peers_text, got, peers, 8u, g_vsoa_bind);
                fprintf(stderr, "rtdbd connector: parsed %u peers from %s\n", (unsigned)np, peers_file_path);
                if (np > 0u) {
                    g_connector = rtdbd_connector_create(peers, np,
                                                         g_peer_token, g_peer_service);
                    fprintf(stderr, "rtdbd connector: create %s\n", g_connector ? "OK" : "FAIL");
                    if (g_connector) rtdbd_connector_set_pull_apply(rtdbd_pull_apply_cb, NULL);
                    rtdbd_sync_stats_set_connector_n(g_connector ? rtdbd_connector_n(g_connector) : 0u,
                                                         g_connector ? rtdbd_connector_connected_n(g_connector) : 0u);
                }
            }
        }
        /* S2c：admin server 恒 loopback、只装 PLC/sync_admin token；
         * peer server 绑 --vsoa-bind 管理 IP、只装 sync_peer token。 */
        if (g_vsoa_token_file) {
            int ntok = load_vsoa_token_file_ex(g_vsoa_token_file, g_vsoa, (int)RTDBD_ROLE_PLC);
            int nadmin = load_vsoa_token_file_ex(g_vsoa_token_file, g_vsoa,
                                                 (int)RTDBD_ROLE_SYNC_ADMIN);
            if (ntok < 0 || nadmin < 0) {
                fprintf(stderr, "rtdbd: failed to load admin VSOA token file\n");
                return RTDBD_EXIT_ERROR;
            }
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                            "VSOA admin loaded %d pre-shared tokens", ntok + nadmin);
        }
        uint16_t bound = 0;
        if (!rtdbd_vsoa_adapter_start_bind(g_vsoa, g_vsoa_port, NULL, &bound)) {
            fprintf(stderr, "rtdbd: failed to start admin VSOA server\n");
            return RTDBD_EXIT_ERROR;
        }
        if (g_vsoa_port_file) {
            FILE* pf = fopen(g_vsoa_port_file, "w");
            if (pf) { fprintf(pf, "%u\n", (unsigned)bound); fclose(pf); }
        }
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "VSOA admin listening on 127.0.0.1:%u (dual-stack poll)", (unsigned)bound);

        if (g_vsoa_enabled) {
            g_vsoa_peer = rtdbd_vsoa_adapter_create_ex(&vh, RTDBD_VSOA_MODE_SYNC_ONLY);
            if (!g_vsoa_peer) { fprintf(stderr, "rtdbd: failed to create peer VSOA adapter\n");
                                return RTDBD_EXIT_ERROR; }
            rtdbd_vsoa_adapter_set_cfg(g_vsoa_peer, &vcfg);
            rtdbd_vsoa_adapter_set_handle(g_vsoa_peer, g_h);
            rtdbd_vsoa_adapter_set_policy(g_vsoa_peer, &policy);
            rtdbd_vsoa_adapter_set_conf(g_vsoa_peer, &conf);
            rtdbd_vsoa_adapter_set_readonly_sources(g_vsoa_peer, &g_logbuf, g_max_points);
            if (sync_node_id) rtdbd_vsoa_adapter_set_sync_node_id(g_vsoa_peer, sync_node_id);
            const char* ptf = g_vsoa_peer_token_file ? g_vsoa_peer_token_file : g_vsoa_token_file;
            if (ptf) {
                int npeer = load_vsoa_token_file_ex(ptf, g_vsoa_peer, (int)RTDBD_ROLE_SYNC_PEER);
                if (npeer < 0) { fprintf(stderr, "rtdbd: failed to load peer VSOA token file\n");
                                 return RTDBD_EXIT_ERROR; }
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                                "VSOA peer loaded %d pre-shared tokens", npeer);
            }
            uint16_t pbound = 0;
            if (!rtdbd_vsoa_adapter_start_bind(g_vsoa_peer, g_vsoa_peer_port,
                                               g_vsoa_bind, &pbound)) {
                fprintf(stderr, "rtdbd: failed to start peer VSOA server\n");
                return RTDBD_EXIT_ERROR;
            }
            if (g_vsoa_peer_port_file) {
                FILE* pf = fopen(g_vsoa_peer_port_file, "w");
                if (pf) { fprintf(pf, "%u\n", (unsigned)pbound); fclose(pf); }
            }
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                            "VSOA peer listening on %s:%u (sync_peer only)",
                            g_vsoa_bind ? g_vsoa_bind : "127.0.0.1", (unsigned)pbound);
        }
    }
#endif

    /* §8.3-3 题 3：pollfd 定长数组改为**动态构造**，容量容纳 UDS + VSOA fd_set
     * 展开后的全部 fd；OFF 构建容量与旧版完全一致。 */
#ifdef INDURTDB_ENABLE_VSOA
    const int fds_cap = (int)RTDBD_MAX_CLIENTS + 1 + FD_SETSIZE;
#else
    const int fds_cap = (int)RTDBD_MAX_CLIENTS + 1;
#endif
    struct pollfd* fds = (struct pollfd*)calloc((size_t)fds_cap, sizeof(*fds));
    if (!fds) {
        fprintf(stderr, "rtdbd: failed to allocate pollfd array\n");
        return RTDBD_EXIT_ERROR;
    }

    while (!g_stop) {
        /* v3.11：每轮推进快照流（最多 64 帧/连接），填满 POLLOUT 后由 poll 发送。
         * 单次全量入队会把实时通知挤出队列；分轮推进保留 256 槽实时预算。 */
        for (int i = 0; i < g_conn_high; ++i) {
            rtdbd_conn_t* c = conns[i];
            if (c && c->fd >= 0) conn_snapshot_pump(c, g_h);
        }

        /* fds 已在循环外一次性动态构造（§8.3-3）；本轮只填有效项。 */
        fds[0].fd = listen_fd;
        fds[0].events = POLLIN;
        int nfds = 1;

        for (int i = 0; i < g_conn_high; ++i) {
            rtdbd_conn_t* c = conns[i];
            if (c && c->fd >= 0) {
                fds[nfds].fd = c->fd;
                /* B2 背压：有待发通知时监听 POLLOUT；队首帧部分上线期间
                 * 不再监听 POLLIN，避免读请求后直发响应插进未完成的帧流。 */
                short ev = 0;
                if (c->outq_count > 0) ev |= POLLOUT;
                if (c->outq_sent == 0) ev |= POLLIN;
                fds[nfds].events = ev;
                nfds++;
            }
        }

        int uds_nfds = nfds;   /* UDS 段：[0, uds_nfds)；VSOA 段：[uds_nfds, nfds) */
#ifdef INDURTDB_ENABLE_VSOA
        fd_set conn_rfds; /* S2c：三组独立——connector client / admin server / peer server */
        FD_ZERO(&conn_rfds);
        fd_set peer_rfds;
        FD_ZERO(&peer_rfds);
        fd_set admin_rfds;
        FD_ZERO(&admin_rfds);
        if (g_vsoa) (void)rtdbd_vsoa_adapter_fds(g_vsoa, &admin_rfds);
        if (g_vsoa_peer) (void)rtdbd_vsoa_adapter_fds(g_vsoa_peer, &peer_rfds);
        if (g_connector) (void)rtdbd_connector_fds(g_connector, &conn_rfds);
        for (int fd = 0; fd < FD_SETSIZE && nfds < fds_cap; ++fd) {
            if (!FD_ISSET(fd, &admin_rfds) && !FD_ISSET(fd, &peer_rfds) &&
                !FD_ISSET(fd, &conn_rfds)) continue;
            fds[nfds].fd = fd; fds[nfds].events = POLLIN; fds[nfds].revents = 0;
            ++nfds;
        }
#endif
        int poll_ms = 500;
#ifdef INDURTDB_ENABLE_VSOA
        if (g_connector && rtdbd_connector_pull_in_flight(g_connector)) poll_ms = 5;
#endif
        int ready = poll(fds, (nfds_t)nfds, poll_ms);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        /* v3.10 T5：每轮检查 1 Hz 节拍；poll 超时（500ms）也会触发。 */
        scan_timeouts(conns, g_conn_high, timeout_ns);

        /* SIGUSR1：dump 运行统计到 g_stats_file（含连接摘要）。
         * 在主循环内执行（非信号上下文），自检后落盘。 */
        if (g_dump_stats) {
            g_dump_stats = 0;
            if (rtdbd_self_check() != RTDBD_HEALTH_UNHEALTHY &&
                conn_table_check(conns, (int)g_max_clients) != 0) {
                g_stats.health = RTDBD_HEALTH_UNHEALTHY;
            }
            FILE* fp = fopen(g_stats_file, "w");
            if (fp) {
                uint32_t nc = 0;
                for (int i = 0; i < (int)g_max_clients; ++i) {
                    rtdbd_conn_t* c = conns[i];
                    if (c && c->fd >= 0) nc++;
                }
                fprintf(fp, "n_conns          = %u\n", nc);
                rtdbd_stats_dump(fp);
                fclose(fp);
            }
        }

        if (fds[0].revents & POLLIN) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                int placed = 0;
                uint32_t peer_pid = 0, peer_uid = 0;
                if (peer_cred(cfd, &peer_pid, &peer_uid) != 0) {
                    close(cfd);
                    cfd = -1;
                }
                for (int i = 0; cfd >= 0 && i < (int)g_max_clients; ++i) {
                    rtdbd_conn_t* c = conns[i];
                    if (!c || c->fd < 0) {
                        c = conn_slot_acquire(i);
                        if (!c) continue;
                        c->fd = cfd;
                        c->session.cred.pid = peer_pid;
                        c->session.cred.uid = peer_uid;
                        c->session.cred.cred_ok = true;
                        uds_snapshot_restore((uint32_t)i, c); /* h-A：同 slot 恢复订阅 */
                        if (i + 1 > g_conn_high) g_conn_high = i + 1;
                        placed = 1;
                        break;
                    }
                }
                if (!placed && cfd >= 0) close(cfd);
            }
        }

        for (int i = 1; i < uds_nfds; ++i) {
            rtdbd_conn_t* conn = NULL;
            int conn_idx = -1;
            for (int k = 0; k < g_conn_high; ++k) {
                rtdbd_conn_t* c = conns[k];
                if (c && c->fd == fds[i].fd) { conn = c; conn_idx = k; break; }
            }
            if (!conn) continue;

            /* B2：先 flush 出站队列（仅 POLLOUT 就绪时），再处理请求。
             * flush 失败（对端已关闭）→ 关闭该连接。 */
            if ((fds[i].revents & POLLOUT) && conn->outq_count > 0) {
                if (outq_flush(conn) != 0) {
                    uds_snapshot_save((uint32_t)conn_idx, conn); /* h-A：断链保存快照 */
                    close(fds[i].fd);
                    conn_init(conn);
                    conn_note_closed(conn_idx);
                    continue;
                }
            }

            if (conn->outq_sent != 0) continue;
            if (!(fds[i].revents & POLLIN)) continue;

            rtdbd_ctx_t cx;
            cx.h          = g_h;
            cx.policy     = &policy;
            cx.audit      = &audit;
            cx.conn       = conn;
            cx.conns      = conns;
            cx.nconns     = g_conn_high;
            cx.conf       = &conf;
            cx.max_subs   = max_subs;
            cx.initial_subs = initial_subs;
            cx.max_batch  = max_batch;
            cx.timeout_ns = timeout_ns;
            cx.req        = NULL;
            memset(&cx.resp, 0, sizeof(cx.resp));

            if (handle_request(fds[i].fd, &cx) != 0) {
                uds_snapshot_save((uint32_t)conn_idx, conn); /* h-A：断链保存快照 */
                close(fds[i].fd);
                conn_discard_outq(conn);   /* 队列内容计入 notify_drop，不静默丢 */
                conn_init(conn);
                conn_note_closed(conn_idx);
            }
        }
        /* §8.3-3：循环尾统一执行延迟动作（每轮 32 个预算，照 conn_snapshot_pump 分轮先例）。
         * 放在这里而非 handle_request 回调内：SDK 规定回调里不得 reconnect/close。 */
#ifdef INDURTDB_ENABLE_VSOA
        /* 单线程统一 poll：把本轮**就绪**的 VSOA fd 重组 fd_set，串行驱动
         * vsoa_server_input_fds()。回调内不得 reconnect/close（改走延迟队列，
         * 由紧随其后的 drain_deferred_actions() 在循环尾统一执行）。 */
        if (g_vsoa) {
            fd_set admin_ready, peer_ready, conn_ready;
            FD_ZERO(&admin_ready); FD_ZERO(&peer_ready); FD_ZERO(&conn_ready);
            for (int i = uds_nfds; i < nfds; ++i) {
                if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
                int fd = fds[i].fd;
                /* S2c：按 owner 三分流，禁止合并 ready set 传多者 */
                if (FD_ISSET(fd, &conn_rfds)) FD_SET(fd, &conn_ready);
                else if (FD_ISSET(fd, &peer_rfds)) FD_SET(fd, &peer_ready);
                else if (FD_ISSET(fd, &admin_rfds)) FD_SET(fd, &admin_ready);
            }
            if (g_vsoa) rtdbd_vsoa_adapter_input(g_vsoa, &admin_ready);
            if (g_vsoa_peer) rtdbd_vsoa_adapter_input(g_vsoa_peer, &peer_ready);
            if (g_connector) rtdbd_connector_input(g_connector, &conn_ready);
        }
#endif
        drain_deferred_actions();
#ifdef INDURTDB_ENABLE_VSOA
        /* S2：WAIT 延迟表 pump——回调内只登记、此处非阻塞回写（终验 P0-1）。 */
        if (g_vsoa) rtdbd_vsoa_adapter_wait_pump(g_vsoa);
        if (g_vsoa_peer) rtdbd_vsoa_adapter_wait_pump(g_vsoa_peer); /* S2c：双 adapter 均 pump */
        rtdbd_connector_retry_once(g_connector, 2000000000ULL); /* 2s retry failed peers */
        rtdbd_connector_refresh_once(g_connector, 5000000000ULL); /* 5s refresh epoch/digest */
        /* issue #38：页进度看门狗——页响应丢失时丢弃本次拉取，下一轮从 page 0 重试。 */
        if (g_connector &&
            rtdbd_connector_pull_watchdog(g_connector, RTDBD_PULL_STALL_TIMEOUT_NS)) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                            "P10/P11 pull stalled (no page progress), retry from page 0");
        }
        rtdbd_sync_stats_set_connector_n(g_connector ? rtdbd_connector_n(g_connector) : 0u,
                                         g_connector ? rtdbd_connector_connected_n(g_connector) : 0u);
        rtdbd_p10p11_sync_tick(); /* P10/P11：选源 + 拉全量文件证据（非阻塞） */
        if (g_epoch_file) {
            char js[256] = {0};
            const uint64_t now = (uint64_t)time(NULL) * 1000000000ull;
            if (rtdbd_epoch_file_format(js, sizeof(js), instance, rtdbd_epoch_current(),
                                        sync_node_id ? sync_node_id : "", now)) {
                FILE* ef = fopen(g_epoch_file, "w");
                if (ef) { fputs(js, ef); fclose(ef); }
            }
        }
#endif
    }

#ifdef INDURTDB_ENABLE_VSOA
#ifdef INDURTDB_ENABLE_VSOA
    if (g_connector) { rtdbd_connector_destroy(g_connector); g_connector = NULL; }
#endif
    if (g_vsoa_peer) { rtdbd_vsoa_adapter_destroy(g_vsoa_peer); g_vsoa_peer = NULL; }
    if (g_vsoa) { rtdbd_vsoa_adapter_destroy(g_vsoa); g_vsoa = NULL; }
    if (g_vsoa_port_file) unlink(g_vsoa_port_file);
    if (g_vsoa_peer_port_file) unlink(g_vsoa_peer_port_file);
#endif
    free(fds);

    /* ---- B2 优雅退出：限时 best-effort 排空所有出站队列 ----
     * 停收新连接（listen 已不再 poll）→ 把待发通知尽量送完再关 fd。
     * 受 RTDBD_SHUTDOWN_DELAY_SEC 限时：超时则放弃剩余（不阻塞强退）。 */
    {
        int64_t deadline_ms = (int64_t)RTDBD_SHUTDOWN_DELAY_SEC * 1000;
        while (deadline_ms > 0) {
            struct pollfd pfd[RTDBD_MAX_CLIENTS];
            int np = 0;
            for (int i = 0; i < (int)g_max_clients; ++i) {
                rtdbd_conn_t* c = conns[i];
                if (c && c->fd >= 0 && c->outq_count > 0) {
                    pfd[np].fd = c->fd;
                    pfd[np].events = POLLOUT;
                    pfd[np].revents = 0;
                    np++;
                }
            }
            if (np == 0) break;   /* 全部排空 */

            int slice = (deadline_ms < 100) ? (int)deadline_ms : 100;
            int pr = poll(pfd, (nfds_t)np, slice);
            if (pr < 0) {
                if (errno == EINTR) { deadline_ms -= slice; continue; }
                break;
            }
            deadline_ms -= slice;
            if (pr == 0) continue;   /* 本轮无就绪，继续等（受 deadline 约束） */

            for (int i = 0; i < np; ++i) {
                if (!(pfd[i].revents & POLLOUT)) continue;
                for (int k = 0; k < (int)g_max_clients; ++k) {
                    rtdbd_conn_t* c = conns[k];
                    if (c && c->fd == pfd[i].fd && c->outq_count > 0) {
                        (void)outq_flush(c);   /* 失败已计 notify_send_fail */
                        break;
                    }
                }
            }
        }
    }

    /* 排空超时仍未发完的：统一计入 notify_drop，不静默丢弃 */
    for (int i = 0; i < (int)g_max_clients; ++i) {
        rtdbd_conn_t* c = conns[i];
        if (c) conn_discard_outq(c);
    }

    for (int i = 0; i < (int)g_max_clients; ++i) {
        rtdbd_conn_t* c = conns[i];
        if (c && c->fd >= 0) close(c->fd);
    }
    conn_pool_free();
    close(listen_fd);
    unlink(sock_path);

    indurtdb_h_close(g_h);
    return RTDBD_EXIT_OK;
}
