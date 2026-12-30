/**
 * @file rtdbd_sync_logic.h
 * @brief S2 同步通道 cluster 层纯逻辑（无 SDK/无 fd，unit 可直测）。
 *
 * 只做：delta 扫描游标水位、snapshot 分页计数、WAIT ack 阈值判定。
 * 真实 wal / backlog / 全量源裁决留 S3；本层不宣称增量正确性。
 */
#ifndef RTDBD_SYNC_LOGIC_H_
#define RTDBD_SYNC_LOGIC_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include <indurtdb/indurtdb.h>
#include "vsoa/vsoa_sync_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* delta 扫描：从 from_offset（=上一轮 applied_offset）起按 id 升序扫已注册点，
 * 每点生成一条 rtdbd_sync_delta_rec_t。返回写入条数；applied 为下轮起点、
 * has_more=是否还有未扫点。可证伪语义：连续两轮记录的 point_id 不重不漏。
 * owner_node/boot_id 由调用方注入（本机身份）。 */
uint32_t rtdbd_sync_delta_scan(indurtdb_t *h, uint32_t max_points,
                               uint64_t from_offset, uint32_t max_records, uint64_t epoch,
                               const char *node_id, uint64_t boot_id,
                               rtdbd_sync_delta_rec_t *recs, uint32_t cap,
                               uint64_t *applied, bool *has_more);

/* snapshot 页数：向上取整；n_points=0 → 0 页。 */
uint32_t rtdbd_sync_page_count(uint32_t n_points, uint32_t page_capacity);

/* S2c pull 触发判据（纯逻辑，unit 可证伪）：仅当"已知更高 epoch + 胜者比已应用新 +
 * 胜者非本机"三条件同时成立才拉全量。门1(known_max>current)是防御门——观察点与
 * 候选投影同源时被门2 蕴含；门2(winner>current)是主判据。不得化简为
 * winner<=known_max（observe 同源后近乎恒真，会重新堵死拉取）。 */
bool rtdbd_pull_page0_due(bool in_flight, uint64_t in_flight_epoch, uint64_t winner_epoch);
/* issue #36：全量拉取会话 epoch 钉住。page_index==0（或尚无钉住值）时钉住
 * current；后续页沿用钉住值——源端拉取期间任意写推进 current 不再改变本组
 * 页的 epoch，避免接收端 (epoch,total_pages,node_id) 不匹配而把整次拉取
 * 重置回 page 0。pin 为空返回 current（无会话状态的安全退化）。 */
uint64_t rtdbd_pull_epoch_pin(uint64_t *pin, uint32_t page_index, uint64_t current);
/* issue #38：拉取停滞看门狗。在飞且超过 timeout 无任何页进度（或进度标记为 0）
 * → 需要丢弃本次拉取状态并从 page 0 重试（页响应/请求丢失不再永久卡死）。 */
bool rtdbd_pull_stalled(uint64_t now_ns, uint64_t last_progress_ns, bool in_flight,
                        uint64_t timeout_ns);
/* issue #38：越界页空响应（page>=total，窗口预取越界）可忽略；界内空页仍按异常。 */
bool rtdbd_pull_empty_page_ignorable(uint32_t page_index, uint32_t total_pages);
bool rtdbd_pull_decide(uint64_t known_max, uint64_t current,
                       uint64_t winner_epoch, bool winner_is_self);

/* F3b 恢复窗口：通用 hello 已通但 peer_state 尚未 valid 时，必须先补发
 * /sync/hello 建立候选，再进入 pull_decide；否则早退会导致永久不拉。 */
bool rtdbd_sync_hello_needed(bool hello_ok, bool peer_state_valid);

/* connector 失败 peer 重试判据：从未尝试(last=0)或距上次 >= interval 时重试。 */
bool rtdbd_connector_retry_due(uint64_t now_ns, uint64_t last_attempt_ns,
                               uint64_t interval_ns);

/* WAIT ack 阈值：peer_epochs 中 >= min_epoch 的个数即 acks；ok=(acks>=required)。
 * 超时不回滚由 adapter pump 处理（本函数不阻塞、不做超时）。 */
void rtdbd_sync_wait_eval(const uint64_t *peer_epochs, uint32_t n_peers,
                          uint64_t min_epoch, uint32_t required_acks,
                          uint32_t *acks, bool *ok);

#ifdef __cplusplus
}
#endif
#endif /* RTDBD_SYNC_LOGIC_H_ */
