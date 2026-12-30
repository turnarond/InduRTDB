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
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdarg.h>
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
#include <rtdbd/rtdbd_embed.h>
#include "rtdbd_sink.h"

#include "audit.h"
#include "cluster/rtdbd_peer_table.h"
#include "cluster/rtdbd_peers_global.h"
#include "cluster/rtdbd_defer_global.h"
#include "cluster/rtdbd_defer_actions.h"
#include "cluster/rtdbd_sub_snapshot.h" /* h-A：断链订阅快照 */
#include "dispatch/rtdbd_dispatch.h"
#include "hB_audit_adapter.h" /* h-B：生产审计回调（独立可测 TU） */
#include "cluster/rtdbd_snapshot_apply.h" /* P10/P11：S5e apply */
#include "rtdbd_notify_latency.h" /* S4：NOTIFY 延迟旁路（运行期复位） */
#ifdef INDURTDB_ENABLE_VSOA
#include "vsoa/vsoa_adapter.h"
#include "vsoa/vsoa_connector.h" /* S2b：peer connector fd 合并 */
#include "cluster/rtdbd_select_source.h" /* P10/P11：选源 */
#include "cluster/rtdbd_digest.h" /* 选源同构门槛：本机 struct_hash */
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

static char g_pull_source_node_id[64] = {0};
static uint64_t g_pull_source_epoch = 0u; /* P10/P11：拉全量文件证据路径 */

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



static int send_all(int fd, const void* buf, size_t len)
{
    const char* p = (const char*)buf;
    while (len > 0) {
        /* MSG_NOSIGNAL：嵌入模式下宿主不忽略 SIGPIPE，对端关闭不得杀进程。 */
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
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

/* issue #42：单线程串行循环复用的大缓冲改为静态，避免 4KiB 线程栈嵌入时栈溢出
 * （原 uds_snapshot_restore 40KB / op_audit_dump 6KB / outq_flush 3KB 栈帧）。 */
static uint32_t g_uds_restore_ids[RTDBD_SUB_MAX];
static rtdbd_audit_entry_t g_audit_dump_out[RTDBD_AUDIT_CAPACITY];
static uint8_t g_outq_flush_batch[RTDBD_OUTQ_FLUSH_BATCH * RTDBD_NOTIFY_FRAME_LEN];
static uint16_t g_outq_flush_frame_len[RTDBD_OUTQ_FLUSH_BATCH];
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
    uint8_t*  batch = g_outq_flush_batch;
    uint16_t* frame_len = g_outq_flush_frame_len;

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
        ssize_t n = send(c->fd, batch + c->outq_sent, want, MSG_DONTWAIT | MSG_NOSIGNAL);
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
    g_timeout_disabled = false;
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
    rtdbd_audit_entry_t* out = g_audit_dump_out;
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

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = 0;
        if (recv_all(fd, &id, sizeof(id)) != 0) return 1;

        /* 线缆布局 count(4B)+items[] 使 items 起点仅 4B 对齐，而结构含 uint64；
         * 经局部对齐变量 + memcpy 访问，避免非对齐指针解引用 UB（UBSan 实测）。 */
        rtdbd_batch_read_item_t item;
        memset(&item, 0, sizeof(item));
        item.point_id = id;
        uint8_t item_buf[sizeof(rtdbd_get_resp_t)];
        size_t item_len = 0;
        if (rtdbd_dispatch_get(cx->h, id, item_buf, sizeof(item_buf), &item_len) != RTDBD_ST_OK) {
            item.status = RTDBD_ST_NOT_FOUND;
            memset(&item.value, 0, sizeof(item.value));
        } else {
            memcpy(&item.value, item_buf, sizeof(item.value));
            item.status = RTDBD_ST_OK;
        }
        memcpy(g_batch_read_resp + sizeof(out_count) +
                   (size_t)i * sizeof(item),
               &item, sizeof(item));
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

    for (uint32_t i = 0; i < count; ++i) {
        /* 同 BATCH_READ：count 4B 后接 24B/项写请求，起点非 8B 对齐；逐项 memcpy
         * 到对齐局部变量再解引用，线缆字节布局不变（UBSan 实测）。 */
        rtdbd_write_req_t w;
        memcpy(&w, g_batch_write_req + sizeof(count) +
                      (size_t)i * sizeof(w), sizeof(w));
        rtdbd_batch_write_item_t item;
        memset(&item, 0, sizeof(item));
        item.point_id = w.point_id;

        indurtdb_point_t pt;
        if (w.point_id >= g_max_points ||
            indurtdb_h_read_point(cx->h, w.point_id, &pt) != 0 ||
            pt.name[0] == '\0') {
            item.status = RTDBD_ST_NOT_FOUND;
            memcpy(g_batch_write_resp + sizeof(out_count) +
                       (size_t)i * sizeof(item),
                   &item, sizeof(item));
            continue;
        }

        indurtdb_meta_t m;
        item.status = write_one(cx, &w, pid, uid, pt.partition, &m);
        if (item.status == RTDBD_ST_OK)
            notify_broadcast(cx->h, cx->conns, cx->nconns, &w, &m);
        memcpy(g_batch_write_resp + sizeof(out_count) +
                   (size_t)i * sizeof(item),
               &item, sizeof(item));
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
    uint32_t* ids = g_uds_restore_ids;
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
/* 本机点集结构摘要（struct_hash）：与 vsoa_adapter 的 sync_local_digest 同源，
 * 遍历已注册命名点。选源按此拒收不同构候选，避免跨点表拉取污染。 */
static uint64_t rtdbd_local_struct_hash(void)
{
    if (!g_h) return 0u;
    rtdbd_digest_ctx_t ctx;
    rtdbd_digest_init(&ctx);
    for (uint32_t id = 0u; id < g_max_points; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) != 0) continue;
        if (pt.name[0] == '\0') continue;
        rtdbd_digest_update(&ctx, &pt);
    }
    rtdbd_digest_t d;
    if (!rtdbd_digest_finalize(&ctx, &d)) return 0u;
    return d.struct_hash;
}

static void rtdbd_p10p11_sync_tick(void)
{
    if (!g_connector || (!g_vsoa && !g_vsoa_peer)) return;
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
    uint32_t np = 0u;
    if (g_vsoa) np = rtdbd_vsoa_adapter_peer_digests(g_vsoa, passive, 8u);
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
    memset(&res, 0, sizeof(res));
    const bool selected = rtdbd_select_source_ex(
        cands, nc, rtdbd_local_struct_hash(), true, &res, NULL);
    /* 异构点表可观测性：struct_hash 不一致的候选被剔除时告警（计数变化才记，
     * 避免每个 poll 周期刷日志）；全部剔除返回 false 时上层不拉取，不制造伪胜者。 */
    static uint32_t last_struct_mismatch_dropped = 0u;
    if (res.struct_mismatch_dropped > 0u &&
        res.struct_mismatch_dropped != last_struct_mismatch_dropped) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                        "P10/P11 select_source rejected %u heterogeneous candidate(s) "
                        "(struct_hash mismatch), candidates=%u selected=%d",
                        (unsigned)res.struct_mismatch_dropped, (unsigned)nc,
                        selected ? 1 : 0);
    }
    last_struct_mismatch_dropped = res.struct_mismatch_dropped;
    if (!selected) return;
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

/* ============================================================================
 * issue #42：rtdbd 可嵌入运行时（embed API / 库目标）
 * 同一运行时既可由独立 rtdbd 可执行（rtdbd_main.c）驱动，也可在宿主进程内
 * 通过 rtdbd_embed.h 的 start/poll/stop 驱动。
 * 进程内单 runtime（模块状态沿用进程级单例），单线程串行、零锁。
 * ========================================================================== */

struct rtdbd_runtime {
    bool prepared;          /* issue #44：prepare 完成、尚未 start_prepared */
    bool started;           /* running 状态（#43 语义） */
    bool stopped;
    bool segment_existed;   /* prepare 时检测到既有 shm 段（destroy 清理策略） */
    rtdbd_embed_log_fn    log_fn;
    void*                 log_ctx;
    rtdbd_embed_change_fn change_fn;
    void*                 change_ctx;
};

static struct rtdbd_runtime g_rt_obj;
static rtdbd_runtime_t* g_active_rt = NULL;

/* issue #44：跨线程 wakeup self-pipe；仅 wakeup/stop/teardown 路径使用轻量锁，
 * 主循环 poll 路径仍零锁。fd 生命周期由 g_wake_lock 串行化，避免 stop 关闭后
 * 其它线程写入已复用 fd。 */
static pthread_mutex_t g_wake_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_wake_rfd = -1;
static int g_wake_wfd = -1;
static uint32_t g_cfg_initial_clients = RTDBD_INITIAL_CLIENTS;
static bool g_cfg_vsoa_admin = false;
static bool g_cfg_vsoa_peer = false;
static uint16_t g_cfg_vsoa_port = 0;
static uint16_t g_cfg_vsoa_peer_port = 18998u;

/* 配置字符串深拷贝存储（cfg 可在 start 返回后被调用方释放）。 */
static char g_cfg_instance[128];
static char g_cfg_socket[256];
static char g_cfg_policy[512];
static char g_cfg_config[512];
static char g_cfg_delta[512];
static char g_cfg_sync_node_id[128];
static char g_cfg_sync_self_addr[64];
static char g_cfg_peers_file[512];
static char g_cfg_pull_evidence_file[512];
static char g_cfg_epoch_file[512];
static char g_cfg_vsoa_port_file[512];
static char g_cfg_vsoa_token_file[512];
static char g_cfg_vsoa_bind[64];
static char g_cfg_vsoa_peer_port_file[512];
static char g_cfg_vsoa_peer_token_file[512];
static char g_cfg_peer_token[128];
static char g_cfg_peer_service[64];

/* 运行期全局配置/状态（原 main 局部变量提升为文件域，供 poll/stop 使用） */
static uint32_t g_max_subs = RTDBD_CONF_DEFAULT_MAX_SUBS;
static uint32_t g_initial_subs = RTDBD_CONF_DEFAULT_INITIAL_SUBS;
static uint32_t g_max_batch = RTDBD_CONF_DEFAULT_MAX_BATCH;
static uint64_t g_timeout_ns = 0;
static irt_policy_t g_policy;
static irt_audit_t  g_audit;
static rtdbd_conf_t g_conf;
static int g_listen_fd = -1;
static bool g_uds_enabled = false;
static bool g_uds_bound = false;
static struct pollfd* g_fds = NULL;
static int g_fds_cap = 0;
#ifdef INDURTDB_ENABLE_VSOA
static rtdbd_vsoa_handler_t g_vsoa_handler;
static rtdbd_dispatch_cfg_t g_vsoa_cfg;
static hB_audit_sid_ring_t g_hb_sid_ring;
static hB_audit_ctx_t g_hb_ctx;
static char g_peers_text[8192];
static bool g_vsoa_admin_enabled = false;
static bool g_vsoa_peer_enabled = false;
static bool g_vsoa_port_file_written = false;
static bool g_vsoa_peer_port_file_written = false;
#endif

/* 启动期诊断：不进 logbuf 环形缓冲（保持 GET_LOG 首条为 listening，兼容既有测试），
 * 有 log_fn 时走回调（嵌入不污染 stdout/stderr），否则写 stderr（CLI 旧行为）。 */
static void runtime_start_diag(int level, const char* fmt, ...)
{
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = '\0';
    if (g_rt_obj.log_fn) {
        g_rt_obj.log_fn(g_rt_obj.log_ctx, level, msg);
    } else {
        fprintf(stderr, "%s\n", msg);
    }
}

static const char* rt_copy_str(char* dst, size_t cap, const char* src,
                               const char* dflt)
{
    const char* use = (src && src[0] != '\0') ? src : dflt;
    if (!dst || cap == 0u) return NULL;
    if (!use) { dst[0] = '\0'; return NULL; }
    size_t n = strlen(use);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, use, n);
    dst[n] = '\0';
    return dst;
}

static void embed_log_adapter(void* ctx, uint8_t level, const char* msg)
{
    rtdbd_runtime_t* rt = (rtdbd_runtime_t*)ctx;
    if (rt && rt->log_fn && msg) {
        rt->log_fn(rt->log_ctx, (int)level, msg);
    }
}

static void embed_change_adapter(void* ctx, const rtdbd_embed_change_t* ev)
{
    rtdbd_runtime_t* rt = (rtdbd_runtime_t*)ctx;
    if (rt && rt->change_fn && ev) {
        rt->change_fn(rt->change_ctx, ev);
    }
}

