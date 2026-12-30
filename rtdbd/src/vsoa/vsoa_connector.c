/**
 * @file vsoa_connector.c
 * @brief S2b：connector 纯逻辑判据（bind/peers-file/入站页）；SDK 生命周期另见后续切片。
 */
#include "vsoa/vsoa_connector.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vsoa/vsoa_sync_protocol.h"
#include "vsoa/vsoa_adapter.h" /* RTDBD_VSOA_URL_PREFIX + POD 定义（无 VSOA SDK 符号，OFF 构建安全） */
#include "cluster/rtdbd_sync_logic.h"
#include "cluster/rtdbd_epoch.h" /* epoch 分离：observe_known_max / current */
#include "logbuf.h" /* issue #42：全局日志 sink（嵌入宿主接管诊断输出） */
#include "stats.h" /* T4a/P3：snapshot_stats 生产埋点 */

/* 出站 URL 单一来源（宏）——供连接器出站与单测共用，OFF 构建亦可见。 */
const char *rtdbd_connector_sync_hello_url(void)
{
    return RTDBD_VSOA_URL_PREFIX "/sync/hello";
}

const char *rtdbd_connector_pull_full_url(void)
{
    return RTDBD_VSOA_URL_PREFIX "/sync/snapshot/full";
}

bool rtdbd_connector_bind_addr_valid(const char *addr)
{
    struct in_addr a;
    if (!addr || !*addr) return false;
    if (strchr(addr, ':')) return false; /* 本切片仅 IPv4 */
    if (inet_pton(AF_INET, addr, &a) != 1) return false;
    return a.s_addr != 0u && a.s_addr != htonl(INADDR_ANY); /* 拒 0.0.0.0 */
}

uint32_t rtdbd_connector_parse_peers(const char *text, size_t len,
                                     rtdbd_connector_peer_t *out, uint32_t cap,
                                     const char *self_addr)
{
    uint32_t n = 0u;
    if (!text || !out || cap == 0u) return 0u;
    const char *p = text, *end = text + len;
    while (p < end && n < cap) {
        const char *line_end = p;
        while (line_end < end && *line_end != '\n') ++line_end;
        size_t llen = (size_t)(line_end - p);
        char line[160];
        if (llen >= sizeof(line)) llen = sizeof(line) - 1u;
        memcpy(line, p, llen);
        line[llen] = '\0';
        char addr[64] = {0}, node[32] = {0};
        if (sscanf(line, "%63s %31s", addr, node) == 2 &&
            rtdbd_connector_bind_addr_valid(addr) &&
            (!self_addr || strcmp(addr, self_addr) != 0)) {
            memcpy(out[n].addr, addr, sizeof(out[n].addr));
            memcpy(out[n].node_id, node, sizeof(out[n].node_id));
            ++n;
        }
        p = line_end + 1u;
    }
    return n;
}

bool rtdbd_connector_apply_page_valid(const void *hdr, size_t hdr_len)
{
    if (!hdr || hdr_len != sizeof(rtdbd_sync_snapshot_apply_hdr_t)) return false;
    const rtdbd_sync_snapshot_apply_hdr_t *h =
        (const rtdbd_sync_snapshot_apply_hdr_t *)hdr;
    if (h->total_pages == 0u || h->total_pages > RTDBD_SYNC_APPLY_MAX_PAGES) return false;
    if (h->page_index >= h->total_pages) return false;
    if (h->n_points == 0u || h->n_points > RTDBD_SYNC_APPLY_MAX_POINTS) return false;
    return true;
}

/* v3.12.1 issue #30 缺陷3：断连判定与清理纯逻辑（无 SDK 依赖，OFF 构建可直测）。
 * libvsoa 1.9.1 在 input_fds 检测断连时先置 connected=false 再返回 false；
 * 只有两个信号同时为假才判为断连，避免瞬时读错误引发重建抖动。 */
bool rtdbd_connector_disconnect_should_rebuild(bool input_ok, bool sdk_connected)
{
    return !input_ok && !sdk_connected;
}

