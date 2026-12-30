/**
 * @file fake_runtime.h
 * @brief FakeRuntime —— 契约测试用运行时替身（纯内存，无 VSOA/SHM 依赖）。
 *
 * 语义对齐 Runtime 端口契约：
 *  - Prepare 保存配置与点表目录副本并初始化点位默认值；
 *  - Start 必须在 Prepare 成功后调用，并按 PointDef.has_initial 应用初值；
 *  - Read/Write/List 复用同一套逐项错误码（40001/40401）、0 时间戳单批共享归一化、
 *    只读/类型/质量码校验、重复点最终值语义、分页字节序与 cursor 语义；
 *  - 存储未就绪/故障时整批请求级 40901 且无逐项结果；
 *  - dispatch 写入检测到值/质量变化时通过 ChangeSink 发送 origin=kDispatch 事件
 *    （回调在锁外触发，避免与宿主锁顺序死锁）；
 *  - WriteLocalInit 不归一化 0 时间戳、不发送变更通知；
 *  - AppendCatalog 只接受纯追加定义；
 *  - Stop 记录停止模式并清理运行态。
 */
#ifndef RTDBD_HOST_FAKE_RUNTIME_H
#define RTDBD_HOST_FAKE_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "rtdbd_host/runtime.h"

namespace rtdbd {
namespace host {

/** 按无符号字节序比较点名（与数据面 List 排序口径一致）。 */
struct BytewiseNameLess {
    bool operator()(const std::string &a, const std::string &b) const {
        const size_t n = a.size() < b.size() ? a.size() : b.size();
        for (size_t i = 0; i < n; ++i) {
            const unsigned char ca = static_cast<unsigned char>(a[i]);
            const unsigned char cb = static_cast<unsigned char>(b[i]);
            if (ca != cb) {
                return ca < cb;
            }
        }
        return a.size() < b.size();
    }
};

class FakeRuntime final : public Runtime {
public:
    FakeRuntime();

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

    // 测试注入与观测
    /** 注入运行就绪开关（默认 true；false 时 IsReady=false 且数据面 40901）。 */
    void SetReady(bool ready);
    /** 注入存储故障开关（默认 false；true 时数据面整批 40901）。 */
    void SetStorageDown(bool down);
    bool IsPrepared() const;
    bool IsStarted() const;
    /** 成功调用的生命周期序列（"Prepare"/"Start"/"Stop"）。 */
    std::vector<std::string> LifecycleLog() const;
    /** 最近一次 Stop 传入的模式（需 HasStopRecord() 为 true 时有效）。 */
    StopMode LastStopMode() const;
    bool HasStopRecord() const;
    /** 最近一次 Prepare 保存的配置/目录副本。 */
    RuntimeConfig PreparedConfig() const;
    std::vector<PointDef> PreparedCatalog() const;
    size_t PointCount() const;

private:
    struct Entry {
        PointDef def;
        PointValue value;
        uint8_t quality = 0;
        int64_t timestamp_ns = 0;
        int64_t source_ts_ns = 0;
    };

    bool IsReadyLocked() const;
    bool ValidateDefsLocked(const std::vector<PointDef> &defs,
                            uint32_t max_points,
                            bool check_id_contiguous,
                            std::string *error) const;

    mutable std::mutex mu_;
    RuntimeConfig config_;
    std::vector<PointDef> catalog_;
    std::map<std::string, Entry, BytewiseNameLess> points_;
    std::set<uint32_t> new_ids_;
    bool prepared_ = false;
    bool started_ = false;
    bool ready_injected_ = true;
    bool storage_down_ = false;
    ChangeSink *sink_ = nullptr;
    std::vector<std::string> lifecycle_;
    StopMode last_stop_mode_ = StopMode::kPreserve;
    bool has_stop_ = false;
};

}  // namespace host
}  // namespace rtdbd

#endif  // RTDBD_HOST_FAKE_RUNTIME_H