/* issue #44：wakeup self-pipe 生命周期。init 在 start_prepared 中调用，
 * close 在 teardown/reset 中调用；wakeup 写入与 close 在同一把锁下串行。 */
static int wakeup_pipe_init(void)
{
    int fds[2] = { -1, -1 };
    if (pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; ++i) {
        int fl = fcntl(fds[i], F_GETFL, 0);
        if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) < 0) {
            close(fds[0]);
            if (fds[1] >= 0) close(fds[1]);
            return -1;
        }
        int fdfl = fcntl(fds[i], F_GETFD, 0);
        if (fdfl < 0 || fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC) < 0) {
            close(fds[0]);
            if (fds[1] >= 0) close(fds[1]);
            return -1;
        }
    }
    pthread_mutex_lock(&g_wake_lock);
    g_wake_rfd = fds[0];
    g_wake_wfd = fds[1];
    pthread_mutex_unlock(&g_wake_lock);
    return 0;
}

static void wakeup_pipe_close(void)
{
    pthread_mutex_lock(&g_wake_lock);
    int rfd = g_wake_rfd;
    int wfd = g_wake_wfd;
    g_wake_rfd = -1;
    g_wake_wfd = -1;
    if (rfd >= 0) close(rfd);
    if (wfd >= 0) close(wfd);
    pthread_mutex_unlock(&g_wake_lock);
}

static void wakeup_drain(void)
{
    int rfd = g_wake_rfd;
    if (rfd < 0) return;
    char buf[64];
    while (read(rfd, buf, sizeof(buf)) > 0) { /* drain */ }
}

/* 复位全部运行时全局状态与模块单例（stop 后 / 下次 start 前）。 */
static void runtime_reset_state(void)
{
    wakeup_pipe_close();
    g_cfg_initial_clients = RTDBD_INITIAL_CLIENTS;
    g_cfg_vsoa_admin = false;
    g_cfg_vsoa_peer = false;
    g_cfg_vsoa_port = 0u;
    g_cfg_vsoa_peer_port = 18998u;
    g_h = NULL;
    g_max_points = 0;
    g_max_clients = RTDBD_MAX_CLIENTS;
    g_initial_clients = RTDBD_INITIAL_CLIENTS;
    g_initial_sub_cap = RTDBD_SUBTAB_MIN_CAP;
    g_conn_pool = NULL;
    for (int i = 0; i < (int)RTDBD_MAX_CLIENTS; ++i) g_conns[i] = NULL;
    g_conn_high = 0;
    g_max_subs = RTDBD_CONF_DEFAULT_MAX_SUBS;
    g_initial_subs = RTDBD_CONF_DEFAULT_INITIAL_SUBS;
    g_max_batch = RTDBD_CONF_DEFAULT_MAX_BATCH;
    g_timeout_ns = 0u;
    g_defer_executed = 0u;
    g_defer_stale = 0u;
    g_defer_unavailable = 0u;
    memset(g_quality, 0, sizeof(g_quality));
    g_timeout_disabled = false;
    g_last_scan_mono_ns = 0u;
    g_listen_fd = -1;
    g_uds_enabled = false;
    g_uds_bound = false;
    g_fds = NULL;
    g_fds_cap = 0;
    g_stats_file[0] = '\0';
    g_sync_node_id_global = NULL;
    g_epoch_file = NULL;
    memset(g_pull_source_node_id, 0, sizeof(g_pull_source_node_id));
    g_pull_source_epoch = 0u;
#ifdef INDURTDB_ENABLE_VSOA
    g_vsoa = NULL;
    g_vsoa_peer = NULL;
    g_connector = NULL;
    g_vsoa_enabled = false;
    g_vsoa_admin_enabled = false;
    g_vsoa_peer_enabled = false;
    g_vsoa_port = 0u;
    g_vsoa_port_file = NULL;
    g_vsoa_bind = NULL;
    g_vsoa_peer_port = 18998u;
    g_vsoa_peer_port_file = NULL;
    g_vsoa_peer_token_file = NULL;
    g_vsoa_token_file = NULL;
    g_peer_token = NULL;
    g_peer_service = NULL;
    g_pull_evidence_file = NULL;
    g_vsoa_port_file_written = false;
    g_vsoa_peer_port_file_written = false;
#endif
    memset(&g_policy, 0, sizeof(g_policy));
    memset(&g_audit, 0, sizeof(g_audit));
    rtdbd_conf_init(&g_conf);
    irt_logbuf_init(&g_logbuf);
    irt_logbuf_set_global_sink(NULL, NULL);
    memset(g_log_out, 0, sizeof(g_log_out));
    memset(g_set_subs_ids, 0, sizeof(g_set_subs_ids));
    memset(g_batch_read_resp, 0, sizeof(g_batch_read_resp));
    memset(g_batch_write_req, 0, sizeof(g_batch_write_req));
    memset(g_batch_write_resp, 0, sizeof(g_batch_write_resp));
    memset(&g_policy, 0, sizeof(g_policy));
    rtdbd_epoch_reset();
    rtdbd_stats_reset();
    rtdbd_peers_reset();
    rtdbd_defer_reset();
    rtdbd_sub_snapshot_clear();
    rtdbd_snapshot_apply_reset();
    rtdbd_notify_latency_reset();
    rtdbd_sink_clear();
#ifdef INDURTDB_ENABLE_VSOA
    rtdbd_connector_reset_state();
#endif
}

/* 关闭连接、排空/丢弃出站队列、释放前端与共享内存（供 stop 与 start 失败共用）。 */
static void runtime_teardown(bool keep_shm, bool graceful)
{
#ifdef INDURTDB_ENABLE_VSOA
    if (g_connector) {
        rtdbd_connector_destroy(g_connector);
        g_connector = NULL;
        rtdbd_connector_reset_state();
    }
    if (g_vsoa_peer) { rtdbd_vsoa_adapter_destroy(g_vsoa_peer); g_vsoa_peer = NULL; }
    if (g_vsoa)      { rtdbd_vsoa_adapter_destroy(g_vsoa); g_vsoa = NULL; }
    if (g_vsoa_port_file && g_vsoa_port_file_written) {
        unlink(g_cfg_vsoa_port_file);
        g_vsoa_port_file_written = false;
    }
    if (g_vsoa_peer_port_file && g_vsoa_peer_port_file_written) {
        unlink(g_cfg_vsoa_peer_port_file);
        g_vsoa_peer_port_file_written = false;
    }
#endif
    free(g_fds);
    g_fds = NULL;
    g_fds_cap = 0;

    if (graceful) {
        /* ---- B2 优雅退出：限时 best-effort 排空所有出站队列 ---- */
        int64_t deadline_ms = (int64_t)RTDBD_SHUTDOWN_DELAY_SEC * 1000;
        while (deadline_ms > 0) {
            struct pollfd pfd[RTDBD_MAX_CLIENTS];
            int np = 0;
            for (int i = 0; i < (int)g_max_clients; ++i) {
                rtdbd_conn_t* c = g_conns[i];
                if (c && c->fd >= 0 && c->outq_count > 0) {
                    pfd[np].fd = c->fd;
                    pfd[np].events = POLLOUT;
                    pfd[np].revents = 0;
                    np++;
                }
            }
            if (np == 0) break;

            int slice = (deadline_ms < 100) ? (int)deadline_ms : 100;
            int pr = poll(pfd, (nfds_t)np, slice);
            if (pr < 0) {
                if (errno == EINTR) { deadline_ms -= slice; continue; }
                break;
            }
            deadline_ms -= slice;
            if (pr == 0) continue;

            for (int i = 0; i < np; ++i) {
                if (!(pfd[i].revents & POLLOUT)) continue;
                for (int k = 0; k < (int)g_max_clients; ++k) {
                    rtdbd_conn_t* c = g_conns[k];
                    if (c && c->fd == pfd[i].fd && c->outq_count > 0) {
                        (void)outq_flush(c);
                        break;
                    }
                }
            }
        }
    }

    for (int i = 0; i < (int)g_max_clients; ++i) {
        rtdbd_conn_t* c = g_conns[i];
        if (c) conn_discard_outq(c);
    }
    for (int i = 0; i < (int)g_max_clients; ++i) {
        rtdbd_conn_t* c = g_conns[i];
        if (c && c->fd >= 0) { close(c->fd); c->fd = -1; }
    }
    conn_pool_free();

    if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
    if (g_uds_bound && g_cfg_socket[0]) {
        unlink(g_cfg_socket);
        g_uds_bound = false;
    }

    if (g_h) {
        if (keep_shm) indurtdb_h_detach(g_h);
        else          indurtdb_h_close(g_h);
        g_h = NULL;
    }
    runtime_reset_state();
}

/* start/prepare 失败：既有旧段保留（detach），本次新建段清理（close 删段），再复位。 */
static int runtime_start_fail(int code)
{
    const bool keep_shm = g_rt_obj.segment_existed;
    runtime_teardown(keep_shm, false);
    g_rt_obj.prepared = false;
    g_rt_obj.started  = false;
    g_rt_obj.stopped  = true;
    if (g_active_rt == &g_rt_obj) g_active_rt = NULL;
    return code;
}

void rtdbd_embed_cfg_init(rtdbd_embed_cfg_t* cfg)
{
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->instance      = "default";
    cfg->socket_path   = "/run/indurtdb/default.sock";
    cfg->stats_file    = "/tmp/rtdbd.stats";
    cfg->max_points    = 10000u;
    cfg->vsoa_peer_port = 18998u;
    cfg->enable_uds    = true;
}

const char* rtdbd_embed_strerror(int status)
{
    switch (status) {
    case RTDBD_EMBED_OK:            return "ok";
    case RTDBD_EMBED_ERR_GENERAL:   return "general error";
    case RTDBD_EMBED_ERR_CONFIG:    return "config validation failed";
    case RTDBD_EMBED_ERR_SHM:       return "shared memory init failed";
    case RTDBD_EMBED_ERR_SELFCHECK: return "self-check failed";
    case RTDBD_EMBED_ERR_ARG:       return "invalid argument";
    case RTDBD_EMBED_ERR_STATE:     return "invalid runtime state";
    case RTDBD_EMBED_ERR_IO:        return "io error";
    default:                        return "unknown";
    }
}

