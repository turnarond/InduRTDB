/**
 * @file runtime.h
 * @brief rtdbd::host 运行时端口（纯 C++17，不依赖 VSOA/SHM/具体实现）。
 *
 * 端口语义：
 *  - Read/Write/List 复用数据面响应类型；请求级错误用 request_code，
 *    逐项错误用 results[].code（业务码域 40001/40401/40901/50001）。
 *  - 存储未就绪时 Read/Write/WriteLocalInit/List 整批返回请求级 40901，
 *    不返回任何 results/points。
 *  - Write 的 source_ts_ns==0 在单批内归一化为同一生效时刻（>0）。
 *  - WriteLocalInit 为本地初始化写：不归一化 0 时间戳、不触发变更通知。
 *  - List 按点名字节序升序，cursor 严格大于续页，next_cursor 为空表示无后续。
 */
#ifndef RTDBD_HOST_RUNTIME_H
#define RTDBD_HOST_RUNTIME_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "rtdbd_host/change_sink.h"
#include "rtdbd_host/point_model.h"

namespace rtdbd {
namespace host {

/* 业务码（与 datahub 数据面端口同域）。 */
inline constexpr int kCodeOk = 0;
inline constexpr int kCodeBadRequest = 40001;
inline constexpr int kCodeUnauthorized = 40101;
inline constexpr int kCodeForbidden = 40301;
inline constexpr int kCodeNotFound = 40401;
inline constexpr int kCodeStorageNotReady = 40901;
inline constexpr int kCodeRateLimited = 42901;
inline constexpr int kCodeInternal = 50001;

/* 数据面契约上限。 */
inline constexpr size_t kMaxBatchPoints = 1024;
inline constexpr size_t kDefaultListLimit = 256;
inline constexpr size_t kMaxListLimit = 1024;

/** 停止模式：保留持久化/共享状态 或 销毁清理。 */
enum class StopMode {
    kPreserve,
    kDestroy,
};

/** 运行时实现能力声明（宿主按能力分派，不依赖具体实现类型）。 */
struct RuntimeCapabilities {
    bool embed_api = false;               /* 提供嵌入式 API（同进程调用） */
    bool lifecycle_api = false;           /* 提供 Prepare/Start/Stop 生命周期管理 */
    bool no_process_signals = false;      /* 运行时不安装进程信号处理器 */
    bool log_callback = false;            /* 支持日志回调注入 */
    bool uds_v3 = false;                  /* UDS v3 管理接口 */
    bool admin_vsoa_18999 = false;        /* admin VSOA 18999 */
    bool sync_peer_18998 = false;         /* 同步对等 18998 */
    bool dispatch_authority = false;      /* 持有写分发权威 */
    bool entry_zero_normalize = false;    /* 入口 0 时间戳归一化 */
    bool change_sink = false;             /* 支持 ChangeSink 通知 */
    bool multi_vsoa_servers = false;      /* 支持多 VSOA 服务端共存 */
    bool owner_preserve_protocol = false; /* 遵循主备 owner preserve 协议 */
};

/** 运行时配置。 */
struct RuntimeConfig {
    std::string instance_name = "default";
    std::string socket_path = "/tmp/rtdbd.sock";
    std::string policy_file;
    std::string config_file;
    std::string stats_file = "/tmp/rtdbd.stats";
    std::string delta_file;
    uint16_t admin_port = 18999;
    uint16_t sync_peer_port = 18998;
    std::string admin_bind = "127.0.0.1";
    std::string peer_bind = "127.0.0.1";
    std::string token_file;
    std::string peer_token_file;
    std::string service_name;
    std::string sync_node_id;
    std::string self_addr;
    std::string peers_file;
    std::string epoch_file;
    std::string pull_evidence_file;
    bool normalize_source_ts_ns = true;
    uint32_t max_points = 262144;
    uint32_t write_uid = 0;
    uint32_t write_partition = 0;
    bool enable_uds = true;
    bool enable_vsoa_admin = false;
    bool enable_vsoa_peer = false;
};

/** 列表返回的点位信息。 */
struct PointInfo {
    std::string name;
    uint32_t id = 0;
    uint32_t partition = 0;
    PointType type = PointType::Int32;
    PointAccess access = PointAccess::ReadOnly;
};

/** 读响应逐项结果。 */
struct ReadItemResult {
    std::string point;
    bool ok = false;
    int code = 0;
    PointValue value;
    uint8_t quality = 0;
    int64_t ts_ns = 0;
};

struct ReadResponse {
    int request_code = kCodeOk;
    std::string message;
    std::vector<ReadItemResult> results;
};

/** 写请求项（source_ts_ns 0=未提供；base_quality 为基础质量码 0..10）。 */
struct WriteItem {
    std::string point;
    PointValue value;
    int64_t source_ts_ns = 0;
    uint8_t base_quality = 0;
};

/** 写响应逐项结果（source_ts_ns 为实际采用的 effective 值）。 */
struct WriteItemResult {
    std::string point;
    bool ok = false;
    int code = 0;
    int64_t source_ts_ns = 0;
    uint8_t quality = 0;
};

struct WriteResponse {
    int request_code = kCodeOk;
    std::string message;
    std::vector<WriteItemResult> results;
};

struct ListRequest {
    std::string prefix;
    size_t limit = kDefaultListLimit;
    std::string cursor; /* 空串=首页；非空=从严格大于 cursor 的点名继续 */
};

struct ListResponse {
    int request_code = kCodeOk;
    std::string message;
    std::vector<PointInfo> points;
    std::string next_cursor; /* 空串=无后续 */
};

/**
 * 运行时抽象端口：宿主组合根通过本接口管理数据面生命周期与读写。
 * 实现需保证成员函数线程安全（宿主/协议前端可能并发访问）。
 */
class Runtime {
public:
    virtual ~Runtime() = default;