void rtdbd_connector_disconnect_reset(uint8_t *hello_ok,
                                      rtdbd_peer_digest_t *peer_state,
                                      uint64_t *last_sync_hello_ns)
{
    if (!hello_ok || !peer_state || !last_sync_hello_ns) return;
    *hello_ok = 0u;
    memset(peer_state, 0, sizeof(*peer_state));
    *last_sync_hello_ns = 0u;
}

#ifdef INDURTDB_ENABLE_VSOA

/* 产品侧 connector（仅 VSOA 构建）：每 peer 一个 client，同步 connect；
 * fd/input 由主循环统一 poll 驱动。断连检测在 input/refresh/retry 三个主循环入口完成，
 * 重建由既有 2s retry_once 驱动（SDK 限制回调内不可 connect）。 */
#define RTDBD_CONNECTOR_MAX_PEERS 8u
#define RTDBD_CONNECTOR_DEF_PORT  18998u /* S2c：peer server 端口（admin loopback 18999 不接 sync_peer） */

struct rtdbd_connector {
    vsoa_client_t *clients[RTDBD_CONNECTOR_MAX_PEERS];
    uint8_t        hello_ok[RTDBD_CONNECTOR_MAX_PEERS]; /* 通用 hello 结果（0/1） */
    rtdbd_peer_digest_t peer_state[RTDBD_CONNECTOR_MAX_PEERS]; /* 主动 /sync/hello 回包投影 */
    rtdbd_connector_peer_t peers[RTDBD_CONNECTOR_MAX_PEERS]; /* 配置来源（含失败者） */
    uint64_t       last_attempt_ns[RTDBD_CONNECTOR_MAX_PEERS];
    uint64_t       last_sync_hello_ns[RTDBD_CONNECTOR_MAX_PEERS];
    /* issue #38：通用 hello 最近发送时刻；连接仍在但 hello 回调丢失时按周期重发，
     * 避免 hello_ok 永久为 0 → 永不发 sync hello → 永远无候选/不拉取。 */
    uint64_t       last_hello_ns[RTDBD_CONNECTOR_MAX_PEERS];
    char           token[64];
    char           service_id[64];
    uint32_t n;
};

/* P10/P11：/sync/hello 异步回调——解析回包 digest 入 peer_state（主动源）。 */
static void connector_sync_hello_cb(void *arg, vsoa_client_t *c, vsoa_header_t *h, vsoa_payload_t *p)
{
    (void)c;
    rtdbd_peer_digest_t *st = (rtdbd_peer_digest_t *)arg;
    if (!h || h->status != 0x80u || !p || !p->data ||
        p->data_len != sizeof(rtdbd_sync_hello_resp_t)) return;
    rtdbd_sync_hello_resp_t r;
    memcpy(&r, p->data, sizeof(r));
    /* epoch 分离：主动回包与候选投影同源——观察进 known_max，供 sync_tick 门1 使用。 */
    rtdbd_epoch_observe_known_max(r.epoch);
    st->epoch = r.epoch;
    st->struct_hash = r.struct_hash;
    st->value_digest = r.value_digest;
    st->n_points = r.n_points;
    memcpy(st->node_id, r.node_id, sizeof(st->node_id) - 1u);
    st->valid = true;
}

/* 发 /sync/hello 出站（通用 hello 成功后由主循环 tick 调用）。 */
bool rtdbd_connector_send_sync_hello(rtdbd_connector_t *c, uint32_t idx)
{
    if (!c || idx >= c->n || !c->clients[idx] || !c->hello_ok[idx]) return false;
    rtdbd_sync_hello_req_t rq;
    memset(&rq, 0, sizeof(rq));
    rq.epoch = rtdbd_epoch_current(); /* 声明本机已应用 epoch，供对端 observe_known_max */
    vsoa_url_t url; memset(&url, 0, sizeof(url));
    url.url = (char *)rtdbd_connector_sync_hello_url();
    url.url_len = strlen(url.url);
    vsoa_payload_t pl; memset(&pl, 0, sizeof(pl));
    pl.data = (char *)&rq; pl.data_len = sizeof(rq);
    return vsoa_client_call(c->clients[idx], VSOA_CLIENT_RPC_METHOD_GET, &url, &pl,
                            connector_sync_hello_cb, &c->peer_state[idx], NULL);
}

