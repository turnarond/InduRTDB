/**
 * @file embedded_runtime.h
 * @brief EmbeddedRuntime —— 基于 InduRTDB rtdbd_embed 的 Runtime 实现。
 *
 * 线程契约：
 *  - 宿主可从任意线程调用公共方法；生命周期方法（Prepare/Start/Stop）内部串行化；
 *  - 所有 rtdbd_embed_* 调用只发生在内部 runtime 线程；跨线程任务经任务队列 +
 *    rtdbd_embed_wakeup 唤醒阻塞的 poll(50ms)；
 *  - ChangeSink：Prepare 时始终注册 change_fn，回调在 runtime 线程同步执行；
 *    sink 必须非阻塞，且不得在回调内调用本适配器公共方法（重入调用被立即拒绝，
 *    读/写/列表返回 50001、生命周期返回 false、SetChangeSink no-op）；
 *    SetChangeSink(nullptr) 立即取消后续通知但不等待在途回调；Stop 清除 sink
 *    注册并等待 runtime 线程结束，Stop 返回后不再有任何回调；
 *    重复写同值/质量未变化不通知；失败写不通知；
 *  - 停止幂等；析构安全停止（默认 kPreserve 保段语义）；不安装进程信号处理器。
 */
#ifndef RTDBD_HOST_EMBEDDED_RUNTIME_H
#define RTDBD_HOST_EMBEDDED_RUNTIME_H

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rtdbd_host/runtime.h"

namespace rtdbd {
namespace host {

/** 适配器选项（前端开关、写入主体 uid/分区、0 时间戳归一化）。 */
struct RuntimeOptions {
    bool enable_uds = true;
    bool enable_vsoa_admin = false;
    bool enable_vsoa_peer = false;
    bool normalize_source_ts_ns = true;
    uint32_t write_uid = 0;
    uint32_t write_partition = 0;
};

class EmbeddedRuntime final : public Runtime {
public:
    explicit EmbeddedRuntime(RuntimeOptions options = {});
    ~EmbeddedRuntime() override;

    EmbeddedRuntime(const EmbeddedRuntime &) = delete;
    EmbeddedRuntime &operator=(const EmbeddedRuntime &) = delete;

    // Runtime
    RuntimeCapabilities Capabilities() const override;
    bool Prepare(const RuntimeConfig &config,
                 const std::vector<PointDef> &catalog,
                 std::string *error) override;
    bool Start(std::string *error) override;
    bool IsReady() const override;
    ReadResponse Read(const std::vector<std::string> &points) override;
    WriteResponse Write(const std::vector<WriteItem> &writes,
                        int timeout_ms) override;
    WriteResponse WriteLocalInit(const std::vector<WriteItem> &writes) override;
    ListResponse List(const ListRequest &request) override;
    bool AppendCatalog(const std::vector<PointDef> &defs,
                       std::string *error) override;
    void SetChangeSink(ChangeSink *sink) override;
    bool Stop(StopMode mode, std::string *error) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace host
}  // namespace rtdbd

#endif  // RTDBD_HOST_EMBEDDED_RUNTIME_H
