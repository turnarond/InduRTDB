/**
 * @file change_sink.h
 * @brief 运行时值变化通知端口（rtdbd::host）。
 *
 * 事件附带变化来源（dispatch 写 / 同步应用 / 超时质量）；实现须允许在任意线程
 * 被调用，回调内不得阻塞。sink 生命周期由宿主管理，运行时只持裸指针不持有所有权。
 */
#ifndef RTDBD_HOST_CHANGE_SINK_H
#define RTDBD_HOST_CHANGE_SINK_H

#include <cstdint>
#include <string>

#include "rtdbd_host/point_model.h"

namespace rtdbd {
namespace host {

/** 变化来源：正常写分发 / 主备同步应用 / 超时降质。 */
enum class ChangeOrigin {
    kDispatch,
    kSyncApply,
    kTimeoutQuality,
};

/** 单点值变化事件。 */
struct ChangeEvent {
    std::string point;
    PointValue value;
    uint8_t quality = 0;
    int64_t effective_ts_ns = 0;
    ChangeOrigin origin = ChangeOrigin::kDispatch;
    bool changed = true;
};

/** 运行时值变化接收端（不持有所有权）。 */
class ChangeSink {
public:
    virtual ~ChangeSink() = default;
    virtual void OnPointChanged(const ChangeEvent &event) = 0;
};

}  // namespace host
}  // namespace rtdbd

#endif  // RTDBD_HOST_CHANGE_SINK_H