/* 取第 idx 个 peer 的主动 digest 状态（sync_tick 合并用）。 */
const rtdbd_peer_digest_t *rtdbd_connector_peer_state(rtdbd_connector_t *c, uint32_t idx)
{
    return c && idx < c->n ? &c->peer_state[idx] : NULL;
}

uint32_t rtdbd_connector_n(rtdbd_connector_t *c)
{
    return c ? c->n : 0u;
}

/* ---- P10/P11：出站拉全量（client call /sync/snapshot/full） ---- */
static rtdbd_connector_pull_apply_fn g_pull_apply_fn = NULL;
static void *g_pull_apply_ctx = NULL;
static uint64_t g_pull_start_ns = 0u; /* T4a/P3：本次全量拉取起点（page 0） */
static uint64_t g_pull_last_progress_ns = 0u; /* issue #38：最近页进度（发送/回调） */
static bool g_pull_in_flight = false;
static uint64_t g_pull_epoch = 0u;
static uint32_t g_pull_next_page = 0u;
static uint32_t g_pull_total_pages = 0u;
static uint32_t g_pull_peer_idx = 0u;
static bool g_pull_page_pending = false;
static uint32_t g_pull_pages_in_flight = 0u;

bool rtdbd_connector_pull_in_flight(const rtdbd_connector_t *c)
{ (void)c; return g_pull_in_flight; }

uint64_t rtdbd_connector_pull_epoch(const rtdbd_connector_t *c)
{ (void)c; return g_pull_epoch; }

uint32_t rtdbd_connector_pull_next_page(const rtdbd_connector_t *c)
{ (void)c; return g_pull_next_page; }

bool rtdbd_connector_pull_page_pending(const rtdbd_connector_t *c)
{ (void)c; return g_pull_page_pending; }

bool rtdbd_connector_pull_window_open(const rtdbd_connector_t *c, uint32_t max_pages)
{ (void)c; return g_pull_pages_in_flight < max_pages; }


static uint64_t connector_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* issue #38：丢弃本次拉取状态（停滞看门狗/失败重置），下一轮从 page 0 重新开始。 */
static void connector_pull_reset(void)
{
    g_pull_in_flight = false;
    g_pull_page_pending = false;
    g_pull_pages_in_flight = 0u;
    g_pull_next_page = 0u;
    g_pull_total_pages = 0u;
    g_pull_epoch = 0u;
    g_pull_last_progress_ns = 0u;
}

static void mark_disconnected(rtdbd_connector_t *c, uint32_t idx);

bool rtdbd_connector_pull_watchdog(rtdbd_connector_t *c, uint64_t timeout_ns)
{
    const uint64_t now = connector_now_ns();
    if (!rtdbd_pull_stalled(now, g_pull_last_progress_ns, g_pull_in_flight, timeout_ns)) {
        return false;
    }
    connector_pull_reset();
    /* issue #38：停滞可能是"半死连接"（is_connect 仍真但响应不再返回）——
     * 仅重置拉取会在旧连接上无限重试；强制断开，由 retry_once 重建连接。
     * 重连后 tick 会重新 hello/选源并从 page 0 拉取。 */
    if (c && g_pull_peer_idx < c->n && c->clients[g_pull_peer_idx]) {
        mark_disconnected(c, g_pull_peer_idx);
    }
    return true;
}

static uint32_t g_pull_ids[RTDBD_SYNC_APPLY_MAX_PAGES * RTDBD_SYNC_APPLY_MAX_POINTS];
static indurtdb_point_t g_pull_pts[RTDBD_SYNC_APPLY_MAX_PAGES * RTDBD_SYNC_APPLY_MAX_POINTS];

void rtdbd_connector_set_pull_apply(rtdbd_connector_pull_apply_fn fn, void *ctx)
{
    g_pull_apply_fn = fn; g_pull_apply_ctx = ctx;
}