static int embed_prepare_internal(const rtdbd_embed_cfg_t* cfg, rtdbd_runtime_t** out)
{
    if (!cfg || !out) return RTDBD_EMBED_ERR_ARG;
    *out = NULL;
    if (g_active_rt && !g_active_rt->stopped) {
        return RTDBD_EMBED_ERR_STATE; /* 单进程单 runtime（单线程串行契约） */
    }

    memset(&g_rt_obj, 0, sizeof(g_rt_obj));
    g_rt_obj.log_fn = cfg->log_fn;
    g_rt_obj.log_ctx = cfg->log_ctx;
    g_rt_obj.change_fn = cfg->change_fn;
    g_rt_obj.change_ctx = cfg->change_ctx;

    runtime_reset_state();
    if (cfg->log_fn) {
        irt_logbuf_set_sink(&g_logbuf, embed_log_adapter, &g_rt_obj);
        irt_logbuf_set_global_sink(embed_log_adapter, &g_rt_obj);
    }
    if (cfg->change_fn) rtdbd_sink_set(embed_change_adapter, &g_rt_obj);

    if (!cfg->instance || cfg->instance[0] == '\0') {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR, "rtdbd: invalid --instance (empty)");
        return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
    }

    /* ---- 深拷贝配置字符串（空/NULL 取默认；与 CLI 默认一致） ---- */
    rt_copy_str(g_cfg_instance, sizeof(g_cfg_instance), cfg->instance, "default");
    rt_copy_str(g_cfg_socket, sizeof(g_cfg_socket), cfg->socket_path,
                "/run/indurtdb/default.sock");
    rt_copy_str(g_cfg_policy, sizeof(g_cfg_policy), cfg->policy_path, NULL);
    rt_copy_str(g_cfg_config, sizeof(g_cfg_config), cfg->config_path, NULL);
    rt_copy_str(g_cfg_delta, sizeof(g_cfg_delta), cfg->delta_file, NULL);
    rt_copy_str(g_stats_file, sizeof(g_stats_file), cfg->stats_file,
                "/tmp/rtdbd.stats");
    rt_copy_str(g_cfg_sync_node_id, sizeof(g_cfg_sync_node_id), cfg->sync_node_id, NULL);
    rt_copy_str(g_cfg_sync_self_addr, sizeof(g_cfg_sync_self_addr),
                cfg->sync_self_addr, NULL);
    rt_copy_str(g_cfg_peers_file, sizeof(g_cfg_peers_file), cfg->peers_file, NULL);
    rt_copy_str(g_cfg_pull_evidence_file, sizeof(g_cfg_pull_evidence_file),
                cfg->pull_evidence_file, NULL);
    rt_copy_str(g_cfg_epoch_file, sizeof(g_cfg_epoch_file), cfg->epoch_file, NULL);
    rt_copy_str(g_cfg_vsoa_port_file, sizeof(g_cfg_vsoa_port_file),
                cfg->vsoa_port_file, NULL);
    rt_copy_str(g_cfg_vsoa_token_file, sizeof(g_cfg_vsoa_token_file),
                cfg->vsoa_token_file, NULL);
    rt_copy_str(g_cfg_vsoa_bind, sizeof(g_cfg_vsoa_bind), cfg->vsoa_bind, NULL);
    rt_copy_str(g_cfg_vsoa_peer_port_file, sizeof(g_cfg_vsoa_peer_port_file),
                cfg->vsoa_peer_port_file, NULL);
    rt_copy_str(g_cfg_vsoa_peer_token_file, sizeof(g_cfg_vsoa_peer_token_file),
                cfg->vsoa_peer_token_file, NULL);
    rt_copy_str(g_cfg_peer_token, sizeof(g_cfg_peer_token), cfg->peer_token, NULL);
    rt_copy_str(g_cfg_peer_service, sizeof(g_cfg_peer_service), cfg->peer_service, NULL);

    const uint32_t max_points = cfg->max_points ? cfg->max_points : 10000u;
    const uint32_t timeout_ms = cfg->timeout_ms;
    bool vsoa_admin = cfg->enable_vsoa_admin;
    bool vsoa_peer = cfg->enable_vsoa_peer;
    g_uds_enabled = cfg->enable_uds;

    /* ---- fail-fast 阶段 1/3：服务参数校验（与 CLI 同文案/语义） ---- */
    if (!g_cfg_instance[0]) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR, "rtdbd: invalid --instance (empty)");
        return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
    }
    for (const char* q = g_cfg_instance; *q; ++q) {
        int okc = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') ||
                  (*q >= '0' && *q <= '9') || *q == '_' || *q == '-';
        if (!okc) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: invalid --instance '%s' (allowed: [A-Za-z0-9_-])",
                            g_cfg_instance);
            return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
        }
    }
    if (max_points == 0u || max_points > RTDBD_MAX_POINTS_LIMIT) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid --max-points (must be in [1,%u])",
                        (unsigned)RTDBD_MAX_POINTS_LIMIT);
        return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
    }
    if (g_uds_enabled &&
        (!g_cfg_socket[0] ||
         strlen(g_cfg_socket) >= sizeof(((struct sockaddr_un*)0)->sun_path))) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR, "rtdbd: invalid --socket (empty or too long)");
        return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
    }

#ifdef INDURTDB_ENABLE_VSOA
    if (g_cfg_vsoa_bind[0] && !rtdbd_connector_bind_addr_valid(g_cfg_vsoa_bind)) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid --vsoa-bind '%s' (need concrete IPv4)",
                        g_cfg_vsoa_bind);
        return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
    }
#endif

    /* ---- 配置解析（YAML 容量/分区/同步；须在 epoch/peers 生效前） ---- */
    if (g_cfg_config[0]) {
        uint32_t cline = 0;
        if (rtdbd_conf_load(&g_conf, g_cfg_config, &cline) != 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: invalid config '%s': line %u",
                            g_cfg_config, (unsigned)cline);
            return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
        }
    } else {
        rtdbd_conf_init(&g_conf);
    }
    g_conf.normalize_source_ts = cfg->normalize_source_ts_ns ? 1u : 0u;

    /* issue #42：sync: 段作为默认值；CLI/embed 显式字段优先。 */
    const bool sync_self_addr_explicit = g_cfg_sync_self_addr[0] != '\0';
    if (g_conf.sync_node_id[0] && !g_cfg_sync_node_id[0]) {
        memcpy(g_cfg_sync_node_id, g_conf.sync_node_id, sizeof(g_cfg_sync_node_id));
    }
    if (g_conf.sync_self_addr[0] && !g_cfg_sync_self_addr[0]) {
        memcpy(g_cfg_sync_self_addr, g_conf.sync_self_addr, sizeof(g_cfg_sync_self_addr));
    }
    if (g_conf.sync_peers_file[0] && !g_cfg_peers_file[0]) {
        memcpy(g_cfg_peers_file, g_conf.sync_peers_file, sizeof(g_cfg_peers_file));
    }
    if (g_conf.sync_enabled == RTDBD_CONF_SYNC_ENABLED_TRUE) {
#ifndef INDURTDB_ENABLE_VSOA
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: config sync.enabled=true requires INDURTDB_ENABLE_VSOA=ON");
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
#else
        /* 仅当 CLI/embed 未显式开启 VSOA 前端时，由 YAML 请求同步（admin+peer）。 */
        if (!vsoa_admin && !vsoa_peer) {
            vsoa_admin = true;
            vsoa_peer = true;
        }
#endif
    }
#ifndef INDURTDB_ENABLE_VSOA
    if (vsoa_admin || vsoa_peer) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: VSOA requested but built with INDURTDB_ENABLE_VSOA=OFF");
        return runtime_start_fail(RTDBD_EMBED_ERR_ARG);
    }
#endif

    g_max_points = max_points;
    g_timeout_ns = (uint64_t)timeout_ms * 1000000ULL;
    rtdbd_defer_queue_init(rtdbd_defer_global());
    rtdbd_peers_set_boot_id(rtdbd_boot_id_generate());
    rtdbd_stats_mark_start();
    rtdbd_epoch_bind_node(g_cfg_sync_node_id[0] ? g_cfg_sync_node_id : NULL);
    runtime_start_diag(RTDBD_LOG_INFO, "rtdbd: epoch node index=%u (node_id=%s)",
                       (unsigned)rtdbd_epoch_node_index(),
                       g_cfg_sync_node_id[0] ? g_cfg_sync_node_id : "(unset)");
    if (g_cfg_peers_file[0] && !g_cfg_sync_node_id[0]) {
        runtime_start_diag(RTDBD_LOG_ERROR,
                           "rtdbd: ERROR: --peers-file set but --sync-node-id missing; "
                           "epoch node index defaults to 0 and concurrent writes may collide "
                           "(issue #32)");
    }

    /* self_addr 必须先于 peers-file 加载生效。YAML 中非法值按配置错误(2)处理，
     * 使 supervisor 停止 respawn；CLI/embed 显式字段保持既有 ERR_ARG/退出码 1。 */
    if (g_cfg_sync_self_addr[0]) {
        if (!rtdbd_peers_set_self_addr(g_cfg_sync_self_addr)) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: invalid --sync-self-addr '%s'", g_cfg_sync_self_addr);
            return runtime_start_fail(sync_self_addr_explicit ? RTDBD_EMBED_ERR_ARG
                                                              : RTDBD_EMBED_ERR_CONFIG);
        }
    }

    /* 策略文件（deny by default） */
    irt_policy_init(&g_policy);
    if (g_cfg_policy[0]) {
        uint32_t pline = 0;
        int prc = irt_policy_load(&g_policy, g_cfg_policy, &pline);
        if (prc != IRT_POLICY_OK) {
            if (pline > 0) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: invalid policy %s: line %u: %s",
                                g_cfg_policy, pline, irt_policy_strerror(prc));
            } else {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: failed to load policy %s: %s",
                                g_cfg_policy, irt_policy_strerror(prc));
            }
            return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
        }
    }

    /* peers-file 初始成员表 */
    if (g_cfg_peers_file[0]) {
        if (rtdbd_peers_load_file(g_cfg_peers_file) != 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: failed to load --peers-file %s "
                            "(format error or contains self address)",
                            g_cfg_peers_file);
            return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
        }
    }
    irt_audit_init(&g_audit);

    /* ---- 容量解析：CLI/embed 显式字段覆盖 YAML ---- */
    const bool cli_max_clients     = cfg->max_clients != 0u;
    const bool cli_initial_clients = cfg->initial_clients != 0u;
    const bool cli_max_subs        = cfg->max_subs != 0u;
    const bool cli_initial_subs    = cfg->initial_subs != 0u;
    const bool cli_max_batch       = cfg->max_batch != 0u;
    uint32_t max_clients     = cli_max_clients ? cfg->max_clients
                                             : g_conf.max_clients;
    uint32_t initial_clients = cli_initial_clients ? cfg->initial_clients
                                                   : g_conf.initial_clients;
    if (!cli_initial_clients &&
        !(g_conf.caps_present & RTDBD_CONF_HAS_INITIAL_CLIENTS) &&
        initial_clients > max_clients) {
        initial_clients = max_clients;
    }
    uint32_t max_subs = cli_max_subs ? cfg->max_subs : g_conf.max_subs_per_conn;
    uint32_t initial_subs = cli_initial_subs ? cfg->initial_subs
                                             : g_conf.initial_subs_per_conn;
    if (!cli_initial_subs &&
        !(g_conf.caps_present & RTDBD_CONF_HAS_INITIAL_SUBS) &&
        initial_subs > max_subs) {
        initial_subs = max_subs;
    }
    uint32_t max_batch = cli_max_batch ? cfg->max_batch : g_conf.max_batch;

    if (max_clients == 0u || max_clients > RTDBD_MAX_CLIENTS) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid max_clients (must be in [1,%u])",
                        (unsigned)RTDBD_MAX_CLIENTS);
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
    }
    if (initial_clients == 0u || initial_clients > max_clients) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid initial_clients (must be in [1,%u])",
                        (unsigned)max_clients);
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
    }
    if (max_subs == 0u || max_subs > RTDBD_SUB_MAX_PER_CONN) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid %s (must be in [1,%u])",
                        cli_max_subs ? "--max-subs" : "max_subs_per_conn",
                        (unsigned)RTDBD_SUB_MAX_PER_CONN);
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
    }
    if (initial_subs == 0u || initial_subs > max_subs) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid initial_subs_per_conn (must be in [1,%u])",
                        (unsigned)max_subs);
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
    }
    if (max_batch == 0u || max_batch > RTDBD_BATCH_MAX) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid max_batch (must be in [1,%u])",
                        (unsigned)RTDBD_BATCH_MAX);
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
    }
    g_max_clients = max_clients;
    g_max_subs = max_subs;
    g_initial_subs = initial_subs;
    g_max_batch = max_batch;
    g_cfg_initial_clients = initial_clients;
#ifdef INDURTDB_ENABLE_VSOA
    g_cfg_vsoa_admin = vsoa_admin;
    g_cfg_vsoa_peer  = vsoa_peer;
#else
    g_cfg_vsoa_admin = false;
    g_cfg_vsoa_peer  = false;
