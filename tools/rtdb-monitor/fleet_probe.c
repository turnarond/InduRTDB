/**
 * @file fleet_probe.c
 * @brief PC 侧 VSOA 状态探针：只读访问一台 rtdbd-device-agent。
 *
 * 用法: rtdb_fleet_probe <ip> <port> [stats|points]
 *   stats （缺省）：5 组 stats 计数器 + cluster{members,point_total}
 *   points        ：分页 point/list + 逐点 point/get，输出 id/name/type/... 与
 *                   原始 value_bits/value_str（由 Python 侧按类型解码）
 * 口令从环境变量 RTDB_MONITOR_AGENT_PASSWD 读取，避免 ps 泄漏。
 * 输出: 单行 JSON，失败时 ok=false 并带 error 字段。
 *
 * 只读约束：本探针不调用任何写类 URL（写点、批量写、peers set 均不出现）。
 * 缓冲区受 VSOA adapter resp[8192] 约束：list 单页 ≤107 条（仅 GET 可用，批量读未镜像）。
 */
#include <rtdbd/protocol.h>
#include "session/rtdbd_session.h"
#include "vsoa/vsoa_adapter.h"
#include "rtdbd_notify_latency.h"

#include <vsoa_client.h>

#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <time.h>

#define PROBE_BUF       8192u   /* 必须 ≥ adapter resp[8192] */
#define PROBE_POINT_MAX 4096u   /* 单进程探针上限，超出截断并置 capped */
#define PROBE_PAGE_MAX  32u     /* points 模式分页上限，防止病态点位表拖死请求 */
#define PROBE_STATS_PAGE_MAX 4u /* stats 模式只数前 4 页（≤428 点），不吃掉在线判定预算 */

typedef struct {
    bool done;
    uint8_t status;
    uint8_t data[PROBE_BUF];
    size_t len;
} rpc_ctx_t;

/* 探针内部点位缓存（含值快照）。静态分配，避免 4k 点撑爆栈。 */
typedef struct {
    uint32_t point_id;
    uint8_t  type;
    uint8_t  access;
    uint32_t partition;
    char     name[64];
    uint16_t value_status;
    rtdbd_get_resp_t value;
} probe_point_t;

static probe_point_t g_points[PROBE_POINT_MAX];

/* 上界自证：分页预算 × 单页硬上限不得超过静态数组容量，
 * 否则 PROBE_POINT_MAX 守卫不可达、截断会静默。 */
RTDBD_STATIC_ASSERT((PROBE_PAGE_MAX * (PROBE_BUF / sizeof(rtdbd_point_info_t)))
                        <= PROBE_POINT_MAX,
                    "PROBE_POINT_MAX must cover the full page budget");

static void on_rpc(void *arg, vsoa_client_t *c, vsoa_header_t *hdr, vsoa_payload_t *pl)
{
    (void)c;
    rpc_ctx_t *ctx = (rpc_ctx_t *)arg;
    if (!ctx || !hdr) return;
    ctx->status = hdr->status;
    ctx->len = 0;
    if (pl && pl->data && pl->data_len > 0u) {
        size_t n = pl->data_len < sizeof(ctx->data) ? pl->data_len : sizeof(ctx->data);
        memcpy(ctx->data, pl->data, n);
        ctx->len = n;
    }
    ctx->done = true;
}

static bool call_path(vsoa_client_t *client, const char *path,
                      const void *req, size_t req_len, rpc_ctx_t *ctx)
{
    vsoa_url_t url;
    memset(&url, 0, sizeof(url));
    char full[128];
    (void)snprintf(full, sizeof(full), "/indurtdb/v1%s", path);
    url.url = full;
    url.url_len = strlen(full);

    vsoa_payload_t pl;
    memset(&pl, 0, sizeof(pl));
    if (req && req_len > 0u) {
        pl.data = (void *)req;
        pl.data_len = (uint32_t)req_len;
    }

    memset(ctx, 0, sizeof(*ctx));
    struct timespec timeout = { 3, 0 };
    if (!vsoa_client_call(client, VSOA_CLIENT_RPC_METHOD_GET, &url, &pl,
                          on_rpc, ctx, &timeout)) {
        return false;
    }
    for (int i = 0; i < 600 && !ctx->done; ++i) {
        fd_set rfds;
        FD_ZERO(&rfds);
        vsoa_client_fds(client, &rfds);
        struct timeval tv = { 0, 10000 };
        if (select(FD_SETSIZE, &rfds, NULL, NULL, &tv) > 0)
            vsoa_client_input_fds(client, &rfds);
    }
    return ctx->done && ctx->status == 0x80u;
}