static void connector_pull_full_cb(void *arg, vsoa_client_t *c, vsoa_header_t *h, vsoa_payload_t *p)
{
    (void)c; (void)arg;
    g_pull_last_progress_ns = connector_now_ns(); /* issue #38：任一页响应即算进度 */
    if (!h || h->status != 0x80u || !p || !p->param) {
        connector_pull_reset();
        return;
    }
    const rtdbd_sync_snapshot_apply_hdr_t *hdr =
        (const rtdbd_sync_snapshot_apply_hdr_t *)p->param;
    if (p->param_len < sizeof(*hdr)) {
        connector_pull_reset();
        return;
    }
    if (hdr->n_points == 0u) {
        /* issue #38：窗口预取的越界页（page>=total）空响应非致命——只释放
         * in-flight 槽位，不把整次拉取重置回 page 0；界内空页仍按异常重置。 */
        if (rtdbd_pull_empty_page_ignorable(hdr->page_index, hdr->total_pages)) {
            if (g_pull_pages_in_flight > 0u) --g_pull_pages_in_flight;
            g_pull_page_pending = false;
            return;
        }
        connector_pull_reset();
        return;
    }
    const uint32_t n = hdr->n_points;
    if (n > RTDBD_SYNC_APPLY_MAX_POINTS || !p->data ||
        p->param_len != sizeof(*hdr) + (size_t)n * sizeof(uint32_t) ||
        p->data_len != (size_t)n * sizeof(indurtdb_point_t)) {
        connector_pull_reset();
        return;
    }
    const uint32_t *ids = (const uint32_t *)(hdr + 1);
    const indurtdb_point_t *pts = (const indurtdb_point_t *)p->data;
    uint32_t out_n = 0u;
    if (!rtdbd_connector_apply_absorb(hdr->epoch, hdr->node_id, hdr->total_pages,
                                      hdr->page_index, ids, pts, n,
                                      g_pull_ids, g_pull_pts, &out_n)) {
        connector_pull_reset();
        return;
    }
    if (g_pull_pages_in_flight > 0u) --g_pull_pages_in_flight;
    g_pull_page_pending = false;
    if (out_n == 0u) {
        if (hdr->page_index + 1u > g_pull_next_page)
            g_pull_next_page = hdr->page_index + 1u;
        g_pull_total_pages = hdr->total_pages;
        g_pull_epoch = hdr->epoch;
        g_pull_in_flight = true;
        return;
    }
    if (g_pull_pages_in_flight == 0u) g_pull_in_flight = false;
    if (out_n > 0u) {
        if (g_pull_start_ns != 0u) {
            uint64_t elapsed = connector_now_ns() - g_pull_start_ns;
            rtdbd_stats_note_snapshot_wall_ms(elapsed / 1000000u);
            g_pull_start_ns = 0u;
        }
        if (g_pull_apply_fn)
            g_pull_apply_fn(g_pull_apply_ctx, g_pull_ids, g_pull_pts, out_n, hdr->epoch);
    }
}

bool rtdbd_connector_pull_full(rtdbd_connector_t *c, uint32_t peer_idx, uint32_t page_index, uint64_t epoch_hint)
{
    if (!c || peer_idx >= c->n || !c->clients[peer_idx]) return false;
    g_pull_last_progress_ns = connector_now_ns(); /* issue #38：发出任一页即算进度 */
    rtdbd_sync_snapshot_req_t rq;
    memset(&rq, 0, sizeof(rq));
    rq.page_index = page_index;
    rq.page_size = RTDBD_SYNC_APPLY_MAX_POINTS; /* 63 点/页 */
    if (page_index == 0u) {
        g_pull_start_ns = connector_now_ns(); /* T4a/P3 */
        g_pull_in_flight = true;
        g_pull_epoch = epoch_hint; /* page0 时先记录 winner epoch，避免重复重发 */
        g_pull_next_page = 1u;
        g_pull_total_pages = 0u;
        g_pull_peer_idx = peer_idx;
    }
    vsoa_url_t url; memset(&url, 0, sizeof(url));
    url.url = (char *)rtdbd_connector_pull_full_url();
    url.url_len = strlen(url.url);
    vsoa_payload_t pl; memset(&pl, 0, sizeof(pl));
    pl.data = (char *)&rq; pl.data_len = sizeof(rq);
    g_pull_page_pending = true;
    ++g_pull_pages_in_flight;
    if (g_pull_pages_in_flight > 0u) g_pull_in_flight = true;
    if (g_pull_next_page <= page_index) g_pull_next_page = page_index + 1u;
    return vsoa_client_call(c->clients[peer_idx], VSOA_CLIENT_RPC_METHOD_GET, &url, &pl,
                            connector_pull_full_cb, NULL, NULL);
}