    /** 返回本实现能力声明（宿主编排据此选择路径）。 */
    virtual RuntimeCapabilities Capabilities() const = 0;

    /**
     * 准备阶段：加载/校验配置与点表目录，建立内部存储（不对外就绪）。
     * 失败时写 *error 并返回 false，不得留下半初始化状态。
     */
    virtual bool Prepare(const RuntimeConfig &config,
                         const std::vector<PointDef> &catalog,
                         std::string *error) = 0;

    /** 启动阶段：仅 Prepare 成功后允许；成功后方可对外就绪并提供数据面服务。 */
    virtual bool Start(std::string *error) = 0;

    /** 运行与存储是否就绪；false 时数据面整批返回请求级 40901。 */
    virtual bool IsReady() const = 0;

    virtual ReadResponse Read(const std::vector<std::string> &points) = 0;

    /**
     * 批量写（最终值语义）：timeout_ms 为分发/落库等待预算。
     * 逐项回传实际采用的生效 source_ts_ns 与最终质量。
     */
    virtual WriteResponse Write(const std::vector<WriteItem> &writes,
                                int timeout_ms) = 0;

    /** 本地初始化写：不归一化 0 时间戳、不触发变更通知、不参与同步。 */
    virtual WriteResponse WriteLocalInit(const std::vector<WriteItem> &writes) = 0;

    virtual ListResponse List(const ListRequest &request) = 0;

    /** 运行期追加点表目录（纯追加）。 */
    virtual bool AppendCatalog(const std::vector<PointDef> &defs,
                               std::string *error) = 0;

    /** 注册值变化接收端（可为 nullptr 取消）；不持有所有权。 */
    virtual void SetChangeSink(ChangeSink *sink) = 0;

    /**
     * 停止运行时：记录 StopMode 语义并释放/清理资源。
     * 实现需保证重复 Stop 幂等（或返回明确错误语义）；失败写 *error。
     */
    virtual bool Stop(StopMode mode, std::string *error) = 0;
};

}  // namespace host
}  // namespace rtdbd

#endif  // RTDBD_HOST_RUNTIME_H