static void print_error(const char *msg)
{
    printf("{\"ok\":false,\"error\":\"%s\"}\n", msg);
}

static void json_escape(const char *src, char *out, size_t cap)
{
    size_t j = 0;
    if (cap == 0u) return;
    for (size_t i = 0; src && src[i] != '\0' && j + 2u < cap; ++i) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == '"' || ch == '\\') {
            out[j++] = '\\';
            out[j++] = (char)ch;
        } else if (ch < 0x20u) {
            out[j++] = ' ';
        } else {
            out[j++] = (char)ch;
        }
    }
    out[j] = '\0';
}

/* 分页拉全量点位元数据（不读值）。返回 false = RPC 失败（区别于“空表”）。
 * max_pages 由调用方给定：points 模式全量，stats 模式限页以免拖垮在线判定。
 * 页预算耗尽仍未见空页 ⇒ capped=true（不虚报精确总数）。 */
static bool collect_points(vsoa_client_t *client, uint32_t max_pages,
                           size_t *out_n, bool *capped, uint32_t *out_pages)
{
    uint32_t offset = 0u;
    size_t n = 0u;
    *capped = false;
    *out_pages = 0u;
    bool page_budget_hit = true;
    for (uint32_t page = 0u; page < max_pages; ++page) {
        rtdbd_list_req_t req;
        memset(&req, 0, sizeof(req));
        req.max = 0u;               /* 0 = 服务端按 resp 容量截断（VSOA 107 条） */
        req.offset = offset;        /* 起始 point_id，非索引 */
        req.partition = RTDBD_PARTITION_ALL;
        rpc_ctx_t ctx;
        if (!call_path(client, "/point/list", &req, sizeof(req), &ctx)) return false;
        uint32_t got = (uint32_t)(ctx.len / sizeof(rtdbd_point_info_t));
        if (got == 0u) { page_budget_hit = false; break; }
        (*out_pages)++;
        for (uint32_t i = 0u; i < got; ++i) {
            rtdbd_point_info_t pi;
            memcpy(&pi, ctx.data + (size_t)i * sizeof(pi), sizeof(pi));
            if (n >= PROBE_POINT_MAX) { *capped = true; *out_n = n; return true; }
            probe_point_t *dst = &g_points[n++];
            memset(dst, 0, sizeof(*dst));
            dst->point_id  = pi.point_id;
            dst->type      = pi.type;
            dst->access    = pi.access;
            dst->partition = pi.partition;
            memcpy(dst->name, pi.name, sizeof(dst->name) - 1u);
            dst->name[sizeof(dst->name) - 1u] = '\0';
            dst->value_status = 0xFFFFu; /* 未取到值（与协议真实 status 区分） */
            offset = pi.point_id + 1u;
        }
        /* 页内条数小于服务端硬上限 ⇒ 已扫描到 max_points，分页结束。 */
        if (got < (uint32_t)(PROBE_BUF / sizeof(rtdbd_point_info_t))) {
            page_budget_hit = false;
            break;
        }
    }
    if (page_budget_hit) *capped = true; /* 页预算耗尽，总数未知 */
    *out_n = n;
    return true;
}

/* 逐点读值：VSOA 侧只镜像了 /point/get，未实现 /point/batch_read
 * （opcode 19 在适配器无分支，回空体 status=OK），故不能批量取。
 * 单点失败只影响该点（value_status 非 OK），不整体失败。 */
static void collect_values(vsoa_client_t *client, size_t n)
{
    for (size_t i = 0u; i < n; ++i) {
        rtdbd_get_req_t req;
        memset(&req, 0, sizeof(req));
        req.point_id = g_points[i].point_id;
        rpc_ctx_t ctx;
        if (!call_path(client, "/point/get", &req, sizeof(req), &ctx)) continue;
        if (ctx.len < sizeof(rtdbd_get_resp_t)) continue;
        rtdbd_get_resp_t val;
        memcpy(&val, ctx.data, sizeof(val));
        g_points[i].value_status = RTDBD_ST_OK;
        g_points[i].value = val;
    }
}