#endif
    g_cfg_vsoa_port = cfg->vsoa_port;
    g_cfg_vsoa_peer_port = cfg->vsoa_peer_port ? cfg->vsoa_peer_port : 18998u;

    /* ---- 共享内存段打开（owner/attach） ---- */
    indurtdb_cfg_t icfg;
    icfg.max_points      = max_points;
    icfg.max_subscribers = RTDBD_MAX_CLIENTS;
    char shm_name[160] = {0};
    snprintf(shm_name, sizeof(shm_name), "/indurtdb_%s", g_cfg_instance);
    int probe_fd = shm_open(shm_name, O_RDONLY, 0);
    const bool segment_existed = (probe_fd >= 0);
    if (probe_fd >= 0) close(probe_fd);

    if (indurtdb_h_open(&g_h, g_cfg_instance, &icfg) != 0) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: indurtdb_h_open failed: %s", indurtdb_get_last_error());
        return runtime_start_fail(RTDBD_EMBED_ERR_SHM);
    }

    /* P11：仅 attach 既有段时恢复 sidecar epoch */
    if (g_cfg_epoch_file[0] && segment_existed) {
        g_epoch_file = g_cfg_epoch_file;
        FILE* ef = fopen(g_epoch_file, "r");
        if (ef) {
            char text[512] = {0};
            size_t got = fread(text, 1u, sizeof(text) - 1u, ef);
            if (got == 0u) text[0] = '\0';
            fclose(ef);
            char einst[64] = {0}, enode[64] = {0};
            uint64_t eepoch = 0u, ecreated = 0u;
            uint32_t efmt = RTDBD_EPOCH_FILE_FMT_LEGACY;
            if (rtdbd_epoch_file_parse(text, einst, sizeof(einst), &eepoch, &efmt,
                                       enode, sizeof(enode), &ecreated) &&
                strcmp(einst, g_cfg_instance) == 0 &&
                rtdbd_epoch_restore_allowed(true, eepoch, rtdbd_epoch_current())) {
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
    } else if (g_cfg_epoch_file[0]) {
        g_epoch_file = g_cfg_epoch_file;
    }

    /* issue #44：prepare 阶段到此为止；YAML points/delta/前端/连接池在
     * start_prepared（embed_activate_internal）中才施加/启动，保证宿主可先做
     * catalog_scan/validate/register。 */
    g_rt_obj.segment_existed = segment_existed;
    g_rt_obj.prepared = true;
    g_rt_obj.started  = false;
    g_rt_obj.stopped  = false;
    g_active_rt = &g_rt_obj;
    *out = &g_rt_obj;
    return RTDBD_EMBED_OK;
}

static int embed_activate_internal(rtdbd_runtime_t* rt)
{
    if (!rt || rt != g_active_rt || !rt->prepared || rt->started || rt->stopped) {
        return RTDBD_EMBED_ERR_STATE;
    }

    /* ---- 点位配置加载（失败保留段：detach） ---- */
    if (g_cfg_config[0] && indurtdb_h_load_config(g_h, g_cfg_config) != 0) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: invalid config '%s': %s",
                        g_cfg_config, indurtdb_get_last_error());
        return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
    }

    /* ---- delta 回放 + 启用 ---- */
    if (g_cfg_delta[0]) {
        int applied = indurtdb_h_delta_replay(g_h, g_cfg_delta);
        if (applied < 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: delta replay failed for '%s': %s",
                            g_cfg_delta, indurtdb_get_last_error());
            return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
        }
        if (indurtdb_h_enable_delta(g_h, g_cfg_delta) != INDURTDB_OK) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: cannot open delta file '%s': %s",
                            g_cfg_delta, indurtdb_get_last_error());
            return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
        }
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "rtdbd: delta '%s' replayed %d record(s)",
                        g_cfg_delta, applied);
    }

    /* ---- 点位配置校验 + 百分比死区告警 ---- */
    {
        uint32_t bad = 0;
        uint32_t vfield = 0;
        const char* vreason = NULL;
        int verr = rtdbd_validate_config(g_h, &bad, &vfield, &vreason);
        if (verr != INDURTDB_CFG_OK && g_cfg_config[0]) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: invalid point config: point %u: %s (field=%u)",
                            (unsigned)bad,
                            vreason ? vreason : "invalid", (unsigned)vfield);
            return runtime_start_fail(RTDBD_EMBED_ERR_CONFIG);
        }
        if (bad != 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                            "rtdbd: legacy segment has invalid meta at point %u: %s "
                            "(continuing; fix config or clear segment to remove)",
                            (unsigned)bad, vreason ? vreason : "invalid");
        }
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

    /* ---- 启动自检 ---- */
    if (indurtdb_h_self_check(g_h) != INDURTDB_HEALTH_OK) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: self-check failed: %s", indurtdb_get_last_error());
        return runtime_start_fail(RTDBD_EMBED_ERR_SELFCHECK);
    }

    init_timeout_scan(g_timeout_ns);

    /* ---- UDS 监听（enable_uds 开关） ---- */
    if (g_uds_enabled) {
        unlink(g_cfg_socket);
        g_listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (g_listen_fd < 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: socket failed: %s", strerror(errno));
            return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
        }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        size_t sock_len = strlen(g_cfg_socket);
        if (sock_len >= sizeof(addr.sun_path)) sock_len = sizeof(addr.sun_path) - 1u;
        memcpy(addr.sun_path, g_cfg_socket, sock_len);
        addr.sun_path[sock_len] = '\0';
        if (bind(g_listen_fd, (struct sockaddr*)&addr, sizeof(addr)) < 0 ||
            listen(g_listen_fd, (int)g_max_clients) < 0) {
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                            "rtdbd: bind/listen %s failed: %s",
                            g_cfg_socket, strerror(errno));
            close(g_listen_fd);
            g_listen_fd = -1;
            return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
        }
        g_uds_bound = true;
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "rtdbd listening on %s (instance=%s)",
                        g_cfg_socket, g_cfg_instance);
    }

    if (!conn_pool_init(g_cfg_initial_clients, g_initial_subs)) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: failed to preallocate connections");
        return runtime_start_fail(RTDBD_EMBED_ERR_SHM);
    }

#ifdef INDURTDB_ENABLE_VSOA
    /* ---- VSOA admin / peer 前端（独立开关；OFF 构建裁掉） ---- */
    const bool want_vsoa = g_cfg_vsoa_admin || g_cfg_vsoa_peer;
    if (want_vsoa) {
        memset(&g_vsoa_handler, 0, sizeof(g_vsoa_handler));
        g_vsoa_handler.handle = vsoa_main_handler;
        g_vsoa_handler.ctx = NULL;
        memset(&g_vsoa_cfg, 0, sizeof(g_vsoa_cfg));
        g_vsoa_cfg.max_clients          = g_max_clients;
        g_vsoa_cfg.initial_clients      = g_initial_clients;
        g_vsoa_cfg.max_subs_per_conn    = RTDBD_SUB_MAX;
        g_vsoa_cfg.initial_subs_per_conn = g_initial_sub_cap;
        g_vsoa_cfg.max_batch            = RTDBD_BATCH_MAX;
        g_vsoa_enabled = true;

        /* peer 绑定地址与同步参数（先设置全局指针，供各前端/connector 使用） */
        if (g_cfg_vsoa_bind[0]) g_vsoa_bind = g_cfg_vsoa_bind;
        if (g_cfg_peer_token[0]) g_peer_token = g_cfg_peer_token;
        if (g_cfg_peer_service[0]) g_peer_service = g_cfg_peer_service;
        g_vsoa_port = g_cfg_vsoa_port;
        g_vsoa_peer_port = g_cfg_vsoa_peer_port;
        if (g_cfg_sync_node_id[0]) g_sync_node_id_global = g_cfg_sync_node_id;
        if (g_cfg_pull_evidence_file[0]) g_pull_evidence_file = g_cfg_pull_evidence_file;
        if (g_cfg_vsoa_token_file[0]) g_vsoa_token_file = g_cfg_vsoa_token_file;
        if (g_cfg_vsoa_port_file[0]) g_vsoa_port_file = g_cfg_vsoa_port_file;
        if (g_cfg_vsoa_peer_port_file[0]) g_vsoa_peer_port_file = g_cfg_vsoa_peer_port_file;
        if (g_cfg_vsoa_peer_token_file[0]) g_vsoa_peer_token_file = g_cfg_vsoa_peer_token_file;

        if (g_cfg_vsoa_admin) {
            g_vsoa_admin_enabled = true;
            g_vsoa = rtdbd_vsoa_adapter_create(&g_vsoa_handler);
            if (!g_vsoa) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: failed to create VSOA adapter");
                return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
            }
            rtdbd_vsoa_adapter_set_cfg(g_vsoa, &g_vsoa_cfg);
            rtdbd_vsoa_adapter_set_handle(g_vsoa, g_h);
            rtdbd_vsoa_adapter_set_policy(g_vsoa, &g_policy);
            rtdbd_vsoa_adapter_set_conf(g_vsoa, &g_conf);
            hB_audit_sid_ring_init(&g_hb_sid_ring);
            g_hb_ctx.audit = &g_audit;
            g_hb_ctx.sid_ring = &g_hb_sid_ring;
            rtdbd_vsoa_adapter_set_audit(g_vsoa, hB_audit_callback, &g_hb_ctx);
            rtdbd_vsoa_adapter_set_readonly_sources(g_vsoa, &g_logbuf, g_max_points);
            if (g_cfg_sync_node_id[0])
                rtdbd_vsoa_adapter_set_sync_node_id(g_vsoa, g_cfg_sync_node_id);
            if (g_cfg_vsoa_token_file[0]) {
                int ntok = load_vsoa_token_file_ex(g_cfg_vsoa_token_file, g_vsoa,
                                                   (int)RTDBD_ROLE_PLC);
                int nadmin = load_vsoa_token_file_ex(g_cfg_vsoa_token_file, g_vsoa,
                                                     (int)RTDBD_ROLE_SYNC_ADMIN);
                if (ntok < 0 || nadmin < 0) {
                    irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                    "rtdbd: failed to load admin VSOA token file");
                    return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
                }
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                                "VSOA admin loaded %d pre-shared tokens", ntok + nadmin);
            }
            uint16_t bound = 0;
            if (!rtdbd_vsoa_adapter_start_bind(g_vsoa, g_vsoa_port, NULL, &bound)) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: failed to start admin VSOA server");
                return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
            }
            if (g_cfg_vsoa_port_file[0]) {
                FILE* pf = fopen(g_cfg_vsoa_port_file, "w");
                if (pf) {
                    fprintf(pf, "%u\n", (unsigned)bound);
                    fclose(pf);
                    g_vsoa_port_file_written = true;
                }
            }
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                            "VSOA admin listening on 127.0.0.1:%u (dual-stack poll)",
                            (unsigned)bound);
        }

        /* S2b connector：peers-file + 任一 VSOA 前端启用时建立 */
        if (g_cfg_peers_file[0] && (g_cfg_vsoa_admin || g_cfg_vsoa_peer)) {
            FILE* pf = fopen(g_cfg_peers_file, "r");
            if (pf) {
                size_t got = fread(g_peers_text, 1u, sizeof(g_peers_text) - 1u, pf);
                g_peers_text[got] = '\0';
                fclose(pf);
                rtdbd_connector_peer_t peers[8] = {};
                uint32_t np = rtdbd_connector_parse_peers(g_peers_text, got, peers, 8u,
                                                          g_vsoa_bind);
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                                "rtdbd connector: parsed %u peers from %s",
                                (unsigned)np, g_cfg_peers_file);
                if (np > 0u) {
                    g_connector = rtdbd_connector_create(peers, np,
                                                         g_peer_token, g_peer_service);
                    if (g_connector) rtdbd_connector_set_pull_apply(rtdbd_pull_apply_cb, NULL);
                    rtdbd_sync_stats_set_connector_n(
                        g_connector ? rtdbd_connector_n(g_connector) : 0u,
                        g_connector ? rtdbd_connector_connected_n(g_connector) : 0u);
                }
            }
        }

        if (g_cfg_vsoa_peer) {
            g_vsoa_peer_enabled = true;
            g_vsoa_peer = rtdbd_vsoa_adapter_create_ex(&g_vsoa_handler,
                                                       RTDBD_VSOA_MODE_SYNC_ONLY);
            if (!g_vsoa_peer) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: failed to create peer VSOA adapter");
                return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
            }
            rtdbd_vsoa_adapter_set_cfg(g_vsoa_peer, &g_vsoa_cfg);
            rtdbd_vsoa_adapter_set_handle(g_vsoa_peer, g_h);
            rtdbd_vsoa_adapter_set_policy(g_vsoa_peer, &g_policy);
            rtdbd_vsoa_adapter_set_conf(g_vsoa_peer, &g_conf);
            rtdbd_vsoa_adapter_set_readonly_sources(g_vsoa_peer, &g_logbuf, g_max_points);
            if (g_cfg_sync_node_id[0])
                rtdbd_vsoa_adapter_set_sync_node_id(g_vsoa_peer, g_cfg_sync_node_id);
            const char* ptf = g_cfg_vsoa_peer_token_file[0] ? g_cfg_vsoa_peer_token_file
                                                           : g_cfg_vsoa_token_file;
            if (ptf[0]) {
                int npeer = load_vsoa_token_file_ex(ptf, g_vsoa_peer,
                                                    (int)RTDBD_ROLE_SYNC_PEER);
                if (npeer < 0) {
                    irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                    "rtdbd: failed to load peer VSOA token file");
                    return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
                }
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                                "VSOA peer loaded %d pre-shared tokens", npeer);
            }
            uint16_t pbound = 0;
            if (!rtdbd_vsoa_adapter_start_bind(g_vsoa_peer, g_vsoa_peer_port,
                                               g_vsoa_bind, &pbound)) {
                irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: failed to start peer VSOA server");
                return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
            }
            if (g_cfg_vsoa_peer_port_file[0]) {
                FILE* pf = fopen(g_cfg_vsoa_peer_port_file, "w");
                if (pf) {
                    fprintf(pf, "%u\n", (unsigned)pbound);
                    fclose(pf);
                    g_vsoa_peer_port_file_written = true;
                }
            }
            irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                            "VSOA peer listening on %s:%u (sync_peer only)",
                            g_vsoa_bind ? g_vsoa_bind : "127.0.0.1", (unsigned)pbound);
        }
    }
