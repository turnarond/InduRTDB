/**
 * @file vsoa_connector.h
 * @brief S2b：rtdbd 内部 VSOA peer connector + 跨机 bind/入站 apply 纯逻辑判据。
 *
 * 纯逻辑函数（bind 地址校验/peers-file 解析/入站页校验）无 SDK 依赖，unit 可直测；
 * connector 生命周期/fd 分流仅在 INDURTDB_ENABLE_VSOA 构建暴露（产品 rtdbd）。
 */
#ifndef RTDBD_VSOA_CONNECTOR_H_
#define RTDBD_VSOA_CONNECTOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "indurtdb/indurtdb.h"
#include "cluster/rtdbd_select_source.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 出站 URL（带版本段，宏单一来源；供连接器出站与单测共用，OFF 构建可见）。 */
const char *rtdbd_connector_sync_hello_url(void);
const char *rtdbd_connector_pull_full_url(void);

/** bind 地址必须是具体 IPv4（拒绝 0.0.0.0 / 非 IP）；loopback 允许（host mock server 侧）。 */
bool rtdbd_connector_bind_addr_valid(const char *addr);

typedef struct {
    char addr[64];
    char node_id[32];
} rtdbd_connector_peer_t;

/** 解析 "<addr> <node_id>" 行（peers-file 格式），排除 self_addr；返回写入条数。 */
uint32_t rtdbd_connector_parse_peers(const char *text, size_t len,
                                     rtdbd_connector_peer_t *out, uint32_t cap,
                                     const char *self_addr);

/* P10/P11：选源候选的统一中间表示（被动入站 cli[].sync_state 与主动出站
 * /sync/hello 回包都投影到此类型，再合并进 rtdbd_source_candidate_t）。 */
typedef struct rtdbd_peer_digest {
    uint64_t epoch;
    uint64_t struct_hash;
    uint64_t value_digest;
    uint32_t n_points;
    char     node_id[32];
    bool     valid;
} rtdbd_peer_digest_t;

/* v3.12.1 issue #30 缺陷3：断连判定与清理纯逻辑（无 SDK 依赖，OFF 构建可直测）。
 * libvsoa 1.9.1 在 input_fds 检测断连时先置 connected=false 再返回 false；
 * 只有两个信号同时为假才判为断连，避免瞬时读错误引发重建抖动。 */
bool rtdbd_connector_disconnect_should_rebuild(bool input_ok, bool sdk_connected);
void rtdbd_connector_disconnect_reset(uint8_t *hello_ok,
                                      rtdbd_peer_digest_t *peer_state,
                                      uint64_t *last_sync_hello_ns);

/** 入站 apply 单页判据：header 长度、total_pages ≤ 8、page_index < total_pages、
 *  n_points ≤ 63；不满足返回 false。 */
bool rtdbd_connector_apply_page_valid(const void *hdr, size_t hdr_len);

#ifdef INDURTDB_ENABLE_VSOA
#include <sys/select.h>
#include <vsoa_client.h>
/* 产品侧 connector：每个 peer 一个 client，connect + hello；fd/input 并入主循环。
 * 不透明类型，创建/销毁走下面 API。 */
typedef struct rtdbd_connector rtdbd_connector_t;

rtdbd_connector_t *rtdbd_connector_create(const rtdbd_connector_peer_t *peers, uint32_t n,
                                           const char *token, const char *service_id);
