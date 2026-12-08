/**
 * @file fleet_probe.c
 * @brief PC 侧 VSOA 状态探针：读取一台 rtdbd-device-agent 的只读 stats。
 *
 * 用法: rtdb_fleet_probe <ip> <port>
 * 口令从环境变量 RTDB_MONITOR_AGENT_PASSWD 读取，避免 ps 泄漏。
 * 输出: 单行 JSON，失败时 ok=false 并带 error 字段。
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

typedef struct {
    bool done;
    uint8_t status;
    uint8_t data[256];
    size_t len;
} rpc_ctx_t;

static void on_rpc(void *arg, vsoa_client_t *c, vsoa_header_t *hdr, vsoa_payload_t *pl)
{
    (void)c;
    rpc_ctx_t *ctx = (rpc_ctx_t *)arg;
    if (!ctx || !hdr) return;
    ctx->status = hdr->status;
    if (pl && pl->data && pl->data_len > 0u) {
        size_t n = pl->data_len < sizeof(ctx->data) ? pl->data_len : sizeof(ctx->data);
        memcpy(ctx->data, pl->data, n);
        ctx->len = n;
    }
    ctx->done = true;
}

static bool call_pod(vsoa_client_t *client, const char *path, rpc_ctx_t *ctx)
{
    vsoa_url_t url;
    memset(&url, 0, sizeof(url));
    char full[128];
    (void)snprintf(full, sizeof(full), "/indurtdb/v1%s", path);
    url.url = full;
    url.url_len = strlen(full);

    memset(ctx, 0, sizeof(*ctx));
    struct timespec timeout = { 3, 0 };
    if (!vsoa_client_call(client, VSOA_CLIENT_RPC_METHOD_GET, &url, NULL,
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

int main(int argc, char **argv)
{
    if (argc < 3) {
        print_error("usage: rtdb_fleet_probe <ip> <port>");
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

    rpc_ctx_t sync, snap, defer, gate, notify;
    if (!call_pod(client, "/stats/sync", &sync) ||
        !call_pod(client, "/stats/snapshot", &snap) ||
        !call_pod(client, "/stats/defer", &defer) ||
        !call_pod(client, "/stats/notify-gate", &gate) ||
        !call_pod(client, "/stats/notify", &notify)) {
        print_error("stats rpc failed");
        vsoa_client_close(client);
        return 4;
    }
    vsoa_client_close(client);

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
           "\"last_write_seq\":%llu,\"dropped_unpaired\":%llu}}\n",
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
    return 0;
}