/* 通用 hello 异步回调：只在主循环 input_fds 中触发，记录 status。 */
static void connector_hello_cb(void *arg, vsoa_client_t *c, vsoa_header_t *h, vsoa_payload_t *p)
{
    (void)c;
    uint8_t *ok = (uint8_t *)arg;
    *ok = (h && h->status == 0x80u) ? 1u : 0u;
    (void)p;
}

/* 发送通用 hello（token/service_id 由 --vsoa-token-file 中 sync_peer 条目提供）。 */
static bool connector_send_hello(rtdbd_connector_t *c, uint32_t idx,
                                 const char *token, const char *service_id)
{
    rtdbd_vsoa_hello_req_t hr;
    memset(&hr, 0, sizeof(hr));
    if (!token || !service_id) return false;
    size_t n1 = strlen(token), n2 = strlen(service_id);
    if (n1 >= sizeof(hr.token)) n1 = sizeof(hr.token) - 1u;
    if (n2 >= sizeof(hr.service_id)) n2 = sizeof(hr.service_id) - 1u;
    memcpy(hr.token, token, n1);
    memcpy(hr.service_id, service_id, n2);
    vsoa_url_t url;
    memset(&url, 0, sizeof(url));
    url.url = "/indurtdb/v1/hello"; url.url_len = strlen(url.url);
    vsoa_payload_t payload;
    memset(&payload, 0, sizeof(payload));
    payload.data = (char *)&hr; payload.data_len = sizeof(hr); /* 服务端从 data 读 hello POD */
    return vsoa_client_call(c->clients[idx], 0, &url, &payload,
                            connector_hello_cb, &c->hello_ok[idx], NULL);
}

bool rtdbd_connector_hello_ok(rtdbd_connector_t *c, uint32_t idx)
{
    return c && idx < c->n && c->hello_ok[idx] == 1u;
}

rtdbd_connector_t *rtdbd_connector_create(const rtdbd_connector_peer_t *peers, uint32_t n,
                                           const char *token, const char *service_id)
{
    if (!peers || n == 0u || n > RTDBD_CONNECTOR_MAX_PEERS) return NULL;
    rtdbd_connector_t *c = (rtdbd_connector_t *)calloc(1u, sizeof(*c));
    if (!c) return NULL;
    if (token) { strncpy(c->token, token, sizeof(c->token) - 1u); }
    if (service_id) { strncpy(c->service_id, service_id, sizeof(c->service_id) - 1u); }
    for (uint32_t i = 0u; i < n; ++i) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(RTDBD_CONNECTOR_DEF_PORT);
        if (inet_pton(AF_INET, peers[i].addr, &addr.sin_addr) != 1u) continue;
        /* 保留全部配置 peer：client==NULL 表示启动失败、交给主循环重试。 */
        const uint32_t idx = c->n++;
        c->peers[idx] = peers[i];
        c->last_attempt_ns[idx] = connector_now_ns();
        c->last_sync_hello_ns[idx] = 0u;
        struct timespec connect_timeout = { 3, 0 };
        char connect_info[256] = {0};
        vsoa_client_t *cli = vsoa_client_create(NULL, NULL);
        if (!cli) continue;
        if (!vsoa_client_connect(cli, (const struct sockaddr *)&addr, sizeof(addr),
                                 &connect_timeout, NULL, connect_info, sizeof(connect_info))) {
            irt_logbuf_emit_global(RTDBD_LOG_WARN,
                    "rtdbd connector: defer %s:%u (%s)\n",
                    peers[i].addr, (unsigned)RTDBD_CONNECTOR_DEF_PORT, connect_info);
            vsoa_client_close(cli);
            continue;
        }
        c->clients[idx] = cli;
        /* S2b：主动发通用 hello（同步 token 鉴权；失败不致命，主循环可重试）。 */
        (void)connector_send_hello(c, idx, token, service_id);
        c->last_hello_ns[idx] = connector_now_ns();
    }
    return c;
}