#endif

    if (!g_uds_enabled) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_INFO,
                        "rtdbd runtime started (instance=%s, uds=disabled)",
                        g_cfg_instance);
    }

    /* issue #44：wakeup self-pipe（在 fd 数组分配/进入 running 前创建） */
    if (wakeup_pipe_init() != 0) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: failed to create wakeup pipe: %s", strerror(errno));
        return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
    }

    /* ---- pollfd 数组（容量容纳 UDS + VSOA fd_set 展开 + wakeup fd） ---- */
#ifdef INDURTDB_ENABLE_VSOA
    g_fds_cap = (int)RTDBD_MAX_CLIENTS + 2 + FD_SETSIZE;
#else
    g_fds_cap = (int)RTDBD_MAX_CLIENTS + 2;
#endif
    g_fds = (struct pollfd*)calloc((size_t)g_fds_cap, sizeof(*g_fds));
    if (!g_fds) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_ERROR,
                        "rtdbd: failed to allocate pollfd array");
        return runtime_start_fail(RTDBD_EMBED_ERR_GENERAL);
    }

    rt->prepared = false;
    rt->started  = true;
    rt->stopped  = false;
    return RTDBD_EMBED_OK;
}

int rtdbd_embed_prepare(const rtdbd_embed_cfg_t* cfg, rtdbd_runtime_t** out)
{
    return embed_prepare_internal(cfg, out);
}

int rtdbd_embed_start_prepared(rtdbd_runtime_t* rt)
{
    if (!rt) return RTDBD_EMBED_ERR_ARG;
    if (rt != &g_rt_obj || rt != g_active_rt) return RTDBD_EMBED_ERR_STATE;
    if (!rt->prepared || rt->started || rt->stopped) return RTDBD_EMBED_ERR_STATE;
    return embed_activate_internal(rt);
}

int rtdbd_embed_start(const rtdbd_embed_cfg_t* cfg, rtdbd_runtime_t** out)
{
    if (!cfg || !out) return RTDBD_EMBED_ERR_ARG;
    *out = NULL;
    int rc = embed_prepare_internal(cfg, out);
    if (rc != RTDBD_EMBED_OK) {
        *out = NULL;
        return rc;
    }
    rtdbd_runtime_t* rt = *out;
    rc = embed_activate_internal(rt);
    if (rc != RTDBD_EMBED_OK) {
        *out = NULL;
        return rc;
    }
    return RTDBD_EMBED_OK;
}

