/**
 * @file rtdbd_sink.h
 * @brief 运行期变更通知 sink（issue #42/#44）：写权威提交出口的可注入回调。
 *
 * 单线程事件循环内使用；回调在 runtime 线程同步执行，禁止在回调内重入
 * rtdbd_embed_* API。默认未注册时所有 emit 为 no-op（热路径零额外读点）。
 */
#ifndef RTDBD_SINK_H_
#define RTDBD_SINK_H_

#include <stdbool.h>
#include <stdint.h>

#include <indurtdb/indurtdb.h>
#include <rtdbd/rtdbd_embed.h>

#ifdef __cplusplus
extern "C" {
#endif

void rtdbd_sink_set(rtdbd_embed_change_fn fn, void* ctx);
void rtdbd_sink_clear(void);
bool rtdbd_sink_active(void);
void rtdbd_sink_emit(const rtdbd_embed_change_t* ev);

/* issue #44：读回点位并组装完整事件（string/来源），统一 dispatch 与
 * snapshot apply 两处 emit 语义。sink 未激活时直接返回（零读点）。 */
void rtdbd_sink_emit_point(indurtdb_t* h, uint32_t point_id, uint8_t source);

#ifdef __cplusplus
}
#endif

#endif /* RTDBD_SINK_H_ */
