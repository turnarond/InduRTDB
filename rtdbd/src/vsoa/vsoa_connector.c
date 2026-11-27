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

#include "vsoa/vsoa_sync_protocol.h"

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

#ifdef INDURTDB_ENABLE_VSOA
/* 产品侧 connector（仅 VSOA 构建）：每 peer 一个 client，同步 connect；
 * fd/input 由主循环统一 poll 驱动；重连不在此 TU 做（SDK 限制回调内不可重连，
 * 由主循环检测断连后调 rtdbd_connector_reconnect —— 本切片只暴露基础能力）。 */
#define RTDBD_CONNECTOR_MAX_PEERS 8u
#define RTDBD_CONNECTOR_DEF_PORT  18999u

struct rtdbd_connector {
    vsoa_client_t *clients[RTDBD_CONNECTOR_MAX_PEERS];
    uint32_t n;
};

rtdbd_connector_t *rtdbd_connector_create(const rtdbd_connector_peer_t *peers, uint32_t n,
                                           const char *token, const char *service_id)
{
    (void)token; (void)service_id; /* hello RPC 由后续切片接线；本切片建立连接与 fd 合并 */
    if (!peers || n == 0u || n > RTDBD_CONNECTOR_MAX_PEERS) return NULL;
    rtdbd_connector_t *c = (rtdbd_connector_t *)calloc(1u, sizeof(*c));
    if (!c) return NULL;
    for (uint32_t i = 0u; i < n; ++i) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(RTDBD_CONNECTOR_DEF_PORT);
        if (inet_pton(AF_INET, peers[i].addr, &addr.sin_addr) != 1u) { rtdbd_connector_destroy(c); return NULL; }
        c->clients[i] = vsoa_client_create(NULL, NULL);
        if (!c->clients[i]) { rtdbd_connector_destroy(c); return NULL; }
        if (!vsoa_client_connect(c->clients[i], (const struct sockaddr *)&addr, sizeof(addr),
                                 NULL, NULL, NULL, 0u)) { rtdbd_connector_destroy(c); return NULL; }
        ++c->n;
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
        if (c->clients[i]) (void)vsoa_client_input_fds(c->clients[i], rfds);
    }
}
#endif /* INDURTDB_ENABLE_VSOA */