int rtdbd_embed_poll(rtdbd_runtime_t* rt, int timeout_ms)
{
    if (!rt || rt != g_active_rt) {
        return RTDBD_EMBED_ERR_ARG;
    }
    if (rt->started && rt->stopped) return RTDBD_EMBED_ERR_ARG;
    if (!rt->started) return RTDBD_EMBED_ERR_STATE; /* prepared 尚未启动 */
    if (!g_fds) return RTDBD_EMBED_ERR_STATE;

    /* v3.11：每轮推进快照流（最多 64 帧/连接） */
    for (int i = 0; i < g_conn_high; ++i) {
        rtdbd_conn_t* c = g_conns[i];
        if (c && c->fd >= 0) conn_snapshot_pump(c, g_h);
    }

    g_fds[0].fd = (g_uds_enabled && g_listen_fd >= 0) ? g_listen_fd : -1;
    g_fds[0].events = POLLIN;
    g_fds[0].revents = 0;
    int nfds = 1;

    for (int i = 0; i < g_conn_high; ++i) {
        rtdbd_conn_t* c = g_conns[i];
        if (c && c->fd >= 0) {
            g_fds[nfds].fd = c->fd;
            short ev = 0;
            if (c->outq_count > 0) ev |= POLLOUT;
            if (c->outq_sent == 0) ev |= POLLIN;
            g_fds[nfds].events = ev;
            g_fds[nfds].revents = 0;
            nfds++;
        }
    }

    int uds_nfds = nfds;
#ifdef INDURTDB_ENABLE_VSOA
    fd_set conn_rfds, peer_rfds, admin_rfds;
    FD_ZERO(&conn_rfds);
    FD_ZERO(&peer_rfds);
    FD_ZERO(&admin_rfds);
    if (g_vsoa) (void)rtdbd_vsoa_adapter_fds(g_vsoa, &admin_rfds);
    if (g_vsoa_peer) (void)rtdbd_vsoa_adapter_fds(g_vsoa_peer, &peer_rfds);
    if (g_connector) (void)rtdbd_connector_fds(g_connector, &conn_rfds);
    for (int fd = 0; fd < FD_SETSIZE && nfds < g_fds_cap; ++fd) {
        if (!FD_ISSET(fd, &admin_rfds) && !FD_ISSET(fd, &peer_rfds) &&
            !FD_ISSET(fd, &conn_rfds)) continue;
        g_fds[nfds].fd = fd;
        g_fds[nfds].events = POLLIN;
        g_fds[nfds].revents = 0;
        ++nfds;
    }
#endif
#ifdef INDURTDB_ENABLE_VSOA
    /* VSOA 就绪收集循环只处理 VSOA fd 段，不得包含后续追加的 wakeup fd。 */
    const int vsoa_end = nfds;
#endif

    /* issue #44：wakeup read 端纳入统一 poll；无唤醒时保持既有超时语义。 */
    int wake_idx = -1;
    if (g_wake_rfd >= 0 && nfds < g_fds_cap) {
        wake_idx = nfds;
        g_fds[wake_idx].fd = g_wake_rfd;
        g_fds[wake_idx].events = POLLIN;
        g_fds[wake_idx].revents = 0;
        nfds++;
    }

    int poll_ms;
    if (timeout_ms < 0) {
        poll_ms = 500;
#ifdef INDURTDB_ENABLE_VSOA
        if (g_connector && rtdbd_connector_pull_in_flight(g_connector)) poll_ms = 5;
#endif
    } else {
        poll_ms = timeout_ms;
    }
    int ready = poll(g_fds, (nfds_t)nfds, poll_ms);
    if (ready < 0) {
        if (errno == EINTR) return RTDBD_EMBED_OK;
        return RTDBD_EMBED_ERR_IO;
    }
    if (wake_idx >= 0 && (g_fds[wake_idx].revents & POLLIN)) {
        wakeup_drain();
    }

    scan_timeouts(g_conns, g_conn_high, g_timeout_ns);

    if (g_uds_enabled && g_listen_fd >= 0 && (g_fds[0].revents & POLLIN)) {
        int cfd = accept(g_listen_fd, NULL, NULL);
        if (cfd >= 0) {
            int placed = 0;
            uint32_t peer_pid = 0, peer_uid = 0;
            if (peer_cred(cfd, &peer_pid, &peer_uid) != 0) {
                close(cfd);
                cfd = -1;
            }
            for (int i = 0; cfd >= 0 && i < (int)g_max_clients; ++i) {
                rtdbd_conn_t* c = g_conns[i];
                if (!c || c->fd < 0) {
                    c = conn_slot_acquire(i);
                    if (!c) continue;
                    c->fd = cfd;
                    c->session.cred.pid = peer_pid;
                    c->session.cred.uid = peer_uid;
                    c->session.cred.cred_ok = true;
                    uds_snapshot_restore((uint32_t)i, c);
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
            rtdbd_conn_t* c = g_conns[k];
            if (c && c->fd == g_fds[i].fd) { conn = c; conn_idx = k; break; }
        }
        if (!conn) continue;

        if ((g_fds[i].revents & POLLOUT) && conn->outq_count > 0) {
            if (outq_flush(conn) != 0) {
                uds_snapshot_save((uint32_t)conn_idx, conn);
                close(g_fds[i].fd);
                conn_init(conn);
                conn_note_closed(conn_idx);
                continue;
            }
        }

        if (conn->outq_sent != 0) continue;
        if (!(g_fds[i].revents & POLLIN)) continue;

        rtdbd_ctx_t cx;
        cx.h          = g_h;
        cx.policy     = &g_policy;
        cx.audit      = &g_audit;
        cx.conn       = conn;
        cx.conns      = g_conns;
        cx.nconns     = g_conn_high;
        cx.conf       = &g_conf;
        cx.max_subs   = g_max_subs;
        cx.initial_subs = g_initial_subs;
        cx.max_batch  = g_max_batch;
        cx.timeout_ns = g_timeout_ns;
        cx.req        = NULL;
        memset(&cx.resp, 0, sizeof(cx.resp));

        if (handle_request(g_fds[i].fd, &cx) != 0) {
            uds_snapshot_save((uint32_t)conn_idx, conn);
            close(g_fds[i].fd);
            conn_discard_outq(conn);
            conn_init(conn);
            conn_note_closed(conn_idx);
        }
    }

#ifdef INDURTDB_ENABLE_VSOA
    if (g_vsoa || g_vsoa_peer || g_connector) {
        fd_set admin_ready, peer_ready, conn_ready;
        FD_ZERO(&admin_ready); FD_ZERO(&peer_ready); FD_ZERO(&conn_ready);
        for (int i = uds_nfds; i < vsoa_end; ++i) {
            if (!(g_fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            int fd = g_fds[i].fd;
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
    if (g_vsoa) rtdbd_vsoa_adapter_wait_pump(g_vsoa);
    if (g_vsoa_peer) rtdbd_vsoa_adapter_wait_pump(g_vsoa_peer);
    rtdbd_connector_retry_once(g_connector, 2000000000ULL);
    rtdbd_connector_refresh_once(g_connector, 5000000000ULL);
    if (g_connector &&
        rtdbd_connector_pull_watchdog(g_connector, RTDBD_PULL_STALL_TIMEOUT_NS)) {
        irt_logbuf_emit(&g_logbuf, RTDBD_LOG_WARN,
                        "P10/P11 pull stalled (no page progress), retry from page 0");
    }
    rtdbd_sync_stats_set_connector_n(g_connector ? rtdbd_connector_n(g_connector) : 0u,
                                     g_connector ? rtdbd_connector_connected_n(g_connector) : 0u);
    rtdbd_p10p11_sync_tick();
    if (g_epoch_file) {
        char js[256] = {0};
        const uint64_t now = (uint64_t)time(NULL) * 1000000000ull;
        if (rtdbd_epoch_file_format(js, sizeof(js), g_cfg_instance,
                                    rtdbd_epoch_current(),
                                    g_cfg_sync_node_id[0] ? g_cfg_sync_node_id : "",
                                    now)) {
            FILE* ef = fopen(g_epoch_file, "w");
            if (ef) { fputs(js, ef); fclose(ef); }
        }
    }
#endif
    return RTDBD_EMBED_OK;
}

int rtdbd_embed_wakeup(rtdbd_runtime_t* rt)
{
    if (!rt || rt != &g_rt_obj) return RTDBD_EMBED_ERR_ARG;
    int rc;
    pthread_mutex_lock(&g_wake_lock);
    int wfd = g_wake_wfd;
    if (wfd < 0) {
        rc = RTDBD_EMBED_ERR_STATE;
    } else {
        char b = 1;
        ssize_t n;
        do {
            n = write(wfd, &b, 1u);
        } while (n < 0 && errno == EINTR);
        if (n == 1 || (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            rc = RTDBD_EMBED_OK; /* 合并多次唤醒；管道已满等价已有待处理唤醒 */
        } else {
            rc = RTDBD_EMBED_ERR_IO;
        }
    }
    pthread_mutex_unlock(&g_wake_lock);
    return rc;
}

const char* rtdbd_embed_result_strerror(int result)
{
    switch (result) {
    case RTDBD_EMBED_RESULT_OK:               return "ok";
    case RTDBD_EMBED_RESULT_NOT_FOUND:        return "not found";
    case RTDBD_EMBED_RESULT_DENIED:           return "denied";
    case RTDBD_EMBED_RESULT_READ_ONLY:        return "point is read-only";
    case RTDBD_EMBED_RESULT_TYPE_MISMATCH:    return "type mismatch";
    case RTDBD_EMBED_RESULT_INVALID_ARG:      return "invalid argument";
    case RTDBD_EMBED_RESULT_BUSY:             return "busy";
    case RTDBD_EMBED_RESULT_INTERNAL:         return "internal error";
    case RTDBD_EMBED_RESULT_NOT_READY:        return "runtime not ready";
    case RTDBD_EMBED_RESULT_STRING_TOO_LONG:  return "string too long or not terminated";
    case RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL: return "buffer too small";
    case RTDBD_EMBED_RESULT_UNREGISTERED:     return "point unregistered";
    case RTDBD_EMBED_RESULT_FULL:             return "capacity full";
    case RTDBD_EMBED_RESULT_DUPLICATE:        return "duplicate point id or name";
    case RTDBD_EMBED_RESULT_UNSUPPORTED:      return "unsupported";
    case RTDBD_EMBED_RESULT_STATE:            return "invalid state";
    default:                                  return "unknown";
    }
}

uint64_t rtdbd_embed_capabilities(const rtdbd_runtime_t* rt)
{
    (void)rt;
    uint64_t caps = RTDBD_EMBED_CAP_UDS |
                    RTDBD_EMBED_CAP_NORMALIZE_TS |
                    RTDBD_EMBED_CAP_STRING |
                    RTDBD_EMBED_CAP_READ |
                    RTDBD_EMBED_CAP_BATCH_READ |
                    RTDBD_EMBED_CAP_LIST |
                    RTDBD_EMBED_CAP_META |
                    RTDBD_EMBED_CAP_FIND_BY_NAME |
                    RTDBD_EMBED_CAP_DISPATCH_WRITE |
                    RTDBD_EMBED_CAP_CATALOG |
                    RTDBD_EMBED_CAP_WAKEUP |
                    RTDBD_EMBED_CAP_CHANGE_SOURCE;
#ifdef INDURTDB_ENABLE_VSOA
    caps |= RTDBD_EMBED_CAP_VSOA |
            RTDBD_EMBED_CAP_VSOA_ADMIN |
            RTDBD_EMBED_CAP_VSOA_PEER;
#endif
    return caps;
}

/* ---- issue #44：宿主数据面 API 实现 ---- */

static bool data_read_ready(const rtdbd_runtime_t* rt)
{
    return rt && rt == g_active_rt && !rt->stopped &&
           (rt->prepared || rt->started) && g_h != NULL;
}

static bool data_write_ready(const rtdbd_runtime_t* rt)
{
    return rt && rt == g_active_rt && rt->started && !rt->stopped && g_h != NULL;
}

static uint16_t embed_result_from_dispatch(uint8_t st)
{
    switch (st) {
    case RTDBD_DISPATCH_WR_OK:             return RTDBD_EMBED_RESULT_OK;
    case RTDBD_DISPATCH_WR_BAD_REQUEST:    return RTDBD_EMBED_RESULT_INVALID_ARG;
    case RTDBD_DISPATCH_WR_DENIED:         return RTDBD_EMBED_RESULT_DENIED;
    case RTDBD_DISPATCH_WR_NOT_FOUND:      return RTDBD_EMBED_RESULT_NOT_FOUND;
    case RTDBD_DISPATCH_WR_UNREGISTERED:   return RTDBD_EMBED_RESULT_UNREGISTERED;
    case RTDBD_DISPATCH_WR_READ_ONLY:      return RTDBD_EMBED_RESULT_READ_ONLY;
    case RTDBD_DISPATCH_WR_TYPE_MISMATCH:  return RTDBD_EMBED_RESULT_TYPE_MISMATCH;
    case RTDBD_DISPATCH_WR_STRING_TOO_LONG:return RTDBD_EMBED_RESULT_STRING_TOO_LONG;
    case RTDBD_DISPATCH_WR_BUSY:           return RTDBD_EMBED_RESULT_BUSY;
    case RTDBD_DISPATCH_WR_INTERNAL:       return RTDBD_EMBED_RESULT_INTERNAL;
    default:                               return RTDBD_EMBED_RESULT_INTERNAL;
    }
}

static uint16_t embed_result_from_st(uint16_t st)
{
    switch (st) {
    case RTDBD_ST_OK:          return RTDBD_EMBED_RESULT_OK;
    case RTDBD_ST_NOT_FOUND:   return RTDBD_EMBED_RESULT_NOT_FOUND;
    case RTDBD_ST_BAD_REQUEST: return RTDBD_EMBED_RESULT_INVALID_ARG;
    case RTDBD_ST_NO_MEM:      return RTDBD_EMBED_RESULT_INTERNAL;
    case RTDBD_ST_DENIED:      return RTDBD_EMBED_RESULT_DENIED;
    default:                   return RTDBD_EMBED_RESULT_INTERNAL;
    }
}

static const char* embed_copy_name(char dst[RTDBD_EMBED_NAME_MAX], const char* src)
{
    size_t n = strnlen(src, RTDBD_EMBED_NAME_MAX);
    if (n >= RTDBD_EMBED_NAME_MAX) n = RTDBD_EMBED_NAME_MAX - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
    return dst;
}

static void embed_dispatch_write_one(const rtdbd_embed_write_req_t* req,
                                     uint8_t base_quality,
                                     rtdbd_embed_write_resp_t* out)
{
    memset(out, 0, sizeof(*out));
    out->point_id = req->point_id;

    rtdbd_dispatch_write_req_t dw;
    memset(&dw, 0, sizeof(dw));
    dw.point_id     = req->point_id;
    dw.type         = req->type;
    dw.value_bits   = req->value_bits;
    memcpy(dw.value_str, req->value_str, sizeof(dw.value_str));
    dw.source_ts_ns = req->source_ts_ns;
    dw.base_quality = base_quality;

    indurtdb_meta_t meta;
    rtdbd_dispatch_write_result_t res;
    memset(&meta, 0, sizeof(meta));
    memset(&res, 0, sizeof(res));
    uint8_t st = rtdbd_dispatch_write_ex(g_h, &g_policy, &g_conf, &dw,
                                         req->uid, req->partition,
                                         &meta, &res);
    out->status = embed_result_from_dispatch(st);
    if (st == RTDBD_DISPATCH_WR_OK) {
        out->effective_source_ts_ns = res.effective_source_ts_ns;
        out->timestamp_ns = res.timestamp_ns;
        out->type = res.effective_type;
        out->quality = res.quality;

        /* 与 UDS/VSOA 写入口一致：成功写后向已订阅的 UDS/VSOA 会话投递
         * NOTIFY（RBE 门控/帧内容共用 dispatch）。线缆 NOTIFY 无 value_str，
         * 故 string 写仅经 change_fn 通知，不发线缆通知。 */
        if (req->type != RTDBD_TYPE_STRING) {
            rtdbd_write_req_t lw;
            memset(&lw, 0, sizeof(lw));
            lw.point_id     = req->point_id;
            lw.type         = req->type;
            lw.value_bits   = req->value_bits;
            lw.source_ts_ns = req->source_ts_ns;
            notify_broadcast(g_h, g_conns, g_conn_high, &lw, &meta);
#ifdef INDURTDB_ENABLE_VSOA
            /* 仅 admin/双栈前端有可订阅 PLC 客户端；peer SYNC_ONLY 无需投递。 */
            if (g_vsoa) rtdbd_vsoa_adapter_notify_write(g_vsoa, &lw, &meta);
#endif
        }
    }
}

int rtdbd_embed_dispatch_write(rtdbd_runtime_t* rt,
                               const rtdbd_embed_write_req_t* reqs,
                               size_t count,
                               rtdbd_embed_write_resp_t* out)
{
    if (!rt || !reqs || !out) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_write_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    if (count == 0u || count > RTDBD_BATCH_MAX || count > g_max_batch) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    for (size_t i = 0; i < count; ++i) {
        embed_dispatch_write_one(&reqs[i], INDURTDB_QUALITY_GOOD, &out[i]);
    }
    return RTDBD_EMBED_RESULT_OK;
}

int rtdbd_embed_dispatch_write_ex(rtdbd_runtime_t* rt,
                                  const rtdbd_embed_write_req_ex_t* reqs,
                                  size_t count,
                                  rtdbd_embed_write_resp_t* out)
{
    if (!rt || !reqs || !out) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_write_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    if (count == 0u || count > RTDBD_BATCH_MAX || count > g_max_batch) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    for (size_t i = 0; i < count; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].point_id = reqs[i].base.point_id;
        bool reserved_ok = true;
        for (size_t k = 0; k < sizeof(reqs[i].reserved); ++k) {
            if (reqs[i].reserved[k] != 0u) {
                reserved_ok = false;
                break;
            }
        }
        if (!reserved_ok || reqs[i].base_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
            out[i].status = RTDBD_EMBED_RESULT_INVALID_ARG;
            continue;
        }
        embed_dispatch_write_one(&reqs[i].base, reqs[i].base_quality, &out[i]);
    }
    return RTDBD_EMBED_RESULT_OK;
}

int rtdbd_embed_local_init_write(rtdbd_runtime_t* rt,
                                 const rtdbd_embed_write_req_ex_t* reqs,
                                 size_t count,
                                 rtdbd_embed_write_resp_t* out)
{
    if (!rt || !reqs || !out) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    if (count == 0u || count > RTDBD_BATCH_MAX || count > g_max_batch) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    for (size_t i = 0; i < count; ++i) {
        const rtdbd_embed_write_req_ex_t* r = &reqs[i];
        memset(&out[i], 0, sizeof(out[i]));
        out[i].point_id = r->base.point_id;
        bool reserved_ok = true;
        for (size_t k = 0; k < sizeof(r->reserved); ++k) {
            if (r->reserved[k] != 0u) {
                reserved_ok = false;
                break;
            }
        }
        if (!reserved_ok || r->base_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
            out[i].status = RTDBD_EMBED_RESULT_INVALID_ARG;
            continue;
        }
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, r->base.point_id, &pt) != 0 ||
            pt.name[0] == '\0') {
            out[i].status = RTDBD_EMBED_RESULT_NOT_FOUND;
            continue;
        }
        if (r->base.type != pt.type) {
            out[i].status = RTDBD_EMBED_RESULT_TYPE_MISMATCH;
            continue;
        }
        if (r->base.type == RTDBD_TYPE_STRING &&
            strnlen(r->base.value_str, RTDBD_EMBED_VALUE_STR_MAX) >=
                RTDBD_EMBED_VALUE_STR_MAX) {
            out[i].status = RTDBD_EMBED_RESULT_STRING_TOO_LONG;
            continue;
        }
        const void* val_ptr = (r->base.type == RTDBD_TYPE_STRING)
                                  ? (const void*)r->base.value_str
                                  : (const void*)&r->base.value_bits;
        uint8_t quality = INDURTDB_QUALITY_MAKE(r->base_quality, 0);
        int rc = indurtdb_h_write_quality_ts(g_h, r->base.point_id, r->base.type,
                                             val_ptr, r->base.source_ts_ns, quality);
        if (rc != INDURTDB_OK) {
            if (rc == INDURTDB_ERR_READ_ONLY) out[i].status = RTDBD_EMBED_RESULT_READ_ONLY;
            else if (rc == INDURTDB_ERR_BUSY) out[i].status = RTDBD_EMBED_RESULT_BUSY;
            else if (rc == INDURTDB_ERR_ARG) out[i].status = RTDBD_EMBED_RESULT_INVALID_ARG;
            else out[i].status = RTDBD_EMBED_RESULT_INTERNAL;
            continue;
        }
        out[i].status = RTDBD_EMBED_RESULT_OK;
        out[i].effective_source_ts_ns = r->base.source_ts_ns;
        out[i].type = r->base.type;
        out[i].quality = quality;
        indurtdb_point_t after;
        if (indurtdb_h_read_point(g_h, r->base.point_id, &after) == 0) {
            out[i].timestamp_ns = after.timestamp_ns;
            out[i].effective_source_ts_ns = after.source_timestamp_ns;
            out[i].quality = after.quality;
        }
    }
    return RTDBD_EMBED_RESULT_OK;
}

static uint16_t embed_read_one(uint32_t point_id, rtdbd_get_resp_t* out)
{
    uint8_t buf[sizeof(rtdbd_get_resp_t)];
    size_t len = 0;
    uint16_t st = rtdbd_dispatch_get(g_h, point_id, buf, sizeof(buf), &len);
    uint16_t rc = embed_result_from_st(st);
    if (rc == RTDBD_EMBED_RESULT_OK && len == sizeof(rtdbd_get_resp_t)) {
        memcpy(out, buf, sizeof(*out));
    } else if (rc == RTDBD_EMBED_RESULT_OK) {
        rc = RTDBD_EMBED_RESULT_INTERNAL;
    }
    return rc;
}

int rtdbd_embed_read(rtdbd_runtime_t* rt, uint32_t point_id,
                     rtdbd_get_resp_t* out)
{
    if (!rt || !out) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    memset(out, 0, sizeof(*out));
    return embed_read_one(point_id, out);
}

int rtdbd_embed_batch_read(rtdbd_runtime_t* rt, const uint32_t* point_ids,
                           size_t count, rtdbd_get_resp_t* out,
                           uint16_t* out_status)
{
    if (!rt || !point_ids || !out || !out_status) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    if (count == 0u || count > RTDBD_BATCH_MAX || count > g_max_batch) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    for (size_t i = 0; i < count; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        out_status[i] = embed_read_one(point_ids[i], &out[i]);
        if (out_status[i] != RTDBD_EMBED_RESULT_OK) {
            memset(&out[i], 0, sizeof(out[i]));
        }
    }
    return RTDBD_EMBED_RESULT_OK;
}

int rtdbd_embed_list(rtdbd_runtime_t* rt, uint32_t partition, uint32_t offset,
                     rtdbd_point_info_t* out, size_t cap,
                     size_t* out_count, uint32_t* next_offset)
{
    if (!rt || !out || !out_count || !next_offset || cap == 0u ||
        cap > (size_t)UINT32_MAX) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    uint32_t oc = 0u;
    uint32_t next = g_max_points;
    uint16_t st = rtdbd_dispatch_list_page(g_h, &g_conf, partition, offset,
                                           g_max_points, out, (uint32_t)cap,
                                           &oc, &next);
    *out_count = (size_t)oc;
    *next_offset = (next >= g_max_points) ? RTDBD_EMBED_CURSOR_END : next;
    return embed_result_from_st(st);
}

int rtdbd_embed_get_meta(rtdbd_runtime_t* rt, uint32_t point_id,
                         rtdbd_meta_payload_t* out)
{
    if (!rt || !out) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    memset(out, 0, sizeof(*out));
    indurtdb_point_t pt;
    if (indurtdb_h_read_point(g_h, point_id, &pt) != 0 || pt.name[0] == '\0') {
        return RTDBD_EMBED_RESULT_NOT_FOUND;
    }
    uint16_t st = rtdbd_dispatch_meta(g_h, point_id, out);
    return embed_result_from_st(st);
}

int rtdbd_embed_set_meta(rtdbd_runtime_t* rt, uint32_t point_id,
                         const rtdbd_meta_payload_t* meta)
{
    if (!rt || !meta) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    const uint32_t allowed = INDURTDB_META_FLAG_EUR |
                             INDURTDB_META_FLAG_DEADBAND |
                             INDURTDB_META_FLAG_DEADBAND_PCT |
                             INDURTDB_META_FLAG_TIMEOUT;
    if ((meta->flags & ~allowed) != 0u) return RTDBD_EMBED_RESULT_INVALID_ARG;
    for (int k = 4; k < 8; ++k) {
        if (meta->reserved[k] != 0u) return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    indurtdb_point_t pt;
    if (indurtdb_h_read_point(g_h, point_id, &pt) != 0 || pt.name[0] == '\0') {
        return RTDBD_EMBED_RESULT_NOT_FOUND;
    }
    indurtdb_meta_t im;
    memset(&im, 0, sizeof(im));
    im.eur_min = meta->eur_min;
    im.eur_max = meta->eur_max;
    im.deadband = meta->deadband;
    im.flags = meta->flags;
    memcpy(im.reserved, meta->reserved, sizeof(meta->reserved));
    int rc = indurtdb_h_set_meta(g_h, point_id, &im);
    if (rc == INDURTDB_OK) return RTDBD_EMBED_RESULT_OK;
    if (rc == INDURTDB_ERR_ARG) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rc == INDURTDB_ERR_BUSY) return RTDBD_EMBED_RESULT_BUSY;
    if (rc == INDURTDB_ERR_NOT_FOUND) return RTDBD_EMBED_RESULT_NOT_FOUND;
    return RTDBD_EMBED_RESULT_INTERNAL;
}

int rtdbd_embed_find_by_name(rtdbd_runtime_t* rt, uint32_t partition,
                             const char* name, uint32_t* out_point_id)
{
    if (!rt || !name || !out_point_id || name[0] == '\0') {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    if (strnlen(name, RTDBD_EMBED_NAME_MAX) >= RTDBD_EMBED_NAME_MAX) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    uint16_t st = rtdbd_dispatch_find(g_h, &g_conf, partition, name, out_point_id);
    return embed_result_from_st(st);
}

/* ---- issue #44：程序化点表注册与预启动旧段目录校验 ---- */

static void def_fill_from_point(rtdbd_embed_point_def_t* d, uint32_t id,
                                const indurtdb_point_t* pt)
{
    memset(d, 0, sizeof(*d));
    d->point_id  = id;
    d->partition = pt->partition;
    d->type      = pt->type;
    d->access    = pt->access;
    embed_copy_name(d->name, pt->name);
}

static uint32_t catalog_hash_key(uint32_t partition, const char* name)
{
    uint32_t h = 0x811C9DC5u;
    for (int i = 0; i < 4; ++i) {
        h ^= (uint32_t)((partition >> (8 * i)) & 0xFFu);
        h *= 0x01000193u;
    }
    const unsigned char* p = (const unsigned char*)name;
    for (; p && *p; ++p) {
        h ^= (uint32_t)(*p);
        h *= 0x01000193u;
    }
    h ^= h >> 16;
    h *= 0x01000193u;
    h ^= h >> 13;
    h *= 0x01000193u;
    return h;
}

/* 校验期望/注册批次定义：字段、容量、分区白名单、批内 ID/名称唯一、ID 连续。
 * 成功返回 OK；失败返回结果码（调用方不做任何落库）。 */
static int catalog_validate_defs(const rtdbd_embed_point_def_t* defs, size_t count)
{
    if (count == 0u) return RTDBD_EMBED_RESULT_OK;
    if (!defs) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (count > (size_t)g_max_points) return RTDBD_EMBED_RESULT_INVALID_ARG;

    size_t id_bytes = ((size_t)g_max_points + 7u) / 8u;
    uint8_t* id_seen = (uint8_t*)calloc(id_bytes ? id_bytes : 1u, 1u);
    if (!id_seen) return RTDBD_EMBED_RESULT_INTERNAL;

    uint32_t hcap = 8u;
    while ((uint64_t)hcap < (uint64_t)count * 2ull) {
        if (hcap > 0x40000000u) {
            free(id_seen);
            return RTDBD_EMBED_RESULT_FULL;
        }
        hcap <<= 1u;
    }
    uint32_t* htab = (uint32_t*)malloc((size_t)hcap * sizeof(uint32_t));
    if (!htab) {
        free(id_seen);
        return RTDBD_EMBED_RESULT_INTERNAL;
    }
    memset(htab, 0xFF, (size_t)hcap * sizeof(uint32_t)); /* UINT32_MAX = 空 */

    int err = RTDBD_EMBED_RESULT_OK;
    uint32_t min_id = 0u, max_id = 0u;
    for (size_t i = 0; i < count; ++i) {
        const rtdbd_embed_point_def_t* d = &defs[i];
        size_t nlen = strnlen(d->name, RTDBD_EMBED_NAME_MAX);
        if (nlen == 0u || nlen >= RTDBD_EMBED_NAME_MAX) {
            err = RTDBD_EMBED_RESULT_INVALID_ARG;
            break;
        }
        if (d->type > RTDBD_TYPE_FLOAT ||
            (d->access != INDURTDB_ACCESS_READ_ONLY &&
             d->access != INDURTDB_ACCESS_READ_WRITE)) {
            err = RTDBD_EMBED_RESULT_INVALID_ARG;
            break;
        }
        if (d->point_id >= g_max_points) {
            err = RTDBD_EMBED_RESULT_INVALID_ARG;
            break;
        }
        if (!rtdbd_conf_partition_allowed(&g_conf, d->partition)) {
            err = RTDBD_EMBED_RESULT_DENIED;
            break;
        }
        if (id_seen[d->point_id >> 3] & (uint8_t)(1u << (d->point_id & 7u))) {
            err = RTDBD_EMBED_RESULT_DUPLICATE;
            break;
        }
        id_seen[d->point_id >> 3] |= (uint8_t)(1u << (d->point_id & 7u));
        if (i == 0u) {
            min_id = max_id = d->point_id;
        } else {
            if (d->point_id < min_id) min_id = d->point_id;
            if (d->point_id > max_id) max_id = d->point_id;
        }

        uint32_t h = catalog_hash_key(d->partition, d->name) & (hcap - 1u);
        bool name_dup = false;
        for (uint32_t probe = 0; probe < hcap; ++probe) {
            uint32_t slot = (h + probe) & (hcap - 1u);
            if (htab[slot] == UINT32_MAX) {
                htab[slot] = (uint32_t)i;
                break;
            }
            const rtdbd_embed_point_def_t* prev = &defs[htab[slot]];
            if (prev->partition == d->partition &&
                strncmp(prev->name, d->name, RTDBD_EMBED_NAME_MAX) == 0) {
                name_dup = true;
                break;
            }
        }
        if (name_dup) {
            err = RTDBD_EMBED_RESULT_DUPLICATE;
            break;
        }
    }
    if (err == RTDBD_EMBED_RESULT_OK && count > 0u) {
        if ((uint64_t)max_id - (uint64_t)min_id + 1ull != (uint64_t)count) {
            err = RTDBD_EMBED_RESULT_INVALID_ARG; /* ID 不连续 */
        }
    }
    free(htab);
    free(id_seen);
    return err;
}

int rtdbd_embed_catalog_scan(rtdbd_runtime_t* rt, uint32_t start_offset,
                             rtdbd_embed_point_def_t* out, size_t cap,
                             size_t* out_count, uint32_t* next_offset)
{
    if (!rt || !out || !out_count || !next_offset || cap == 0u) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    *out_count = 0u;
    if (start_offset >= g_max_points) {
        *next_offset = RTDBD_EMBED_CURSOR_END;
        return RTDBD_EMBED_RESULT_OK;
    }
    size_t n = 0u;
    uint32_t id = start_offset;
    for (; id < g_max_points && n < cap; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) != 0) continue;
        if (pt.name[0] == '\0') continue;
        def_fill_from_point(&out[n], id, &pt);
        ++n;
    }
    *out_count = n;
    /* 页满时向后探测下一个命名点，精确返回下一游标或 CURSOR_END。 */
    while (id < g_max_points) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) == 0 && pt.name[0] != '\0') {
            break;
        }
        ++id;
    }
    *next_offset = (id >= g_max_points) ? RTDBD_EMBED_CURSOR_END : id;
    return RTDBD_EMBED_RESULT_OK;
}