/* 集群成员数：/sync/peers/get 只回 count + 定长表。失败返回 false。 */
static bool collect_members(vsoa_client_t *client, uint32_t *out_members)
{
    rpc_ctx_t ctx;
    if (!call_path(client, "/sync/peers/get", NULL, 0u, &ctx)) return false;
    if (ctx.len < sizeof(uint32_t)) return false;
    uint32_t count = 0u;
    memcpy(&count, ctx.data, sizeof(count));
    if (count > RTDBD_PEER_MAX) count = RTDBD_PEER_MAX;
    *out_members = count;
    return true;
}

static int run_stats(vsoa_client_t *client)
{
    rpc_ctx_t sync, snap, defer, gate, notify;
    if (!call_path(client, "/stats/sync", NULL, 0u, &sync) ||
        !call_path(client, "/stats/snapshot", NULL, 0u, &snap) ||
        !call_path(client, "/stats/defer", NULL, 0u, &defer) ||
        !call_path(client, "/stats/notify-gate", NULL, 0u, &gate) ||
        !call_path(client, "/stats/notify", NULL, 0u, &notify)) {
        print_error("stats rpc failed");
        return 4;
    }

    rtdbd_sync_stats_pod_t s;
    rtdbd_snapshot_stats_pod_t p;
    rtdbd_defer_stats_pod_t d;
    rtdbd_notify_counters_t g;
    rtdbd_notify_latency_stats_t n;
    if (sync.len < sizeof(s) || snap.len < sizeof(p) || defer.len < sizeof(d) ||
        gate.len < sizeof(g) || notify.len < sizeof(n)) {
        print_error("stats payload too short");
        return 4;
    }
    memcpy(&s, sync.data, sizeof(s));
    memcpy(&p, snap.data, sizeof(p));
    memcpy(&d, defer.data, sizeof(d));
    memcpy(&g, gate.data, sizeof(g));
    memcpy(&n, notify.data, sizeof(n));

    /* cluster 段：探针自证，失败输出 null 而不是假装 0。 */
    uint32_t members = 0u;
    bool has_members = collect_members(client, &members);
    size_t point_n = 0u;
    bool point_capped = false;
    uint32_t pages = 0u;
    bool has_points = collect_points(client, PROBE_STATS_PAGE_MAX,
                                     &point_n, &point_capped, &pages);
    (void)pages;

    printf("{\"ok\":true,\"sync\":{"
           "\"current_epoch\":%llu,\"known_max_epoch\":%llu,"
           "\"hello_count\":%u,\"peer_state_valid_count\":%u,"
           "\"pull_full_sent_count\":%u,\"connector_n\":%u,"
           "\"connector_connected_n\":%u,\"candidates_n\":%u,"
           "\"select_ok\":%u,\"winner_epoch\":%llu,\"winner_is_self\":%u,"
           "\"epoch_restored\":%u},\"snapshot\":{"
           "\"wall_ms\":%llu,\"frames\":%llu,\"bytes\":%llu,\"point_count\":%llu},"
           "\"defer\":{\"deferred_ops\":%llu,\"callback_reconnect_attempts\":%llu,"
           "\"sub_rebuild_ok\":%llu,\"caps_reset_ok\":%llu},"
           "\"notify_gate\":{\"rbe_gate_hits\":%llu,\"rbe_gate_misses\":%llu,"
           "\"snapshot_done_caps_only\":%llu,\"peer_notify_leak\":%llu},"
           "\"notify\":{\"count\":%llu,\"max_ns\":%llu,\"last_ns\":%llu,"
           "\"last_write_seq\":%llu,\"dropped_unpaired\":%llu},"
           "\"cluster\":{\"members\":",
           (unsigned long long)s.current_epoch, (unsigned long long)s.known_max_epoch,
           s.hello_count, s.peer_state_valid_count, s.pull_full_sent_count,
           s.connector_n, s.connector_connected_n, s.candidates_n, s.select_ok,
           (unsigned long long)s.winner_epoch, s.winner_is_self, s.epoch_restored,
           (unsigned long long)p.wall_ms, (unsigned long long)p.frames,
           (unsigned long long)p.bytes, (unsigned long long)p.point_count,
           (unsigned long long)d.deferred_ops,
           (unsigned long long)d.callback_reconnect_attempts,
           (unsigned long long)d.sub_rebuild_ok, (unsigned long long)d.caps_reset_ok,
           (unsigned long long)g.rbe_gate_hits, (unsigned long long)g.rbe_gate_misses,
           (unsigned long long)g.snapshot_done_caps_only,
           (unsigned long long)g.peer_notify_leak,
           (unsigned long long)n.count, (unsigned long long)n.max_ns,
           (unsigned long long)n.last_ns, (unsigned long long)n.last_write_seq,
           (unsigned long long)n.dropped_unpaired);
    if (has_members) printf("%u", members); else printf("null");
    printf(",\"point_total\":");
    if (has_points) printf("%zu", point_n); else printf("null");
    printf(",\"point_total_capped\":%s}}\n",
           (has_points && point_capped) ? "true" : "false");
    return 0;
}