void rtdbd_connector_destroy(rtdbd_connector_t *c)
{
    if (!c) return;
    for (uint32_t i = 0u; i < c->n; ++i) {
        if (c->clients[i]) vsoa_client_close(c->clients[i]);
    }
    free(c);
}
uint32_t rtdbd_connector_connected_n(const rtdbd_connector_t *c)
{
    uint32_t n = 0u;
    if (!c) return 0u;
    for (uint32_t i = 0u; i < c->n; ++i) if (c->clients[i]) ++n;
    return n;
}

/* 断连清理：关闭旧句柄并置空，清掉 hello/digest 陈旧状态；
 * 真正重建由 retry_once 在 2s 周期内完成（不在回调/本函数内 connect）。 */
static void mark_disconnected(rtdbd_connector_t *c, uint32_t idx)
{
    if (!c || idx >= c->n || !c->clients[idx]) return;
    vsoa_client_close(c->clients[idx]);
    c->clients[idx] = NULL;
    rtdbd_connector_disconnect_reset(&c->hello_ok[idx], &c->peer_state[idx],
                                     &c->last_sync_hello_ns[idx]);
    c->last_hello_ns[idx] = 0u;
    c->last_attempt_ns[idx] = connector_now_ns(); /* 重建退避，避免抖动风暴 */
}

void rtdbd_connector_refresh_once(rtdbd_connector_t *c, uint64_t interval_ns)
{
    if (!c || interval_ns == 0u) return;
    const uint64_t now = connector_now_ns();
    for (uint32_t i = 0u; i < c->n; ++i) {
        if (!c->clients[i]) continue;
        /* 静默断连兜底：input 未读到事件时也能通过 is_connect 发现。 */
        if (!vsoa_client_is_connect(c->clients[i])) { mark_disconnected(c, i); continue; }
        if (!c->hello_ok[i]) {
            /* issue #38：连接仍在但通用 hello 回调丢失 → 周期重发；否则 hello_ok
             * 永久为 0，sync hello/候选/拉取全部不会发生（大表清洁构建实测停滞）。 */
            if (rtdbd_connector_retry_due(now, c->last_hello_ns[i], interval_ns)) {
                c->last_hello_ns[i] = now;
                (void)connector_send_hello(c, i, c->token, c->service_id);
            }
            continue;
        }
        if (!rtdbd_connector_retry_due(now, c->last_sync_hello_ns[i], interval_ns)) continue;
        c->last_sync_hello_ns[i] = now;
        if (!rtdbd_connector_send_sync_hello(c, i)) {
            c->last_sync_hello_ns[i] = 0u; /* 失败下一轮立即重试 */
        }
    }
}

void rtdbd_connector_retry_once(rtdbd_connector_t *c, uint64_t interval_ns)
{
    if (!c || interval_ns == 0u) return;
    const uint64_t now = connector_now_ns();
    for (uint32_t i = 0u; i < c->n; ++i) {
        if (c->clients[i]) {
            /* 已连接指针但链路已断：本轮清理，下一轮 retry 重建。 */
            if (!vsoa_client_is_connect(c->clients[i])) mark_disconnected(c, i);
            continue;
        }
        if (!rtdbd_connector_retry_due(now, c->last_attempt_ns[i], interval_ns)) continue;
        c->last_attempt_ns[i] = now;
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(RTDBD_CONNECTOR_DEF_PORT);
        if (inet_pton(AF_INET, c->peers[i].addr, &addr.sin_addr) != 1u) continue;
        vsoa_client_t *cli = vsoa_client_create(NULL, NULL);
        if (!cli) continue;
        struct timespec connect_timeout = { 3, 0 };
        char info[256] = {0};
        if (!vsoa_client_connect(cli, (const struct sockaddr *)&addr, sizeof(addr),
                                 &connect_timeout, NULL, info, sizeof(info))) {
            irt_logbuf_emit_global(RTDBD_LOG_WARN,
                    "rtdbd connector: retry %s failed: %s\n", c->peers[i].addr, info);
            vsoa_client_close(cli);
            continue;
        }
        c->clients[i] = cli;
        c->hello_ok[i] = 0u;
        c->last_sync_hello_ns[i] = 0u;
        memset(&c->peer_state[i], 0, sizeof(c->peer_state[i]));
        (void)connector_send_hello(c, i, c->token, c->service_id);
        c->last_hello_ns[i] = connector_now_ns();
        irt_logbuf_emit_global(RTDBD_LOG_INFO,
                "rtdbd connector: retry %s OK\n", c->peers[i].addr);
    }
}