void rtdbd_connector_destroy(rtdbd_connector_t *c);
/** issue #42：运行时 stop/start 复位拉取在途/IPC 全局态。 */
void rtdbd_connector_reset_state(void);
/** 第 idx 个 peer 的通用 hello 是否已成功（0x80）。 */
bool rtdbd_connector_hello_ok(rtdbd_connector_t *c, uint32_t idx);
/** 发 /sync/hello 出站并解析回包到 peer_state（通用 hello 成功后调用）。 */
bool rtdbd_connector_send_sync_hello(rtdbd_connector_t *c, uint32_t idx);
const rtdbd_peer_digest_t *rtdbd_connector_peer_state(rtdbd_connector_t *c, uint32_t idx);
uint32_t rtdbd_connector_n(rtdbd_connector_t *c);
/** 周期重试未连接 peer（由主循环调用；SDK 限制回调内不可重连）。 */
void rtdbd_connector_retry_once(rtdbd_connector_t *c, uint64_t interval_ns);
/** 周期刷新已连接 peer 的 /sync/hello（epoch/digest 变化后让对端 known_max 追上）。 */
void rtdbd_connector_refresh_once(rtdbd_connector_t *c, uint64_t interval_ns);
/** 当前已连接 peer 数（诊断）。 */
uint32_t rtdbd_connector_connected_n(const rtdbd_connector_t *c);
/** P10/P11：设置拉全量收齐后的 apply 回调（由 rtdbd.c 注入 S5e apply，避免 connector 依赖 handle）。 */
typedef void (*rtdbd_connector_pull_apply_fn)(void *ctx, const uint32_t *ids,
                                              const indurtdb_point_t *pts, uint32_t count,
                                              uint64_t epoch);
void rtdbd_connector_set_pull_apply(rtdbd_connector_pull_apply_fn fn, void *ctx);
/** 发 /sync/snapshot/full 分页拉取（page_index 由调用方逐页递增）。 */
bool rtdbd_connector_pull_full(rtdbd_connector_t *c, uint32_t peer_idx, uint32_t page_index,
                               uint64_t epoch_hint);
bool rtdbd_connector_pull_page_pending(const rtdbd_connector_t *c);
bool rtdbd_connector_pull_window_open(const rtdbd_connector_t *c, uint32_t max_pages);
bool rtdbd_connector_pull_in_flight(const rtdbd_connector_t *c);
uint64_t rtdbd_connector_pull_epoch(const rtdbd_connector_t *c);
uint32_t rtdbd_connector_pull_next_page(const rtdbd_connector_t *c);
/* issue #38：拉取停滞看门狗。页进度（发送/响应）超过 timeout 无更新 → 丢弃本次
 * 拉取状态，下一轮从 page 0 重试；返回 true 表示已重置。默认 5s。 */
#define RTDBD_PULL_STALL_TIMEOUT_NS (5ull * 1000000000ull)
bool rtdbd_connector_pull_watchdog(rtdbd_connector_t *c, uint64_t timeout_ns);
int  rtdbd_connector_fds(rtdbd_connector_t *c, fd_set *rfds); /* 返回并入 fd 数 */
void rtdbd_connector_input(rtdbd_connector_t *c, const fd_set *rfds);

#endif

/** 合并被动+主动两源为选源候选（去重 node_id、排除 self_node_id）；返回写入数。 */
uint32_t rtdbd_sync_candidates_merge(const rtdbd_peer_digest_t *passive, uint32_t n_passive,
                                     const rtdbd_peer_digest_t *active, uint32_t n_active,
                                     rtdbd_source_candidate_t *out, uint32_t cap,
                                     const char *self_node_id);

/** 拉全量文件证据 JSON（source_node_id/epoch/applied_n + before/after digest 占位）。 */
bool rtdbd_pull_evidence_json(const char *source_node_id, uint64_t epoch,
                              uint32_t applied_n, char *out, size_t cap);

/** 入站多页重组：单线程（adapter 回调线程）调用，无需锁。
 * 返回 true 表示本页正常吸收：out_count>0 为收齐完整点集、out_count==0 为尚未收齐
 * （调用方回 OK 等后续页）；重复/超期/超界/无槽位返回 false（错误，调用方回 BAD_REQUEST）。 */
bool rtdbd_connector_apply_absorb(uint64_t epoch, const char *node_id,
                                  uint32_t total_pages, uint32_t page_index,
                                  const uint32_t *ids, const indurtdb_point_t *pts,
                                  uint32_t n_points,
                                  uint32_t *out_ids, indurtdb_point_t *out_pts,
                                  uint32_t *out_count);

#ifdef __cplusplus
}
#endif
#endif /* RTDBD_VSOA_CONNECTOR_H_ */