static void catalog_emit_diff(rtdbd_embed_catalog_diff_t* diffs, size_t cap,
                              size_t* total, const rtdbd_embed_catalog_diff_t* d)
{
    if (diffs && *total < cap) diffs[*total] = *d;
    (*total)++;
}

int rtdbd_embed_catalog_validate(rtdbd_runtime_t* rt,
                                 const rtdbd_embed_point_def_t* expected,
                                 size_t expected_count,
                                 rtdbd_embed_catalog_diff_t* diffs,
                                 size_t diffs_cap,
                                 size_t* out_diff_count)
{
    if (!rt || !out_diff_count || (diffs_cap > 0u && !diffs)) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    *out_diff_count = 0u;

    int verr = catalog_validate_defs(expected, expected_count);
    if (verr != RTDBD_EMBED_RESULT_OK) return verr;

    uint32_t* by_id = NULL;
    if (expected_count > 0u) {
        by_id = (uint32_t*)malloc((size_t)g_max_points * sizeof(uint32_t));
        if (!by_id) return RTDBD_EMBED_RESULT_INTERNAL;
        memset(by_id, 0xFF, (size_t)g_max_points * sizeof(uint32_t));
        for (size_t i = 0; i < expected_count; ++i) {
            by_id[expected[i].point_id] = (uint32_t)i;
        }
    }

    size_t total = 0u;
    for (uint32_t id = 0; id < g_max_points; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) != 0) continue;
        if (pt.name[0] == '\0') continue;

        rtdbd_embed_catalog_diff_t d;
        memset(&d, 0, sizeof(d));
        def_fill_from_point(&d.actual, id, &pt);
        uint32_t idx = by_id ? by_id[id] : UINT32_MAX;
        if (idx == UINT32_MAX) {
            d.kind = RTDBD_EMBED_CATALOG_DIFF_EXTRA;
            catalog_emit_diff(diffs, diffs_cap, &total, &d);
            continue;
        }
        if (by_id) by_id[id] = UINT32_MAX; /* 标记期望项已匹配/已比较 */
        const rtdbd_embed_point_def_t* e = &expected[idx];
        d.expected = *e;
        uint8_t fields = 0;
        if (strncmp(d.actual.name, e->name, RTDBD_EMBED_NAME_MAX) != 0) {
            fields |= (uint8_t)RTDBD_EMBED_DIFF_F_NAME;
        }
        if (d.actual.type != e->type) {
            fields |= (uint8_t)RTDBD_EMBED_DIFF_F_TYPE;
        }
        if (d.actual.access != e->access) {
            fields |= (uint8_t)RTDBD_EMBED_DIFF_F_ACCESS;
        }
        if (d.actual.partition != e->partition) {
            fields |= (uint8_t)RTDBD_EMBED_DIFF_F_PARTITION;
        }
        if (fields != 0u) {
            d.kind = RTDBD_EMBED_CATALOG_DIFF_MISMATCH;
            d.fields = fields;
            catalog_emit_diff(diffs, diffs_cap, &total, &d);
        }
    }

    if (by_id) {
        for (uint32_t id = 0; id < g_max_points; ++id) {
            if (by_id[id] == UINT32_MAX) continue;
            rtdbd_embed_catalog_diff_t d;
            memset(&d, 0, sizeof(d));
            d.kind = RTDBD_EMBED_CATALOG_DIFF_MISSING;
            d.expected = expected[by_id[id]];
            catalog_emit_diff(diffs, diffs_cap, &total, &d);
        }
        free(by_id);
    }

    *out_diff_count = total;
    return (total > diffs_cap) ? RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL
                               : RTDBD_EMBED_RESULT_OK;
}