int rtdbd_connector_fds(rtdbd_connector_t *c, fd_set *rfds)
{
    if (!c || !rfds) return 0;
    int n = 0;
    for (uint32_t i = 0u; i < c->n; ++i) {
        if (c->clients[i]) n += vsoa_client_fds(c->clients[i], rfds);
    }
    return n;
}

void rtdbd_connector_input(rtdbd_connector_t *c, const fd_set *rfds)
{
    if (!c || !rfds) return;
    for (uint32_t i = 0u; i < c->n; ++i) {
        if (!c->clients[i]) continue;
        bool input_ok = vsoa_client_input_fds(c->clients[i], rfds);
        if (rtdbd_connector_disconnect_should_rebuild(
                input_ok, vsoa_client_is_connect(c->clients[i]))) {
            mark_disconnected(c, i);
        }
    }
}

#endif /* INDURTDB_ENABLE_VSOA */

/* ---- P10/P11：候选合并 + 拉全量文件证据 JSON（纯逻辑） ---- */
uint32_t rtdbd_sync_candidates_merge(const rtdbd_peer_digest_t *passive, uint32_t n_passive,
                                     const rtdbd_peer_digest_t *active, uint32_t n_active,
                                     rtdbd_source_candidate_t *out, uint32_t cap,
                                     const char *self_node_id)
{
    uint32_t n = 0u;
    if (!out || cap == 0u) return 0u;
    for (uint32_t src = 0u; src < 2u; ++src) {
        const rtdbd_peer_digest_t *p = src == 0u ? passive : active;
        uint32_t cnt = src == 0u ? n_passive : n_active;
        if (!p) continue;
        for (uint32_t i = 0u; i < cnt && n < cap; ++i) {
            if (!p[i].valid || p[i].node_id[0] == '\0') continue;
            if (self_node_id && strcmp(p[i].node_id, self_node_id) == 0) continue;
            bool dup = false;
            for (uint32_t j = 0u; j < n; ++j) {
                if (strcmp(out[j].node_id, p[i].node_id) == 0) { dup = true; break; }
            }
            if (dup) continue; /* node_id 去重：主动源优先覆盖被动同节点（先到先得） */
            memset(&out[n], 0, sizeof(out[n]));
            out[n].epoch = p[i].epoch;
            out[n].struct_hash = p[i].struct_hash;
            out[n].value_digest = p[i].value_digest;
            out[n].n_points = p[i].n_points;
            memcpy(out[n].node_id, p[i].node_id, sizeof(out[n].node_id) - 1u);
            out[n].valid = true;
            ++n;
        }
    }
    return n;
}

bool rtdbd_pull_evidence_json(const char *source_node_id, uint64_t epoch,
                              uint32_t applied_n, char *out, size_t cap)
{
    if (!source_node_id || !out || cap == 0u) return false;
    int n = snprintf(out, cap,
        "{\"source_node_id\":\"%s\",\"epoch\":%llu,\"applied_n\":%u}",
        source_node_id, (unsigned long long)epoch, (unsigned)applied_n);
    return n > 0 && (size_t)n < cap;
}

/* ---- 入站多页重组（1 组 × 512 页 × 512 点 = 262,144 点，TTL 5s，单线程） ----
 * 219,980 点约 430 页；直接写入调用方输出数组，不再保留第二份点集缓冲。
 * m580cn patch（fix/snapshot-over-100k，f9c8e64）：页数/总点数扩容；上游合并后清理。 */