static int run_points(vsoa_client_t *client)
{
    size_t n = 0u;
    bool capped = false;
    uint32_t pages = 0u;
    if (!collect_points(client, PROBE_PAGE_MAX, &n, &capped, &pages)) {
        print_error("point/list rpc failed");
        return 4;
    }
    collect_values(client, n);

    printf("{\"ok\":true,\"count\":%zu,\"capped\":%s,\"pages\":%u,\"points\":[",
           n, capped ? "true" : "false", pages);
    for (size_t i = 0u; i < n; ++i) {
        const probe_point_t *pt = &g_points[i];
        char name[160];
        char vsrc[sizeof(pt->value.value_str) + 1u];
        char vstr[96];
        memcpy(vsrc, pt->value.value_str, sizeof(pt->value.value_str));
        vsrc[sizeof(vsrc) - 1u] = '\0';
        json_escape(pt->name, name, sizeof(name));
        json_escape(vsrc, vstr, sizeof(vstr));
        printf("%s{\"id\":%u,\"name\":\"%s\",\"type\":%u,\"access\":%u,"
               "\"partition\":%u,\"value_status\":%u,\"quality\":%u,"
               "\"value_bits\":%llu,\"value_str\":\"%s\","
               "\"ts\":%llu,\"sourceTs\":%llu}",
               i ? "," : "", pt->point_id, name, (unsigned)pt->type,
               (unsigned)pt->access, pt->partition,
               (unsigned)pt->value_status, (unsigned)pt->value.quality,
               (unsigned long long)pt->value.value_bits, vstr,
               (unsigned long long)pt->value.timestamp_ns,
               (unsigned long long)pt->value.source_ts_ns);
    }
    printf("]}\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        print_error("usage: rtdb_fleet_probe <ip> <port> [stats|points]");
        return 2;
    }
    const char *mode = (argc >= 4) ? argv[3] : "stats";
    if (strcmp(mode, "stats") != 0 && strcmp(mode, "points") != 0) {
        print_error("unknown mode");
        return 2;
    }
    const char *passwd = getenv("RTDB_MONITOR_AGENT_PASSWD");
    if (!passwd || passwd[0] == '\0') {
        print_error("RTDB_MONITOR_AGENT_PASSWD missing");
        return 2;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)atoi(argv[2]));
    if (inet_pton(AF_INET, argv[1], &addr.sin_addr) != 1) {
        print_error("bad ip");
        return 2;
    }

    vsoa_client_t *client = vsoa_client_create(NULL, NULL);
    if (!client) {
        print_error("client create failed");
        return 3;
    }
    struct timespec timeout = { 3, 0 };
    char info[256] = { 0 };
    if (!vsoa_client_connect(client, (const struct sockaddr *)&addr, sizeof(addr),
                             &timeout, passwd, info, sizeof(info))) {
        print_error("connect failed");
        vsoa_client_close(client);
        return 3;
    }

    int rc = (strcmp(mode, "points") == 0) ? run_points(client) : run_stats(client);
    vsoa_client_close(client);
    return rc;
}