int rtdbd_embed_catalog_register(rtdbd_runtime_t* rt,
                                 const rtdbd_embed_point_def_t* defs,
                                 size_t count)
{
    if (!rt) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (!rt->prepared) {
        if (rt->started && !rt->stopped) return RTDBD_EMBED_RESULT_STATE;
        return RTDBD_EMBED_RESULT_NOT_READY;
    }
    if (rt->stopped || !g_h) return RTDBD_EMBED_RESULT_STATE;
    if (count == 0u) return RTDBD_EMBED_RESULT_OK;
    if (!defs) return RTDBD_EMBED_RESULT_INVALID_ARG;

    int verr = catalog_validate_defs(defs, count);
    if (verr != RTDBD_EMBED_RESULT_OK) return verr;

    /* 与旧段冲突预校验（全部通过后才落库，确保零副作用） */
    for (size_t i = 0; i < count; ++i) {
        const rtdbd_embed_point_def_t* d = &defs[i];
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, d->point_id, &pt) != 0) {
            return RTDBD_EMBED_RESULT_INTERNAL;
        }
        if (pt.name[0] != '\0') return RTDBD_EMBED_RESULT_DUPLICATE;
        uint32_t existing = 0u;
        int frc = indurtdb_h_find_by_name_in(g_h, d->partition, d->name, &existing);
        if (frc == INDURTDB_OK) return RTDBD_EMBED_RESULT_DUPLICATE;
        if (frc == INDURTDB_ERR_BUSY) return RTDBD_EMBED_RESULT_BUSY;
        if (frc != INDURTDB_ERR_NOT_FOUND) return RTDBD_EMBED_RESULT_INTERNAL;
    }

    for (size_t i = 0; i < count; ++i) {
        const rtdbd_embed_point_def_t* d = &defs[i];
        int rc = indurtdb_h_create_point_in(g_h, d->partition, d->point_id,
                                            d->name, (int)d->type, (int)d->access);
        if (rc == INDURTDB_OK) continue;
        /* 落库阶段意外失败：逆序回滚本批已创建点（prepared 阶段 delta 未启用） */
        for (size_t j = i; j > 0u; --j) {
            const rtdbd_embed_point_def_t* done = &defs[j - 1u];
            (void)indurtdb_h_delete_point_in(g_h, done->partition, done->point_id);
        }
        if (rc == INDURTDB_ERR_FULL) return RTDBD_EMBED_RESULT_FULL;
        if (rc == INDURTDB_ERR_BUSY) return RTDBD_EMBED_RESULT_BUSY;
        if (rc == INDURTDB_ERR_ARG)  return RTDBD_EMBED_RESULT_INVALID_ARG;
        return RTDBD_EMBED_RESULT_INTERNAL;
    }
    return RTDBD_EMBED_RESULT_OK;
}

int rtdbd_embed_catalog_append(rtdbd_runtime_t* rt,
                               const rtdbd_embed_point_def_t* defs,
                               size_t count)
{
    if (!rt) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt != &g_rt_obj) return RTDBD_EMBED_RESULT_INVALID_ARG;
    if (rt->stopped) return RTDBD_EMBED_RESULT_STATE;
    if (!data_read_ready(rt)) return RTDBD_EMBED_RESULT_NOT_READY;
    if (count == 0u) return RTDBD_EMBED_RESULT_OK;
    if (!defs) return RTDBD_EMBED_RESULT_INVALID_ARG;

    uint32_t max_registered = 0u;
    bool any = false;
    for (uint32_t id = 0; id < g_max_points; ++id) {
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, id, &pt) != 0) continue;
        if (pt.name[0] == '\0') continue;
        any = true;
        max_registered = id;
    }
    const uint32_t base = any ? (max_registered + 1u) : 0u;
    /* 容量先于定义校验：追加数量超过当前剩余容量时明确返回 FULL（而非把越界
     * ID 混同为 INVALID_ARG），且不产生任何副作用。 */
    if ((uint64_t)count > (uint64_t)g_max_points - (uint64_t)base) {
        return RTDBD_EMBED_RESULT_FULL;
    }

    int verr = catalog_validate_defs(defs, count);
    if (verr != RTDBD_EMBED_RESULT_OK) return verr;

    uint32_t min_id = defs[0].point_id;
    uint32_t max_id = defs[0].point_id;
    for (size_t i = 1; i < count; ++i) {
        if (defs[i].point_id < min_id) min_id = defs[i].point_id;
        if (defs[i].point_id > max_id) max_id = defs[i].point_id;
    }
    if (min_id != base || max_id >= g_max_points) {
        return RTDBD_EMBED_RESULT_INVALID_ARG;
    }

    /* 与既有槽位/名称冲突预校验（全部通过后才落库，确保零副作用） */
    for (size_t i = 0; i < count; ++i) {
        const rtdbd_embed_point_def_t* d = &defs[i];
        indurtdb_point_t pt;
        if (indurtdb_h_read_point(g_h, d->point_id, &pt) != 0) {
            return RTDBD_EMBED_RESULT_INTERNAL;
        }
        if (pt.name[0] != '\0') return RTDBD_EMBED_RESULT_DUPLICATE;
        uint32_t existing = 0u;
        int frc = indurtdb_h_find_by_name_in(g_h, d->partition, d->name, &existing);
        if (frc == INDURTDB_OK) return RTDBD_EMBED_RESULT_DUPLICATE;
        if (frc == INDURTDB_ERR_BUSY) return RTDBD_EMBED_RESULT_BUSY;
        if (frc != INDURTDB_ERR_NOT_FOUND) return RTDBD_EMBED_RESULT_INTERNAL;
    }

    for (size_t i = 0; i < count; ++i) {
        const rtdbd_embed_point_def_t* d = &defs[i];
        int rc = indurtdb_h_create_point_in(g_h, d->partition, d->point_id,
                                            d->name, (int)d->type, (int)d->access);
        if (rc == INDURTDB_OK) continue;
        for (size_t j = i; j > 0u; --j) {
            const rtdbd_embed_point_def_t* done = &defs[j - 1u];
            (void)indurtdb_h_delete_point_in(g_h, done->partition, done->point_id);
        }
        if (rc == INDURTDB_ERR_FULL) return RTDBD_EMBED_RESULT_FULL;
        if (rc == INDURTDB_ERR_BUSY) return RTDBD_EMBED_RESULT_BUSY;
        if (rc == INDURTDB_ERR_ARG)  return RTDBD_EMBED_RESULT_INVALID_ARG;
        return RTDBD_EMBED_RESULT_INTERNAL;
    }
    return RTDBD_EMBED_RESULT_OK;
}

int rtdbd_embed_health(const rtdbd_runtime_t* rt, rtdbd_health_t* out)
{
    if (!rt || rt != g_active_rt || rt->stopped) {
        return RTDBD_EMBED_ERR_ARG;
    }
    if (!rt->started) return RTDBD_EMBED_ERR_STATE; /* prepared 尚未启动 */
    int health = rtdbd_self_check_core(g_h);
    bool conn_table_ok = (conn_table_check(g_conns, (int)g_max_clients) == 0);
    if (!conn_table_ok && health != RTDBD_HEALTH_UNHEALTHY) {
        g_stats.health = RTDBD_HEALTH_UNHEALTHY;
    }
    if (out) {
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
        for (int i = 0; i < g_conn_high; ++i) {
            rtdbd_conn_t* c = g_conns[i];
            if (c && c->fd >= 0) nc++;
        }
        rtdbd_dispatch_health_fill(health, &counts, nc, conn_table_ok, out);
    }
    return RTDBD_EMBED_OK;
}

int rtdbd_embed_dump_stats(rtdbd_runtime_t* rt, const char* path)
{
    if (!rt || rt != g_active_rt || rt->stopped) {
        return RTDBD_EMBED_ERR_ARG;
    }
    if (!rt->started) return RTDBD_EMBED_ERR_STATE; /* prepared 尚未启动 */
    const char* out_path = (path && path[0]) ? path : g_stats_file;
    if (!out_path || !out_path[0]) return RTDBD_EMBED_ERR_ARG;
    if (rtdbd_self_check() != RTDBD_HEALTH_UNHEALTHY &&
        conn_table_check(g_conns, (int)g_max_clients) != 0) {
        g_stats.health = RTDBD_HEALTH_UNHEALTHY;
    }
    FILE* fp = fopen(out_path, "w");
    if (!fp) return RTDBD_EMBED_ERR_IO;
    uint32_t nc = 0;
    for (int i = 0; i < (int)g_max_clients; ++i) {
        rtdbd_conn_t* c = g_conns[i];
        if (c && c->fd >= 0) nc++;
    }
    fprintf(fp, "n_conns          = %u\n", nc);
    rtdbd_stats_dump(fp);
    fclose(fp);
    return RTDBD_EMBED_OK;
}

int rtdbd_embed_stop(rtdbd_runtime_t* rt, bool keep_shm)
{
    if (!rt) return RTDBD_EMBED_ERR_ARG;
    /* 单例运行时只接受本库句柄，避免对任意非空指针解引用（#44 评审 P2-6）。 */
    if (rt != &g_rt_obj) return RTDBD_EMBED_ERR_ARG;
    if (rt->stopped) return RTDBD_EMBED_OK; /* 幂等 */
    if (rt != g_active_rt || (!rt->prepared && !rt->started)) {
        return RTDBD_EMBED_ERR_STATE;
    }
    runtime_teardown(keep_shm, rt->started);
    rt->prepared = false;
    rt->started  = false;
    rt->stopped  = true;
    if (g_active_rt == rt) g_active_rt = NULL;
    return RTDBD_EMBED_OK;
}

void rtdbd_embed_destroy(rtdbd_runtime_t* rt)
{
    if (!rt) return;
    if (rt == g_active_rt && (rt->prepared || (rt->started && !rt->stopped))) {
        /* prepared 时若挂接既有段则保段（避免误删旧段）；新段/运行中按原语义清理。 */
        bool keep = rt->prepared ? rt->segment_existed : false;
        (void)rtdbd_embed_stop(rt, keep);
    }
    if (rt == &g_rt_obj) {
        rt->prepared = false;
        rt->started = false;
        rt->stopped = false;
        rt->segment_existed = false;
        rt->log_fn = NULL;
        rt->log_ctx = NULL;
        rt->change_fn = NULL;
        rt->change_ctx = NULL;
    }
    if (g_active_rt == rt) g_active_rt = NULL;
}