#define RTDBD_APPLY_MAX_TOTAL (RTDBD_SYNC_APPLY_MAX_PAGES * RTDBD_SYNC_APPLY_MAX_POINTS)
#define RTDBD_APPLY_PAGE_WORDS ((RTDBD_SYNC_APPLY_MAX_PAGES + 63u) / 64u)
typedef struct {
    bool     in_use;
    uint64_t epoch;
    char     node_id[32];
    uint32_t total_pages;
    uint64_t got_mask[RTDBD_APPLY_PAGE_WORDS];
    uint32_t count;
    time_t   last_ns;         /* 简化：秒；TTL 5s */
} apply_slot_t;

static apply_slot_t g_apply_slots[1];

/* issue #42：运行时 stop/start 复位拉取在途/重组全局态（单线程调用）。 */
void rtdbd_connector_reset_state(void)
{
#ifdef INDURTDB_ENABLE_VSOA
    g_pull_apply_fn = NULL;
    g_pull_apply_ctx = NULL;
    g_pull_start_ns = 0u;
    g_pull_last_progress_ns = 0u;
    connector_pull_reset();
#endif
    memset(g_apply_slots, 0, sizeof(g_apply_slots));
}

bool rtdbd_connector_apply_absorb(uint64_t epoch, const char *node_id,
                                  uint32_t total_pages, uint32_t page_index,
                                  const uint32_t *ids, const indurtdb_point_t *pts,
                                  uint32_t n_points,
                                  uint32_t *out_ids, indurtdb_point_t *out_pts,
                                  uint32_t *out_count)
{
    if (!node_id || !ids || !pts || !out_ids || !out_pts || !out_count) return false;
    *out_count = 0u;
    if (total_pages == 0u || total_pages > RTDBD_SYNC_APPLY_MAX_PAGES ||
        page_index >= total_pages || n_points == 0u ||
        n_points > RTDBD_SYNC_APPLY_MAX_POINTS) return false;
    time_t now = time(NULL);
    apply_slot_t *slot = NULL;
    const uint32_t nslots = (uint32_t)(sizeof(g_apply_slots) / sizeof(g_apply_slots[0]));
    for (uint32_t i = 0u; i < nslots; ++i) {
        apply_slot_t *s = &g_apply_slots[i];
        if (!s->in_use) continue;
        if (now - s->last_ns > (time_t)(RTDBD_SYNC_APPLY_TTL_MS / 1000u)) {
            memset(s, 0, sizeof(*s)); /* TTL 到期回收 */
            continue;
        }
        if (s->epoch == epoch && s->total_pages == total_pages &&
            strcmp(s->node_id, node_id) == 0) { slot = s; break; }
    }
    if (!slot) {
        for (uint32_t i = 0u; i < nslots; ++i) {
            if (!g_apply_slots[i].in_use) { slot = &g_apply_slots[i]; break; }
        }
        if (!slot) return false; /* 重组槽占满 */
        memset(slot, 0, sizeof(*slot));
        slot->in_use = true; slot->epoch = epoch; slot->total_pages = total_pages;
        memcpy(slot->node_id, node_id, sizeof(slot->node_id) - 1u);
    }
    uint32_t word = page_index / 64u;
    uint64_t bit = 1ull << (page_index % 64u);
    if (slot->got_mask[word] & bit) return false; /* 重复页拒绝 */
    if (slot->count + n_points > RTDBD_APPLY_MAX_TOTAL) return false;
    slot->got_mask[word] |= bit;
    slot->last_ns = now;
    memcpy(&out_ids[slot->count], ids, (size_t)n_points * sizeof(uint32_t));
    memcpy(&out_pts[slot->count], pts, (size_t)n_points * sizeof(indurtdb_point_t));
    slot->count += n_points;
    bool all_received = true;
    for (uint32_t i = 0u; i < total_pages; ++i) {
        if (!(slot->got_mask[i / 64u] & (1ull << (i % 64u)))) { all_received = false; break; }
    }
    if (!all_received) return true; /* 尚未收齐——非错误，out_count 保持 0 */
    *out_count = slot->count;
    memset(slot, 0, sizeof(*slot)); /* 收齐后释放 */
    return true;
}
