/**
 * @file embedded_runtime.cpp
 * @brief EmbeddedRuntime 实现（基于 InduRTDB rtdbd_embed ABI v3）。
 *
 * 线程模型：
 *  - 内部 WorkerMain 线程在 Prepare 时启动（若尚未启动），所有 rtdbd_embed_*
 *    调用都在该线程执行（上游契约要求单线程串行）；
 *  - 公共方法把任务压入受互斥锁保护的队列并同步等待结果；running 期间若在
 *    poll 中，入队方调用 rtdbd_embed_wakeup 提前唤醒，poll 超时 50ms 兜底；
 *  - Stop 在 runtime 线程执行 stop(keep_shm) + destroy，随后 join worker；
 *  - 回调（log_fn / change_fn）在 runtime 线程同步执行且不重入任何 API：log_fn
 *    为空操作；change_fn 映射为 ChangeEvent 后在锁外调用宿主 sink，重入公共方法由
 *    thread_local 重入标志直接拒绝返回；
 *  - 启动初值仅对新建点执行本地初始化写（不归一化 0 时间戳、不触发变更通知），
 *    保段重启时已有旧点值不被覆盖。
 */
#include "rtdbd_host/embedded_runtime.h"

#include <rtdbd/protocol.h>
#include <rtdbd/rtdbd_embed.h>

#include <indurtdb/indurtdb.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace rtdbd {
namespace host {
namespace {

/* 固定连接容量（与上游 max_clients 默认契约一致）。 */
constexpr size_t kFixedMaxSubscribers = 128;

/* 点名字节序比较器（与 FakeRuntime / List 排序口径一致）。 */
struct BytewiseLess {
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

/* 嵌入日志回调：默认丢弃（不进 stdout/stderr）；上游仍保留 logbuf 环形缓冲。 */
void IgnoreLog(void * /*ctx*/, int /*level*/, const char * /*msg*/) {}

/* 变更回调重入标志（thread_local）：change_fn 在 runtime 线程同步执行，若宿主 sink
 * 在 OnPointChanged 内再次调用本适配器公共 API，同步入队等待自身任务队列会自锁；
 * 公共方法见到该标志立即返回（读/写/列表 50001、生命周期 false、SetChangeSink no-op）。 */
thread_local bool g_in_change_callback = false;
constexpr const char *kReentrantError =
    "reentrant adapter call from change callback is forbidden";

/* RAII 重入作用域：进入 sink 回调前置位，离开（含异常）恢复原值。 */
struct ChangeCallbackScope {
    bool prev;
    ChangeCallbackScope() : prev(g_in_change_callback) {
        g_in_change_callback = true;
    }
    ~ChangeCallbackScope() { g_in_change_callback = prev; }
    ChangeCallbackScope(const ChangeCallbackScope &) = delete;
    ChangeCallbackScope &operator=(const ChangeCallbackScope &) = delete;
};

void SetError(std::string *error, const std::string &text) {
    if (error) {
        *error = text;
    }
}

int64_t RealtimeNs() {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL +
           static_cast<int64_t>(ts.tv_nsec);
}

/* 目录类型默认零值（与新段初值语义一致，用作变化抑制基线）。 */
PointValue DefaultCatalogValue(PointType type) {
    switch (type) {
        case PointType::Bool: return PointValue::MakeBool(false);
        case PointType::Int32: return PointValue::MakeInt32(0);
        case PointType::UInt32: return PointValue::MakeUInt32(0);
        case PointType::Int64: return PointValue::MakeInt64(0);
        case PointType::Float: return PointValue::MakeFloat(0.0f);
        case PointType::Double: return PointValue::MakeDouble(0.0);
        case PointType::String: return PointValue::MakeString("");
    }
    return PointValue::MakeInt32(0);
}

/* 元数据语义校验（镜像 indurtdb_validate_point_meta）：在注册/追加任何点之前
 * fail-fast，保证非法元数据不会产生「目录已变异后 set_meta 才失败」的副作用。 */
bool ValidatePointMetaHost(const PointMeta &meta, std::string *error) {
    const uint32_t allowed_flags =
        INDURTDB_META_FLAG_EUR | INDURTDB_META_FLAG_DEADBAND |
        INDURTDB_META_FLAG_DEADBAND_PCT | INDURTDB_META_FLAG_TIMEOUT;
    if ((meta.flags & ~allowed_flags) != 0u) {
        SetError(error, "invalid meta flags");
        return false;
    }
    if ((meta.flags & INDURTDB_META_FLAG_EUR) != 0u) {
        if (!std::isfinite(meta.eur_min) || !std::isfinite(meta.eur_max) ||
            !(meta.eur_min < meta.eur_max)) {
            SetError(error, "invalid EUR range (require finite eur_min < eur_max)");
            return false;
        }
    }
    if (!(meta.deadband >= 0.0f)) {
        SetError(error, "deadband must be non-negative");
        return false;
    }
    if ((meta.flags & INDURTDB_META_FLAG_DEADBAND_PCT) != 0u &&
        !(meta.deadband <= 100.0f)) {
        SetError(error, "percent deadband must be in [0, 100]");
        return false;
    }
    const bool timeout_on = (meta.flags & INDURTDB_META_FLAG_TIMEOUT) != 0u;
    if (timeout_on && meta.timeout_ms == 0u) {
        SetError(error, "timeout_ms must be > 0 when TIMEOUT flag is set");
        return false;
    }
    if (!timeout_on && meta.timeout_ms != 0u) {
        SetError(error, "timeout_ms must be 0 when TIMEOUT flag is not set");
        return false;
    }
    return true;
}

/* PointMeta → 32B 线上/共享内存元数据负载（timeout_ms 小端写入 reserved[0..3]）。 */
void FillMetaPayload(const PointMeta &meta, rtdbd_meta_payload_t *mp) {
    std::memset(mp, 0, sizeof(*mp));
    mp->eur_min = meta.eur_min;
    mp->eur_max = meta.eur_max;
    mp->deadband = meta.deadband;
    mp->flags = meta.flags;
    mp->reserved[0] = static_cast<uint8_t>(meta.timeout_ms & 0xFFu);
    mp->reserved[1] = static_cast<uint8_t>((meta.timeout_ms >> 8) & 0xFFu);
    mp->reserved[2] = static_cast<uint8_t>((meta.timeout_ms >> 16) & 0xFFu);
    mp->reserved[3] = static_cast<uint8_t>((meta.timeout_ms >> 24) & 0xFFu);
}

/* 宿主点定义校验（在注册/追加前 fail-fast）。 */
bool ValidatePointDefHost(const PointDef &d, std::string *error) {
    if (!IsValidPointName(d.name)) {
        SetError(error, "invalid point name: " + d.name);
        return false;
    }
    if (static_cast<uint8_t>(d.type) > INDURTDB_TYPE_FLOAT) {
        SetError(error, "invalid point type");
        return false;
    }
    if (d.access != PointAccess::ReadOnly &&
        d.access != PointAccess::ReadWrite) {
        SetError(error, "invalid point access");
        return false;
    }
    if (d.has_initial && d.access != PointAccess::ReadWrite) {
        SetError(error, "initial value requires ReadWrite access");
        return false;
    }
    if (d.has_meta && !ValidatePointMetaHost(d.meta, error)) {
        return false;
    }
    if (d.has_initial) {
        if (d.initial_value.type != d.type ||
            !ValidatePointValue(d.initial_value, nullptr)) {
            SetError(error, "invalid initial value");
            return false;
        }
        if (d.initial_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
            SetError(error, "invalid initial quality");
            return false;
        }
    }
    return true;
}

/* 宿主点定义 → rtdbd_embed_point_def_t（调用前已校验）。 */
bool ToRtdbdPointDef(const PointDef &p, rtdbd_embed_point_def_t *out,
                     std::string *error) {
    if (!IsValidPointName(p.name)) {
        SetError(error, "point name empty/invalid/>63 bytes");
        return false;
    }
    std::memset(out, 0, sizeof(*out));
    std::memcpy(out->name, p.name.data(), p.name.size());
    out->name[p.name.size()] = '\0';
    out->point_id = p.id;
    out->partition = p.partition;
    if (static_cast<uint8_t>(p.type) > INDURTDB_TYPE_FLOAT) {
        SetError(error, "unsupported point type");
        return false;
    }
    out->type = static_cast<uint8_t>(p.type);
    if (p.access != PointAccess::ReadOnly &&
        p.access != PointAccess::ReadWrite) {
        SetError(error, "unsupported point access");
        return false;
    }
    out->access = static_cast<uint8_t>(p.access);
    return true;
}

/* 从 rtdbd 5 列 tokens 表（`<token> <uid> <partition> <service_id> <role>`，
 * # 注释、空行忽略）提取 `role=sync_peer` 行的第 1 列 token（出向 connector
 * hello 凭据），同时严格校验整表格式。失败返回 false 且错误信息只含路径/
 * 行号/字段，不包含 token 或原始行内容（fail-closed）。 */
bool LoadSyncPeerToken(const std::string &path, std::string *token,
                       std::string *error) {
    if (path.empty()) {
        SetError(error,
                 "runtime.peer_token_file is empty (required when VSOA peer is "
                 "enabled)");
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        SetError(error,
                 "runtime.peer_token_file: file missing or unreadable: " + path);
        return false;
    }
    auto all_digits = [](const std::string &s) {
        return !s.empty() &&
               s.find_first_not_of("0123456789") == std::string::npos;
    };
    std::string line;
    size_t lineno = 0;
    bool found = false;
    while (std::getline(in, line)) {
        ++lineno;
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const size_t first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') {
            continue;
        }
        std::istringstream ss(line);
        std::string tok, uid_s, part_s, sid, role, extra;
        if (!(ss >> tok >> uid_s >> part_s >> sid >> role) || (ss >> extra)) {
            SetError(error,
                     "runtime.peer_token_file: malformed line " +
                         std::to_string(lineno) +
                         " (expect 5 columns: token uid partition "
                         "service_id role): " +
                         path);
            return false;
        }
        if (!all_digits(uid_s) || !all_digits(part_s) ||
            (role != "plc" && role != "sync_admin" && role != "sync_peer")) {
            SetError(error,
                     "runtime.peer_token_file: invalid token table line " +
                         std::to_string(lineno) +
                         " (bad uid/partition/role): " + path);
            return false;
        }
        if (role == "sync_peer") {
            *token = tok;
            found = true;
        }
    }
    if (in.bad()) {
        SetError(error, "runtime.peer_token_file: read failed: " + path);
        return false;
    }
    if (!found || token->empty()) {
        SetError(error,
                 "runtime.peer_token_file: no role=sync_peer entry: " + path);
        return false;
    }
    return true;
}

/* 合并 RuntimeConfig 与 RuntimeOptions 后的有效开关/写主体。 */
struct EffectiveOptions {
    bool enable_uds = true;
    bool enable_vsoa_admin = false;
    bool enable_vsoa_peer = false;
    bool normalize_source_ts_ns = true;
    uint32_t write_uid = 0;
    uint32_t write_partition = 0;
};

EffectiveOptions ResolveOptions(const RuntimeConfig &rc,
                                const RuntimeOptions &opt) {
    EffectiveOptions e;
    e.enable_uds = opt.enable_uds ? rc.enable_uds : false;
    e.enable_vsoa_admin = opt.enable_vsoa_admin || rc.enable_vsoa_admin;
    e.enable_vsoa_peer = opt.enable_vsoa_peer || rc.enable_vsoa_peer;
    e.normalize_source_ts_ns =
        opt.normalize_source_ts_ns ? rc.normalize_source_ts_ns : false;
    e.write_uid = opt.write_uid != 0u ? opt.write_uid : rc.write_uid;
    e.write_partition =
        opt.write_partition != 0u ? opt.write_partition : rc.write_partition;
    return e;
}

/* 持有 cfg 引用的字符串存储：rtdbd_embed_prepare 调用期间指针必须有效
 * （上游在 prepare 时深拷贝，返回后可释放）。 */
struct CfgHolder {
    rtdbd_embed_cfg_t cfg;
    std::string instance;
    std::string socket_path;
    std::string policy_path;
    std::string config_path;
    std::string stats_file;
    std::string delta_file;
    std::string sync_node_id;
    std::string self_addr;
    std::string peers_file;
    std::string pull_evidence_file;
    std::string epoch_file;
    std::string vsoa_token_file;
    std::string vsoa_peer_token_file;
    std::string vsoa_bind;
    std::string peer_service;
    std::string peer_token;

    CfgHolder(const RuntimeConfig &rc, const EffectiveOptions &opt,
              const std::string &peer_token_in) {
        rtdbd_embed_cfg_init(&cfg);
        instance = rc.instance_name.empty() ? "default" : rc.instance_name;
        socket_path = rc.socket_path;
        policy_path = rc.policy_file;
        config_path = rc.config_file;
        stats_file = rc.stats_file;
        delta_file = rc.delta_file;
        sync_node_id = rc.sync_node_id;
        self_addr = rc.self_addr;
        peers_file = rc.peers_file;
        pull_evidence_file = rc.pull_evidence_file;
        epoch_file = rc.epoch_file;
        vsoa_token_file = rc.token_file;
        vsoa_peer_token_file = rc.peer_token_file;
        vsoa_bind = rc.peer_bind;
        peer_service = rc.service_name;
        peer_token = peer_token_in;

        cfg.instance = instance.c_str();
        cfg.socket_path = socket_path.empty() ? nullptr : socket_path.c_str();
        cfg.policy_path = policy_path.empty() ? nullptr : policy_path.c_str();
        cfg.config_path = config_path.empty() ? nullptr : config_path.c_str();
        cfg.stats_file = stats_file.empty() ? nullptr : stats_file.c_str();
        cfg.delta_file = delta_file.empty() ? nullptr : delta_file.c_str();
        cfg.sync_node_id =
            sync_node_id.empty() ? nullptr : sync_node_id.c_str();
        cfg.sync_self_addr = self_addr.empty() ? nullptr : self_addr.c_str();
        cfg.peers_file = peers_file.empty() ? nullptr : peers_file.c_str();
        cfg.pull_evidence_file =
            pull_evidence_file.empty() ? nullptr : pull_evidence_file.c_str();
        cfg.epoch_file = epoch_file.empty() ? nullptr : epoch_file.c_str();

        cfg.max_points = rc.max_points ? rc.max_points : 262144u;
        cfg.max_clients = static_cast<uint32_t>(kFixedMaxSubscribers);
        cfg.timeout_ms = 0;

        /* 前端开关与 VSOA 字段：VSOA 关闭时不向 cfg 暴露端口/token/bind。 */
        cfg.enable_uds = opt.enable_uds;
        cfg.enable_vsoa_admin = opt.enable_vsoa_admin;
        cfg.enable_vsoa_peer = opt.enable_vsoa_peer;
        cfg.normalize_source_ts_ns = opt.normalize_source_ts_ns;
        if (opt.enable_vsoa_admin) {
            cfg.vsoa_port = rc.admin_port;
            cfg.vsoa_token_file =
                vsoa_token_file.empty() ? nullptr : vsoa_token_file.c_str();
        }
        if (opt.enable_vsoa_peer) {
            cfg.vsoa_peer_port = rc.sync_peer_port;
            cfg.vsoa_peer_token_file = vsoa_peer_token_file.empty()
                                           ? nullptr
                                           : vsoa_peer_token_file.c_str();
            cfg.vsoa_bind = vsoa_bind.empty() ? nullptr : vsoa_bind.c_str();
            cfg.peer_service =
                peer_service.empty() ? nullptr : peer_service.c_str();
            cfg.peer_token =
                peer_token.empty() ? nullptr : peer_token.c_str();
        }

        cfg.log_fn = &IgnoreLog;
        cfg.log_ctx = nullptr;
        /* change_fn 由 DoPrepare 注入（&Impl::ChangeAdapter + this），始终注册。 */
        cfg.change_fn = nullptr;
        cfg.change_ctx = nullptr;
    }
};

const char *DiffKindText(uint8_t kind) {
    switch (kind) {
        case RTDBD_EMBED_CATALOG_DIFF_MISSING:
            return "missing";
        case RTDBD_EMBED_CATALOG_DIFF_EXTRA:
            return "extra";
        case RTDBD_EMBED_CATALOG_DIFF_MISMATCH:
            return "mismatch";
        default:
            return "unknown";
    }
}

/* 宿主点类型 → rtdbd 协议类型（数值已静态锁定，仍校验范围）。 */
bool RtdbdTypeOf(PointType type, uint8_t *out) {
    const uint8_t t = static_cast<uint8_t>(type);
    if (t > INDURTDB_TYPE_FLOAT) {
        return false;
    }
    *out = t;
    return true;
}

/* 批量读逐项状态（rtdbd_embed_result_t）→ 契约业务码。
 * 瞬态内部错误一律 50001；NOT_READY 由调用方提升为请求级 40901。 */
int MapReadStatus(uint16_t status) {
    switch (status) {
        case RTDBD_EMBED_RESULT_NOT_FOUND:
        case RTDBD_EMBED_RESULT_UNREGISTERED:
            return kCodeNotFound;
        case RTDBD_EMBED_RESULT_INVALID_ARG:
        case RTDBD_EMBED_RESULT_TYPE_MISMATCH:
        case RTDBD_EMBED_RESULT_DENIED:
        case RTDBD_EMBED_RESULT_READ_ONLY:
            return kCodeBadRequest;
        default:
            return kCodeInternal;
    }
}

/* 批量写逐项状态 → 契约业务码。 */
int MapWriteStatus(uint16_t status) {
    switch (status) {
        case RTDBD_EMBED_RESULT_NOT_FOUND:
        case RTDBD_EMBED_RESULT_UNREGISTERED:
            return kCodeNotFound;
        case RTDBD_EMBED_RESULT_INVALID_ARG:
        case RTDBD_EMBED_RESULT_DENIED:
        case RTDBD_EMBED_RESULT_READ_ONLY:
        case RTDBD_EMBED_RESULT_TYPE_MISMATCH:
        case RTDBD_EMBED_RESULT_STRING_TOO_LONG:
        case RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL:
        case RTDBD_EMBED_RESULT_UNSUPPORTED:
        case RTDBD_EMBED_RESULT_DUPLICATE:
            return kCodeBadRequest;
        default:
            return kCodeInternal;
    }
}

/* PointValue → rtdbd_embed_write_req_ex_t（7 类型编码，调用前已校验类型/值）。
 * base_quality 为 WriteItem 的基础质量码（0..10，量程位由上游按元数据合成）。 */
void EncodeWriteReqEx(const WriteItem &item, uint32_t point_id,
                      uint8_t rtdbd_type, uint64_t source_ts_ns,
                      const EffectiveOptions &opt,
                      rtdbd_embed_write_req_ex_t *req) {
    std::memset(req, 0, sizeof(*req));
    req->base.point_id = point_id;
    req->base.type = rtdbd_type;
    req->base.source_ts_ns = source_ts_ns;
    req->base.uid = opt.write_uid;
    req->base.partition = opt.write_partition;
    req->base_quality = item.base_quality;
    const PointValue &v = item.value;
    switch (v.type) {
        case PointType::Bool:
            req->base.value_bits = v.bool_value ? 1ULL : 0ULL;
            break;
        case PointType::Int32: {
            uint32_t bits = 0;
            std::memcpy(&bits, &v.i32_value, sizeof(bits));
            req->base.value_bits = bits;
            break;
        }
        case PointType::UInt32:
            req->base.value_bits = v.u32_value;
            break;
        case PointType::Int64:
            req->base.value_bits = static_cast<uint64_t>(v.i64_value);
            break;
        case PointType::Float: {
            uint32_t bits = 0;
            std::memcpy(&bits, &v.f32_value, sizeof(bits));
            req->base.value_bits = bits;
            break;
        }
        case PointType::Double: {
            uint64_t bits = 0;
            std::memcpy(&bits, &v.f64_value, sizeof(bits));
            req->base.value_bits = bits;
            break;
        }
        case PointType::String: {
            const size_t n = std::min(v.str_value.size(), kMaxStringBytes);
            if (n > 0) {
                std::memcpy(req->base.value_str, v.str_value.data(), n);
            }
            req->base.value_str[n] = '\0';
            break;
        }
    }
}

/* rtdbd_get_resp_t → PointValue（按目录类型解码；7 类型含 string）。 */
bool ConvertReadValue(PointType type, uint8_t expected_rtdbd_type,
                      const rtdbd_get_resp_t &raw, PointValue *out) {
    if (raw.type != expected_rtdbd_type) {
        return false;
    }
    switch (type) {
        case PointType::Bool:
            *out = PointValue::MakeBool((raw.value_bits & 1ULL) != 0ULL);
            return true;
        case PointType::Int32: {
            int32_t v = 0;
            const uint32_t bits =
                static_cast<uint32_t>(raw.value_bits & 0xFFFFFFFFULL);
            std::memcpy(&v, &bits, sizeof(v));
            *out = PointValue::MakeInt32(v);
            return true;
        }
        case PointType::UInt32:
            *out = PointValue::MakeUInt32(
                static_cast<uint32_t>(raw.value_bits & 0xFFFFFFFFULL));
            return true;
        case PointType::Int64:
            *out = PointValue::MakeInt64(
                static_cast<int64_t>(raw.value_bits));
            return true;
        case PointType::Float: {
            const uint32_t bits =
                static_cast<uint32_t>(raw.value_bits & 0xFFFFFFFFULL);
            float v = 0.0f;
            std::memcpy(&v, &bits, sizeof(v));
            *out = PointValue::MakeFloat(v);
            return true;
        }
        case PointType::Double: {
            const uint64_t bits = raw.value_bits;
            double v = 0.0;
            std::memcpy(&v, &bits, sizeof(v));
            *out = PointValue::MakeDouble(v);
            return true;
        }
        case PointType::String: {
            const size_t len = strnlen(raw.value_str, sizeof(raw.value_str));
            if (len >= sizeof(raw.value_str) || len > kMaxStringBytes) {
                return false;
            }
            *out = PointValue::MakeString(std::string(raw.value_str, len));
            return true;
        }
    }
    return false;
}

/* rtdbd_embed_change_t → PointValue（按事件 type 解码 7 类型）。 */
bool DecodeChangeValue(const rtdbd_embed_change_t &ch, PointValue *out) {
    switch (ch.type) {
        case INDURTDB_TYPE_BOOL:
            *out = PointValue::MakeBool((ch.value_bits & 1ULL) != 0ULL);
            return true;
        case INDURTDB_TYPE_INT32: {
            int32_t v = 0;
            const uint32_t bits =
                static_cast<uint32_t>(ch.value_bits & 0xFFFFFFFFULL);
            std::memcpy(&v, &bits, sizeof(v));
            *out = PointValue::MakeInt32(v);
            return true;
        }
        case INDURTDB_TYPE_UINT32:
            *out = PointValue::MakeUInt32(
                static_cast<uint32_t>(ch.value_bits & 0xFFFFFFFFULL));
            return true;
        case INDURTDB_TYPE_INT64:
            *out = PointValue::MakeInt64(
                static_cast<int64_t>(ch.value_bits));
            return true;
        case INDURTDB_TYPE_FLOAT: {
            const uint32_t bits =
                static_cast<uint32_t>(ch.value_bits & 0xFFFFFFFFULL);
            float v = 0.0f;
            std::memcpy(&v, &bits, sizeof(v));
            *out = PointValue::MakeFloat(v);
            return true;
        }
        case INDURTDB_TYPE_DOUBLE: {
            const uint64_t bits = ch.value_bits;
            double v = 0.0;
            std::memcpy(&v, &bits, sizeof(v));
            *out = PointValue::MakeDouble(v);
            return true;
        }
        case INDURTDB_TYPE_STRING: {
            const size_t n = strnlen(ch.value_str, sizeof(ch.value_str));
            const size_t len =
                std::min({static_cast<size_t>(ch.value_len), n,
                          kMaxStringBytes});
            *out = PointValue::MakeString(std::string(ch.value_str, len));
            return true;
        }
        default:
            return false;
    }
}

}  // namespace

struct EmbeddedRuntime::Impl {
    using Task = std::function<bool(std::string *)>;

    explicit Impl(RuntimeOptions options)
        : options_(options), capabilities_(BuildCapabilities()) {}

    ~Impl() { (void)StopLocked(StopMode::kPreserve, nullptr); }

    /* 能力位为编译期常量（rtdbd_embed_capabilities），构造时缓存一次，避免在
     * change 回调内重入上游 API。 */
    static RuntimeCapabilities BuildCapabilities() {
        RuntimeCapabilities caps;
        const uint64_t bits = rtdbd_embed_capabilities(nullptr);
        caps.embed_api = true;
        caps.lifecycle_api = true;
        caps.no_process_signals = true; /* 上游不安装/不修改进程信号处理 */
        caps.log_callback = true;
        caps.uds_v3 = (bits & RTDBD_EMBED_CAP_UDS) != 0u;
        caps.admin_vsoa_18999 = (bits & RTDBD_EMBED_CAP_VSOA_ADMIN) != 0u;
        caps.sync_peer_18998 = (bits & RTDBD_EMBED_CAP_VSOA_PEER) != 0u;
        caps.dispatch_authority = (bits & RTDBD_EMBED_CAP_DISPATCH_WRITE) != 0u;
        caps.entry_zero_normalize = (bits & RTDBD_EMBED_CAP_NORMALIZE_TS) != 0u;
        caps.change_sink = (bits & RTDBD_EMBED_CAP_CHANGE_SOURCE) != 0u;
        caps.multi_vsoa_servers =
            (bits & RTDBD_EMBED_CAP_VSOA_ADMIN) != 0u &&
            (bits & RTDBD_EMBED_CAP_VSOA_PEER) != 0u;
        caps.owner_preserve_protocol = true;
        return caps;
    }

    RuntimeCapabilities Capabilities() const { return capabilities_; }

    bool Prepare(const RuntimeConfig &config,
                 const std::vector<PointDef> &catalog,
                 std::string *error) {
        if (g_in_change_callback) {
            SetError(error, kReentrantError);
            return false;
        }
        std::lock_guard<std::mutex> api(lifecycle_mu_);
        EnsureWorker();
        return RunSync(
            [this, &config, &catalog](std::string *err) {
                if (rt_ != nullptr) {
                    SetError(err, "embedded rtdbd runtime already prepared/started");
                    return false;
                }
                return DoPrepare(config, catalog, err);
            },
            error);
    }

    bool Start(std::string *error) {
        if (g_in_change_callback) {
            SetError(error, kReentrantError);
            return false;
        }
        std::lock_guard<std::mutex> api(lifecycle_mu_);
        if (!worker_.joinable()) {
            SetError(error, "embedded rtdbd runtime not prepared");
            return false;
        }
        return RunSync(
            [this](std::string *err) {
                if (rt_ == nullptr || !prepared_ || started_) {
                    SetError(err, "embedded rtdbd runtime not in prepared state");
                    return false;
                }
                const int rc = rtdbd_embed_start_prepared(rt_);
                if (rc != RTDBD_EMBED_OK) {
                    SetError(err, std::string("rtdbd_embed_start_prepared failed: ") +
                                      rtdbd_embed_strerror(rc));
                    /* 失败后上游句柄不可继续使用（已清理，保留既有段）。 */
                    rtdbd_embed_destroy(rt_);
                    rt_ = nullptr;
                    prepared_ = false;
                    started_ = false;
                    ready_.store(false);
                    return false;
                }
                prepared_ = false;
                started_ = true;

                /* 仅对本节点新建点应用 has_initial 初值（本地初始化写：不归一化
                 * 0 时间戳、不推进 epoch、不触发变更通知）；保段重启的旧点不覆盖。 */
                if (!new_ids_.empty()) {
                    std::vector<WriteItem> initial;
                    for (const auto &kv : catalog_) {
                        const PointDef &d = kv.second;
                        if (!d.has_initial) continue;
                        if (new_ids_.count(d.id) == 0u) continue;
                        WriteItem wi;
                        wi.point = d.name;
                        wi.value = d.initial_value;
                        wi.source_ts_ns = 0;
                        wi.base_quality = d.initial_quality;
                        initial.push_back(std::move(wi));
                    }
                    if (!initial.empty()) {
                        const WriteResponse ir = DoWriteLocalInit(initial);
                        std::string failed_point;
                        bool init_ok = (ir.request_code == kCodeOk);
                        if (init_ok) {
                            for (const auto &r : ir.results) {
                                if (!r.ok) {
                                    init_ok = false;
                                    failed_point = r.point;
                                    break;
                                }
                            }
                        }
                        if (!init_ok) {
                            SetError(err, failed_point.empty()
                                             ? "initial value write failed"
                                             : "initial value write failed: " + failed_point);
                            /* fail-closed：本次新建段（旧段无命名点）直接销毁，避免
                             * 半初始化段留下后重试丢失初值；既有旧段保留，释放句柄
                             * 并复位本地状态。（有效输入已在 Prepare 预检，正常
                             * 不会走到此路径。） */
                            (void)rtdbd_embed_stop(rt_, had_existing_points_);
                            rtdbd_embed_destroy(rt_);
                            rt_ = nullptr;
                            prepared_ = false;
                            started_ = false;
                            ready_.store(false);
                            had_existing_points_ = false;
                            catalog_.clear();
                            id_to_name_.clear();
                            last_change_.clear();
                            new_ids_.clear();
                            return false;
                        }
                    }
                }
                new_ids_.clear();
                ready_.store(true);
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    polling_ = true;
                    polling_rt_ = rt_;
                }
                cv_.notify_all();
                return true;
            },
            error);
    }

    bool Stop(StopMode mode, std::string *error) {
        if (g_in_change_callback) {
            SetError(error, kReentrantError);
            return false;
        }
        std::lock_guard<std::mutex> api(lifecycle_mu_);
        return StopLocked(mode, error);
    }

    bool IsReady() const { return ready_.load(std::memory_order_acquire); }

    void SetChangeSink(ChangeSink *sink) {
        if (g_in_change_callback) {
            return;
        }
        std::lock_guard<std::mutex> lk(sink_mu_);
        sink_ = sink;
    }

    ReadResponse Read(const std::vector<std::string> &points) {
        if (g_in_change_callback) {
            return ReentrantRead();
        }
        ReadResponse resp;
        if (!ready_.load(std::memory_order_acquire)) {
            return NotReadyRead();
        }
        std::string queue_err;
        bool rejected = false;
        const bool ok = EnqueueSync(
            [this, &points, &resp](std::string *) {
                resp = DoRead(points);
                return true;
            },
            true, &queue_err, &rejected);
        if (!ok) {
            if (rejected) {
                return NotReadyRead();
            }
            ReadResponse fail;
            fail.request_code = kCodeInternal;
            fail.message = queue_err.empty() ? "embedded rtdbd read failed"
                                             : queue_err;
            return fail;
        }
        return resp;
    }

    WriteResponse Write(const std::vector<WriteItem> &writes, int timeout_ms) {
        if (g_in_change_callback) {
            return ReentrantWrite();
        }
        if (!ready_.load(std::memory_order_acquire)) {
            return NotReadyWrite();
        }
        std::string queue_err;
        bool rejected = false;
        WriteResponse resp;
        const bool ok = EnqueueSync(
            [this, &writes, &resp, timeout_ms](std::string *) {
                resp = DoWrite(writes, timeout_ms);
                return true;
            },
            true, &queue_err, &rejected);
        if (!ok) {
            if (rejected) {
                return NotReadyWrite();
            }
            WriteResponse fail;
            fail.request_code = kCodeInternal;
            fail.message =
                queue_err.empty() ? "embedded rtdbd write failed" : queue_err;
            return fail;
        }
        return resp;
    }

    WriteResponse WriteLocalInit(const std::vector<WriteItem> &writes) {
        if (g_in_change_callback) {
            return ReentrantWrite();
        }
        if (!ready_.load(std::memory_order_acquire)) {
            return NotReadyWrite();
        }
        std::string queue_err;
        bool rejected = false;
        WriteResponse resp;
        const bool ok = EnqueueSync(
            [this, &writes, &resp](std::string *) {
                resp = DoWriteLocalInit(writes);
                return true;
            },
            true, &queue_err, &rejected);
        if (!ok) {
            if (rejected) {
                return NotReadyWrite();
            }
            WriteResponse fail;
            fail.request_code = kCodeInternal;
            fail.message = queue_err.empty()
                               ? "embedded rtdbd local init write failed"
                               : queue_err;
            return fail;
        }
        return resp;
    }

    ListResponse List(const ListRequest &request) {
        if (g_in_change_callback) {
            return ReentrantList();
        }
        ListResponse resp;
        if (!ready_.load(std::memory_order_acquire)) {
            return NotReadyList();
        }
        std::string queue_err;
        bool rejected = false;
        const bool ok = EnqueueSync(
            [this, &request, &resp](std::string *) {
                resp = DoList(request);
                return true;
            },
            true, &queue_err, &rejected);
        if (!ok) {
            if (rejected) {
                return NotReadyList();
            }
            ListResponse fail;
            fail.request_code = kCodeInternal;
            fail.message = queue_err.empty() ? "embedded rtdbd list failed"
                                             : queue_err;
            return fail;
        }
        return resp;
    }

    bool AppendCatalog(const std::vector<PointDef> &defs, std::string *error) {
        if (g_in_change_callback) {
            SetError(error, kReentrantError);
            return false;
        }
        std::lock_guard<std::mutex> api(lifecycle_mu_);
        if (!worker_.joinable()) {
            SetError(error, "embedded rtdbd runtime not prepared");
            return false;
        }
        return RunSync(
            [this, &defs](std::string *err) {
                return DoAppendCatalog(defs, err);
            },
            error);
    }

    static ReadResponse NotReadyRead() {
        ReadResponse resp;
        resp.request_code = kCodeStorageNotReady;
        resp.message = "storage not ready";
        return resp;
    }
    static ReadResponse ReentrantRead() {
        ReadResponse resp;
        resp.request_code = kCodeInternal;
        resp.message = kReentrantError;
        return resp;
    }
    static WriteResponse ReentrantWrite() {
        WriteResponse resp;
        resp.request_code = kCodeInternal;
        resp.message = kReentrantError;
        return resp;
    }
    static ListResponse ReentrantList() {
        ListResponse resp;
        resp.request_code = kCodeInternal;
        resp.message = kReentrantError;
        return resp;
    }
    static WriteResponse NotReadyWrite() {
        WriteResponse resp;
        resp.request_code = kCodeStorageNotReady;
        resp.message = "storage not ready";
        return resp;
    }
    static ListResponse NotReadyList() {
        ListResponse resp;
        resp.request_code = kCodeStorageNotReady;
        resp.message = "storage not ready";
        return resp;
    }

private:
    ReadResponse DoRead(const std::vector<std::string> &points) {
        if (!started_ || rt_ == nullptr ||
            !ready_.load(std::memory_order_acquire)) {
            return NotReadyRead();
        }
        ReadResponse resp;
        resp.results.resize(points.size());
        struct Pending {
            size_t index;
            uint32_t id;
            PointType type;
            uint8_t rtdbd_type;
        };
        std::vector<Pending> pending;
        pending.reserve(points.size());
        for (size_t i = 0; i < points.size(); ++i) {
            auto &item = resp.results[i];
            item.point = points[i];
            if (!IsValidPointName(points[i])) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            const auto it = catalog_.find(points[i]);
            if (it == catalog_.end()) {
                item.ok = false;
                item.code = kCodeNotFound;
                continue;
            }
            uint8_t rtdbd_type = 0;
            if (!RtdbdTypeOf(it->second.type, &rtdbd_type)) {
                item.ok = false;
                item.code = kCodeInternal;
                continue;
            }
            pending.push_back(
                Pending{i, it->second.id, it->second.type, rtdbd_type});
        }

        static_assert(kMaxBatchPoints <= RTDBD_BATCH_MAX,
                      "host batch limit must not exceed rtdbd batch limit");
        for (size_t base = 0; base < pending.size();
             base += kMaxBatchPoints) {
            const size_t n =
                std::min(kMaxBatchPoints, pending.size() - base);
            std::vector<uint32_t> ids(n);
            for (size_t j = 0; j < n; ++j) {
                ids[j] = pending[base + j].id;
            }
            std::vector<rtdbd_get_resp_t> out(n);
            std::vector<uint16_t> status(n);
            const int rc = rtdbd_embed_batch_read(
                rt_, ids.data(), n, out.data(), status.data());
            if (rc != RTDBD_EMBED_RESULT_OK) {
                ReadResponse failed;
                if (rc == RTDBD_EMBED_RESULT_NOT_READY) {
                    failed.request_code = kCodeStorageNotReady;
                    failed.message = "storage not ready";
                } else if (rc == RTDBD_EMBED_RESULT_INVALID_ARG) {
                    failed.request_code = kCodeBadRequest;
                    failed.message =
                        std::string("rtdbd_embed_batch_read invalid arg: ") +
                        rtdbd_embed_result_strerror(rc);
                } else {
                    failed.request_code = kCodeInternal;
                    failed.message =
                        std::string("rtdbd_embed_batch_read failed: ") +
                        rtdbd_embed_result_strerror(rc);
                }
                return failed;
            }
            for (size_t j = 0; j < n; ++j) {
                const Pending &p = pending[base + j];
                auto &item = resp.results[p.index];
                const uint16_t st = status[j];
                if (st == RTDBD_EMBED_RESULT_NOT_READY) {
                    return NotReadyRead();
                }
                if (st != RTDBD_EMBED_RESULT_OK) {
                    item.ok = false;
                    item.code = MapReadStatus(st);
                    continue;
                }
                PointValue value;
                if (!ConvertReadValue(p.type, p.rtdbd_type, out[j], &value)) {
                    item.ok = false;
                    item.code = kCodeInternal;
                    continue;
                }
                item.ok = true;
                item.code = kCodeOk;
                item.value = std::move(value);
                item.quality = out[j].quality;
                const uint64_t ts = out[j].source_ts_ns != 0
                                        ? out[j].source_ts_ns
                                        : out[j].timestamp_ns;
                item.ts_ns = static_cast<int64_t>(ts);
            }
        }
        return resp;
    }

    WriteResponse DoWrite(const std::vector<WriteItem> &writes,
                          int timeout_ms) {
        (void)timeout_ms;
        if (!started_ || rt_ == nullptr ||
            !ready_.load(std::memory_order_acquire)) {
            return NotReadyWrite();
        }
        WriteResponse resp;
        resp.results.resize(writes.size());
        struct Pending {
            size_t index;
            uint32_t id;
            PointType type;
            uint8_t rtdbd_type;
            int64_t source_ts_ns;
        };
        std::vector<Pending> pending;
        pending.reserve(writes.size());
        for (size_t i = 0; i < writes.size(); ++i) {
            const WriteItem &w = writes[i];
            auto &item = resp.results[i];
            item.point = w.point;
            if (!IsValidPointName(w.point)) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            const auto it = catalog_.find(w.point);
            if (it == catalog_.end()) {
                item.ok = false;
                item.code = kCodeNotFound;
                continue;
            }
            if (it->second.access != PointAccess::ReadWrite) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            if (w.value.type != it->second.type ||
                !ValidatePointValue(w.value, nullptr)) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            if (w.source_ts_ns < 0 ||
                w.base_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            uint8_t rtdbd_type = 0;
            if (!RtdbdTypeOf(it->second.type, &rtdbd_type)) {
                item.ok = false;
                item.code = kCodeInternal;
                continue;
            }
            pending.push_back(Pending{i, it->second.id, it->second.type,
                                      rtdbd_type, w.source_ts_ns});
        }

        /* 单批 0 时间戳共享同一 REALTIME 生效时刻（同批归一化、0 不落库）。 */
        const int64_t batch_now_ns = RealtimeNs();
        for (auto &p : pending) {
            if (p.source_ts_ns == 0) {
                p.source_ts_ns = batch_now_ns;
            }
        }

        static_assert(kMaxBatchPoints <= RTDBD_BATCH_MAX,
                      "host batch limit must not exceed rtdbd batch limit");
        std::vector<rtdbd_embed_write_req_ex_t> reqs;
        std::vector<rtdbd_embed_write_resp_t> out;
        for (size_t base = 0; base < pending.size();
             base += kMaxBatchPoints) {
            const size_t n =
                std::min(kMaxBatchPoints, pending.size() - base);
            reqs.resize(n);
            out.assign(n, rtdbd_embed_write_resp_t{});
            for (size_t j = 0; j < n; ++j) {
                const Pending &p = pending[base + j];
                EncodeWriteReqEx(writes[p.index], p.id, p.rtdbd_type,
                                 static_cast<uint64_t>(p.source_ts_ns), eff_,
                                 &reqs[j]);
            }
            const int rc =
                rtdbd_embed_dispatch_write_ex(rt_, reqs.data(), n, out.data());
            if (rc != RTDBD_EMBED_RESULT_OK) {
                if (rc == RTDBD_EMBED_RESULT_NOT_READY) {
                    return NotReadyWrite();
                }
                WriteResponse failed;
                if (rc == RTDBD_EMBED_RESULT_INVALID_ARG) {
                    failed.request_code = kCodeBadRequest;
                    failed.message =
                        std::string("rtdbd_embed_dispatch_write_ex invalid arg: ") +
                        rtdbd_embed_result_strerror(rc);
                } else {
                    failed.request_code = kCodeInternal;
                    failed.message =
                        std::string("rtdbd_embed_dispatch_write_ex failed: ") +
                        rtdbd_embed_result_strerror(rc);
                }
                return failed;
            }
            for (size_t j = 0; j < n; ++j) {
                const Pending &p = pending[base + j];
                auto &item = resp.results[p.index];
                const uint16_t st = out[j].status;
                if (st == RTDBD_EMBED_RESULT_NOT_READY) {
                    return NotReadyWrite();
                }
                if (st != RTDBD_EMBED_RESULT_OK) {
                    item.ok = false;
                    item.code = MapWriteStatus(st);
                    continue;
                }
                item.ok = true;
                item.code = kCodeOk;
                item.source_ts_ns =
                    out[j].effective_source_ts_ns != 0
                        ? static_cast<int64_t>(out[j].effective_source_ts_ns)
                        : p.source_ts_ns;
                item.quality = out[j].quality;
            }
        }
        return resp;
    }

    /* 本地初始化写：不归一化 0 时间戳、不推进 epoch、不触发变更通知；
     * 成功后同步更新变化抑制基线。 */
    WriteResponse DoWriteLocalInit(const std::vector<WriteItem> &writes) {
        if (rt_ == nullptr || (!prepared_ && !started_)) {
            return NotReadyWrite();
        }
        WriteResponse resp;
        resp.results.resize(writes.size());
        struct Pending {
            size_t index;
            uint32_t id;
            PointType type;
            uint8_t rtdbd_type;
        };
        std::vector<Pending> pending;
        pending.reserve(writes.size());
        for (size_t i = 0; i < writes.size(); ++i) {
            const WriteItem &w = writes[i];
            auto &item = resp.results[i];
            item.point = w.point;
            if (!IsValidPointName(w.point)) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            const auto it = catalog_.find(w.point);
            if (it == catalog_.end()) {
                item.ok = false;
                item.code = kCodeNotFound;
                continue;
            }
            if (it->second.access != PointAccess::ReadWrite) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            if (w.value.type != it->second.type ||
                !ValidatePointValue(w.value, nullptr)) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            if (w.source_ts_ns < 0 ||
                w.base_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
                item.ok = false;
                item.code = kCodeBadRequest;
                continue;
            }
            uint8_t rtdbd_type = 0;
            if (!RtdbdTypeOf(it->second.type, &rtdbd_type)) {
                item.ok = false;
                item.code = kCodeInternal;
                continue;
            }
            pending.push_back(Pending{i, it->second.id, it->second.type,
                                      rtdbd_type});
        }

        static_assert(kMaxBatchPoints <= RTDBD_BATCH_MAX,
                      "host batch limit must not exceed rtdbd batch limit");
        std::vector<rtdbd_embed_write_req_ex_t> reqs;
        std::vector<rtdbd_embed_write_resp_t> out;
        for (size_t base = 0; base < pending.size();
             base += kMaxBatchPoints) {
            const size_t n =
                std::min(kMaxBatchPoints, pending.size() - base);
            reqs.resize(n);
            out.assign(n, rtdbd_embed_write_resp_t{});
            for (size_t j = 0; j < n; ++j) {
                const Pending &p = pending[base + j];
                EncodeWriteReqEx(writes[p.index], p.id, p.rtdbd_type,
                                 static_cast<uint64_t>(writes[p.index].source_ts_ns),
                                 eff_, &reqs[j]);
            }
            const int rc =
                rtdbd_embed_local_init_write(rt_, reqs.data(), n, out.data());
            if (rc != RTDBD_EMBED_RESULT_OK) {
                if (rc == RTDBD_EMBED_RESULT_NOT_READY) {
                    return NotReadyWrite();
                }
                WriteResponse failed;
                if (rc == RTDBD_EMBED_RESULT_INVALID_ARG) {
                    failed.request_code = kCodeBadRequest;
                    failed.message =
                        std::string("rtdbd_embed_local_init_write invalid arg: ") +
                        rtdbd_embed_result_strerror(rc);
                } else {
                    failed.request_code = kCodeInternal;
                    failed.message =
                        std::string("rtdbd_embed_local_init_write failed: ") +
                        rtdbd_embed_result_strerror(rc);
                }
                return failed;
            }
            for (size_t j = 0; j < n; ++j) {
                const Pending &p = pending[base + j];
                auto &item = resp.results[p.index];
                const uint16_t st = out[j].status;
                if (st == RTDBD_EMBED_RESULT_NOT_READY) {
                    return NotReadyWrite();
                }
                if (st != RTDBD_EMBED_RESULT_OK) {
                    item.ok = false;
                    item.code = MapWriteStatus(st);
                    continue;
                }
                item.ok = true;
                item.code = kCodeOk;
                item.source_ts_ns =
                    static_cast<int64_t>(out[j].effective_source_ts_ns);
                item.quality = out[j].quality;
                /* 本地初始化不通知，但需更新抑制基线，避免后续同值写误报。 */
                last_change_[p.id] = ChangeBaseline{writes[p.index].value,
                                                    item.quality};
            }
        }
        return resp;
    }

    ListResponse DoList(const ListRequest &request) {
        if (!started_ || rt_ == nullptr ||
            !ready_.load(std::memory_order_acquire)) {
            return NotReadyList();
        }
        ListResponse resp;
        size_t limit = request.limit;
        if (limit == 0) {
            limit = kDefaultListLimit;
        }
        if (limit > kMaxListLimit) {
            limit = kMaxListLimit;
        }
        BytewiseLess less;
        size_t collected = 0;
        std::string last;
        auto it = catalog_.lower_bound(request.prefix);
        for (; it != catalog_.end(); ++it) {
            if (it->first.compare(0, request.prefix.size(), request.prefix) !=
                0) {
                break;
            }
            if (!request.cursor.empty() &&
                !less(request.cursor, it->first)) {
                continue;
            }
            if (collected == limit) {
                resp.next_cursor = last;
                break;
            }
            PointInfo info;
            info.name = it->first;
            info.id = it->second.id;
            info.partition = it->second.partition;
            info.type = it->second.type;
            info.access = it->second.access;
            resp.points.push_back(std::move(info));
            last = it->first;
            ++collected;
        }
        return resp;
    }

    bool DoAppendCatalog(const std::vector<PointDef> &defs_in,
                         std::string *error) {
        if (rt_ == nullptr || (!prepared_ && !started_)) {
            SetError(error, "embedded rtdbd runtime not prepared");
            return false;
        }
        if (defs_in.empty()) {
            return true;
        }
        std::vector<rtdbd_embed_point_def_t> rdefs;
        rdefs.reserve(defs_in.size());
        std::vector<PointDef> accepted;
        accepted.reserve(defs_in.size());
        std::set<std::string> batch_names;
        std::set<uint32_t> batch_ids;
        for (const auto &d : defs_in) {
            std::string conv_err;
            if (!ValidatePointDefHost(d, &conv_err)) {
                SetError(error, "catalog append: point '" + d.name + "': " +
                                    conv_err);
                return false;
            }
            if (catalog_.find(d.name) != catalog_.end() ||
                !batch_names.insert(d.name).second) {
                SetError(error, "catalog append: duplicate point name: " +
                                    d.name);
                return false;
            }
            if (id_to_name_.find(d.id) != id_to_name_.end() ||
                !batch_ids.insert(d.id).second) {
                SetError(error, "catalog append: duplicate point id: " +
                                    d.name);
                return false;
            }
            rtdbd_embed_point_def_t rd;
            if (!ToRtdbdPointDef(d, &rd, &conv_err)) {
                SetError(error, "catalog append: point '" + d.name + "': " +
                                    conv_err);
                return false;
            }
            rdefs.push_back(rd);
            accepted.push_back(d);
        }
        const int rc =
            rtdbd_embed_catalog_append(rt_, rdefs.data(), rdefs.size());
        if (rc != RTDBD_EMBED_RESULT_OK) {
            SetError(error, std::string("rtdbd_embed_catalog_append failed: ") +
                                rtdbd_embed_result_strerror(rc));
            return false;
        }
        for (const auto &d : accepted) {
            catalog_.emplace(d.name, d);
            id_to_name_.emplace(d.id, d.name);
        }
        for (const auto &d : accepted) {
            if (!d.has_meta) continue;
            rtdbd_meta_payload_t mp;
            FillMetaPayload(d.meta, &mp);
            const int mrc = rtdbd_embed_set_meta(rt_, d.id, &mp);
            if (mrc != RTDBD_EMBED_RESULT_OK) {
                SetError(error, "rtdbd_embed_set_meta failed for '" + d.name +
                                    "': " + rtdbd_embed_result_strerror(mrc));
                return false;
            }
        }
        if (started_) {
            std::vector<WriteItem> initial;
            for (const auto &d : accepted) {
                if (!d.has_initial) continue;
                WriteItem wi;
                wi.point = d.name;
                wi.value = d.initial_value;
                wi.source_ts_ns = 0;
                wi.base_quality = d.initial_quality;
                initial.push_back(std::move(wi));
            }
            if (!initial.empty()) {
                const WriteResponse ir = DoWriteLocalInit(initial);
                std::string failed_point;
                bool ok = (ir.request_code == kCodeOk);
                if (ok) {
                    for (const auto &r : ir.results) {
                        if (!r.ok) {
                            ok = false;
                            failed_point = r.point;
                            break;
                        }
                    }
                }
                if (!ok) {
                    SetError(error, failed_point.empty()
                                        ? "initial value write failed after catalog append (catalog may already include appended points)"
                                        : "initial value write failed after catalog append: " +
                                              failed_point + " (catalog may already include appended points)");
                    return false;
                }
            }
        } else {
            for (const auto &d : accepted) {
                new_ids_.insert(d.id);
            }
        }
        return true;
    }

    static void ChangeAdapter(void *ctx, const rtdbd_embed_change_t *ch) {
        if (ctx == nullptr || ch == nullptr) {
            return;
        }
        static_cast<Impl *>(ctx)->HandleRtdbdChange(ch);
    }

    struct ChangeBaseline {
        PointValue value;
        uint8_t quality = 0;
    };

    bool IsValueChanged(uint32_t point_id, PointType type,
                        const PointValue &value, uint8_t quality) {
        auto it = last_change_.find(point_id);
        if (it == last_change_.end()) {
            if (value == DefaultCatalogValue(type) && quality == 0) {
                return false;
            }
            last_change_[point_id] = ChangeBaseline{value, quality};
            return true;
        }
        if (it->second.value == value && it->second.quality == quality) {
            return false;
        }
        it->second.value = value;
        it->second.quality = quality;
        return true;
    }

    void HandleRtdbdChange(const rtdbd_embed_change_t *ch) {
        const auto nit = id_to_name_.find(ch->point_id);
        if (nit == id_to_name_.end()) {
            return;
        }
        const auto cit = catalog_.find(nit->second);
        if (cit == catalog_.end()) {
            return;
        }
        uint8_t expected_type = 0;
        if (!RtdbdTypeOf(cit->second.type, &expected_type) ||
            expected_type != ch->type) {
            return;
        }
        PointValue value;
        if (!DecodeChangeValue(*ch, &value)) {
            return;
        }
        const uint8_t quality = ch->quality;
        if (!IsValueChanged(ch->point_id, cit->second.type, value, quality)) {
            return;
        }
        ChangeSink *sink = nullptr;
        {
            std::lock_guard<std::mutex> lk(sink_mu_);
            sink = sink_;
        }
        if (sink == nullptr) {
            return;
        }
        ChangeEvent ev;
        ev.point = nit->second;
        ev.value = std::move(value);
        ev.quality = quality;
        const uint64_t ts = ch->source_ts_ns != 0 ? ch->source_ts_ns
                                                  : ch->timestamp_ns;
        ev.effective_ts_ns = static_cast<int64_t>(ts);
        ev.origin = (ch->source == RTDBD_EMBED_CHANGE_SRC_SYNC_APPLY)
                        ? ChangeOrigin::kSyncApply
                        : ChangeOrigin::kDispatch;
        ev.changed = true;
        ChangeCallbackScope scope;
        try {
            sink->OnPointChanged(ev);
        } catch (...) {
            /* 回调异常不得穿越上游 C 边界；sink 违约由宿主自负。 */
        }
    }

    bool StopLocked(StopMode mode, std::string *error) {
        if (!worker_.joinable()) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                accepting_ = false;
            }
            {
                std::lock_guard<std::mutex> lk(sink_mu_);
                sink_ = nullptr;
            }
            prepared_ = false;
            started_ = false;
            ready_.store(false);
            return true;
        }
        const bool keep_shm = (mode == StopMode::kPreserve);
        const bool ok = RunSync(
            [this, keep_shm](std::string *err) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    polling_ = false;
                    polling_rt_ = nullptr;
                }
                bool result = true;
                if (rt_ != nullptr) {
                    const int rc = rtdbd_embed_stop(rt_, keep_shm);
                    if (rc != RTDBD_EMBED_OK && rc != RTDBD_EMBED_ERR_STATE) {
                        SetError(err, std::string("rtdbd_embed_stop failed: ") +
                                          rtdbd_embed_strerror(rc));
                        result = false;
                    }
                    rtdbd_embed_destroy(rt_);
                    rt_ = nullptr;
                }
                prepared_ = false;
                started_ = false;
                ready_.store(false);
                catalog_.clear();
                id_to_name_.clear();
                last_change_.clear();
                new_ids_.clear();
                had_existing_points_ = false;
                {
                    std::lock_guard<std::mutex> lk(sink_mu_);
                    sink_ = nullptr;
                }
                return result;
            },
            error);
        {
            std::lock_guard<std::mutex> lk(mu_);
            accepting_ = false;
            shutdown_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        return ok;
    }

    bool DoPrepare(const RuntimeConfig &config,
                   const std::vector<PointDef> &catalog,
                   std::string *error) {
        had_existing_points_ = false;
        std::vector<rtdbd_embed_point_def_t> defs;
        defs.reserve(catalog.size());
        std::map<std::string, PointDef, BytewiseLess> table;
        std::map<uint32_t, std::string> id_table;
        for (const auto &p : catalog) {
            std::string conv_err;
            if (!ValidatePointDefHost(p, &conv_err)) {
                SetError(error, "catalog: point '" + p.name + "': " +
                                    conv_err);
                return false;
            }
            if (config.max_points > 0u && p.id >= config.max_points) {
                SetError(error, "catalog: point '" + p.name +
                                    "': id out of range");
                return false;
            }
            rtdbd_embed_point_def_t def;
            if (!ToRtdbdPointDef(p, &def, &conv_err)) {
                SetError(error, "catalog: point '" + p.name + "': " +
                                    conv_err);
                return false;
            }
            if (!table.emplace(p.name, p).second) {
                SetError(error, "catalog: duplicate point name: " + p.name);
                return false;
            }
            if (!id_table.emplace(p.id, p.name).second) {
                SetError(error, "catalog: duplicate point id: " + p.name);
                return false;
            }
            defs.push_back(def);
        }

        eff_ = ResolveOptions(config, options_);

        std::string peer_token;
        if (eff_.enable_vsoa_peer) {
            if (!LoadSyncPeerToken(config.peer_token_file, &peer_token,
                                   error)) {
                return false;
            }
        }
        CfgHolder holder(config, eff_, peer_token);
        holder.cfg.change_fn = &Impl::ChangeAdapter;
        holder.cfg.change_ctx = this;
        rtdbd_runtime_t *rt = nullptr;
        const int rc = rtdbd_embed_prepare(&holder.cfg, &rt);
        if (rc != RTDBD_EMBED_OK || rt == nullptr) {
            if (rt != nullptr) {
                rtdbd_embed_destroy(rt);
            }
            SetError(error, std::string("rtdbd_embed_prepare failed: ") +
                                rtdbd_embed_strerror(rc));
            return false;
        }

        /* 目录同步：旧段空 → 全量 register（全部为新建点）；旧段非空 → validate，
         * MISSING 按 ID 连续分组增量 register（新建点），EXTRA/MISMATCH fail-closed。 */
        bool has_existing = false;
        if (!HasExistingCatalogPoints(rt, &has_existing, error)) {
            rtdbd_embed_destroy(rt);
            return false;
        }

        /* 元数据应用（带旧值回滚）：只处理 only_ids 内 has_meta 的点。失败时恢复
         * 已改写的旧元数据，保证调用方可在不改变旧段的前提下返回失败。 */
        struct MetaRollback {
            rtdbd_runtime_t *rt = nullptr;
            std::vector<std::pair<uint32_t, rtdbd_meta_payload_t>> saved;
            void Restore() {
                if (rt == nullptr) return;
                for (size_t i = saved.size(); i > 0; --i) {
                    (void)rtdbd_embed_set_meta(rt, saved[i - 1].first,
                                               &saved[i - 1].second);
                }
            }
        };
        auto apply_meta = [&](const std::set<uint32_t> &only_ids,
                              MetaRollback *rb, std::string *err) -> bool {
            rb->rt = rt;
            rb->saved.clear();
            for (const auto &kv : table) {
                const PointDef &d = kv.second;
                if (!d.has_meta || only_ids.count(d.id) == 0u) continue;
                rtdbd_meta_payload_t old_meta;
                std::memset(&old_meta, 0, sizeof(old_meta));
                const int grc = rtdbd_embed_get_meta(rt, d.id, &old_meta);
                if (grc != RTDBD_EMBED_RESULT_OK) {
                    SetError(err, "rtdbd_embed_get_meta failed for '" + d.name +
                                      "': " + rtdbd_embed_result_strerror(grc));
                    return false;
                }
                rtdbd_meta_payload_t mp;
                FillMetaPayload(d.meta, &mp);
                rb->saved.emplace_back(d.id, old_meta);
                const int mrc = rtdbd_embed_set_meta(rt, d.id, &mp);
                if (mrc != RTDBD_EMBED_RESULT_OK) {
                    SetError(err, "rtdbd_embed_set_meta failed for '" + d.name +
                                      "': " + rtdbd_embed_result_strerror(mrc));
                    rb->Restore();
                    return false;
                }
            }
            return true;
        };

        std::set<uint32_t> all_ids;
        for (const auto &p : catalog) all_ids.insert(p.id);
        std::set<uint32_t> new_ids;
        if (!has_existing) {
            new_ids = all_ids;
            if (!defs.empty()) {
                const int reg =
                    rtdbd_embed_catalog_register(rt, defs.data(), defs.size());
                if (reg != RTDBD_EMBED_RESULT_OK) {
                    SetError(error, std::string("catalog register failed: ") +
                                        rtdbd_embed_result_strerror(reg));
                    rtdbd_embed_destroy(rt);
                    return false;
                }
            }
            MetaRollback rb;
            if (!apply_meta(all_ids, &rb, error)) {
                rtdbd_embed_destroy(rt); /* 新建段：destroy 清理，零副作用 */
                return false;
            }
        } else {
            size_t total = 0;
            const int count_rc = rtdbd_embed_catalog_validate(
                rt, defs.empty() ? nullptr : defs.data(), defs.size(),
                nullptr, 0, &total);
            if (count_rc != RTDBD_EMBED_RESULT_OK && total == 0) {
                SetError(error, std::string("catalog validate failed: ") +
                                    rtdbd_embed_result_strerror(count_rc));
                rtdbd_embed_destroy(rt);
                return false;
            }
            std::vector<rtdbd_embed_point_def_t> missing;
            if (total != 0) {
                /* 差异全量取回（不再设 4096 上限，支持大规模纯追加保段重启）；
                 * 内存由 vector 按实际 total 分配，分配失败 fail-closed。 */
                std::vector<rtdbd_embed_catalog_diff_t> diffs;
                try {
                    diffs.resize(total);
                } catch (const std::bad_alloc &) {
                    SetError(error, "catalog validate failed: out of memory for " +
                                        std::to_string(total) + " diff(s)");
                    rtdbd_embed_destroy(rt);
                    return false;
                }
                size_t got = 0;
                const int v = rtdbd_embed_catalog_validate(
                    rt, defs.empty() ? nullptr : defs.data(), defs.size(),
                    diffs.data(), diffs.size(), &got);
                if (v != RTDBD_EMBED_RESULT_OK && got == 0) {
                    SetError(error, std::string("catalog validate failed: ") +
                                        rtdbd_embed_result_strerror(v));
                    rtdbd_embed_destroy(rt);
                    return false;
                }
                if (got < diffs.size()) {
                    diffs.resize(got);
                }
                std::vector<rtdbd_embed_catalog_diff_t> blocking;
                for (const auto &d : diffs) {
                    if (d.kind == RTDBD_EMBED_CATALOG_DIFF_MISSING) {
                        missing.push_back(d.expected);
                    } else if (d.kind == RTDBD_EMBED_CATALOG_DIFF_EXTRA ||
                               d.kind == RTDBD_EMBED_CATALOG_DIFF_MISMATCH) {
                        blocking.push_back(d);
                    }
                }
                if (!blocking.empty()) {
                    std::string msg = "catalog mismatch with existing segment (" +
                                      std::to_string(total) + " diff(s)):";
                    const size_t shown = std::min<size_t>(blocking.size(), 8);
                    for (size_t i = 0; i < shown; ++i) {
                        const auto &d = blocking[i];
                        const auto &p =
                            (d.kind == RTDBD_EMBED_CATALOG_DIFF_EXTRA) ? d.actual
                                                                       : d.expected;
                        msg += " [";
                        msg += DiffKindText(d.kind);
                        msg += " point_id=" + std::to_string(p.point_id);
                        msg += " name=" + std::string(p.name);
                        if (d.kind == RTDBD_EMBED_CATALOG_DIFF_MISMATCH) {
                            msg += " fields=" + std::to_string(d.fields);
                        }
                        msg += "]";
                    }
                    if (blocking.size() > shown) {
                        msg += " ...";
                    }
                    SetError(error, msg);
                    rtdbd_embed_destroy(rt);
                    return false;
                }
            }
            std::set<uint32_t> missing_ids;
            for (const auto &m : missing) {
                missing_ids.insert(m.point_id);
            }
            std::set<uint32_t> existing_ids;
            for (uint32_t id : all_ids) {
                if (missing_ids.count(id) == 0u) existing_ids.insert(id);
            }
            /* 先对既有段点应用元数据（失败回滚旧元数据），再注册 MISSING 点，
             * 避免 set_meta 失败时旧段已被不可逆地写入新注册点。 */
            MetaRollback rb_existing;
            if (!apply_meta(existing_ids, &rb_existing, error)) {
                rtdbd_embed_destroy(rt);
                return false;
            }
            if (!missing.empty()) {
                std::sort(missing.begin(), missing.end(),
                          [](const rtdbd_embed_point_def_t &a,
                             const rtdbd_embed_point_def_t &b) {
                              return a.point_id < b.point_id;
                          });
                for (size_t i = 0; i < missing.size();) {
                    size_t j = i + 1;
                    while (j < missing.size() &&
                           missing[j].point_id == missing[j - 1].point_id + 1) {
                        ++j;
                    }
                    const int reg = rtdbd_embed_catalog_register(
                        rt, &missing[i], j - i);
                    if (reg != RTDBD_EMBED_RESULT_OK) {
                        rb_existing.Restore();
                        SetError(error, std::string("catalog register missing points failed: ") +
                                            rtdbd_embed_result_strerror(reg));
                        rtdbd_embed_destroy(rt);
                        return false;
                    }
                    for (size_t k = i; k < j; ++k) {
                        new_ids.insert(missing[k].point_id);
                    }
                    i = j;
                }
                MetaRollback rb_missing;
                if (!apply_meta(missing_ids, &rb_missing, error)) {
                    rb_missing.Restore();
                    rb_existing.Restore();
                    rtdbd_embed_destroy(rt);
                    return false;
                }
            }
        }

        rt_ = rt;
        catalog_.swap(table);
        id_to_name_.swap(id_table);
        last_change_.clear();
        new_ids_ = std::move(new_ids);
        had_existing_points_ = has_existing;
        prepared_ = true;
        started_ = false;
        ready_.store(false);
        return true;
    }

    bool HasExistingCatalogPoints(rtdbd_runtime_t *rt, bool *has_points,
                                  std::string *error) {
        *has_points = false;
        uint32_t offset = 0;
        for (;;) {
            rtdbd_embed_point_def_t page[1];
            size_t count = 0;
            uint32_t next = RTDBD_EMBED_CURSOR_END;
            const int rc = rtdbd_embed_catalog_scan(rt, offset, page, 1, &count,
                                                    &next);
            if (rc != RTDBD_EMBED_RESULT_OK) {
                SetError(error, std::string("catalog scan failed: ") +
                                    rtdbd_embed_result_strerror(rc));
                return false;
            }
            if (count > 0) {
                *has_points = true;
                return true;
            }
            if (next == RTDBD_EMBED_CURSOR_END) {
                return true;
            }
            offset = next;
        }
    }

    void EnsureWorker() {
        if (worker_.joinable()) {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            shutdown_ = false;
            accepting_ = true;
            polling_ = false;
            polling_rt_ = nullptr;
        }
        worker_ = std::thread(&Impl::WorkerMain, this);
    }

    bool RunSync(const Task &fn, std::string *error) {
        return EnqueueSync(fn, false, error, nullptr);
    }

    bool EnqueueSync(const Task &fn, bool require_accepting, std::string *error,
                     bool *rejected) {
        if (rejected != nullptr) {
            *rejected = false;
        }
        std::mutex done_mu;
        std::condition_variable done_cv;
        bool done = false;
        bool ok = false;
        std::string err;
        Task wrapped = [&](std::string *) {
            bool r = false;
            std::string e;
            try {
                r = fn(&e);
            } catch (...) {
                r = false;
                e = "exception in embedded rtdbd runtime thread";
            }
            {
                std::lock_guard<std::mutex> lk(done_mu);
                ok = r;
                err = std::move(e);
                done = true;
            }
            done_cv.notify_all();
            return true;
        };
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (require_accepting && !accepting_) {
                if (rejected != nullptr) {
                    *rejected = true;
                }
                SetError(error, "embedded rtdbd runtime not ready");
                return false;
            }
            tasks_.push_back(wrapped);
            if (polling_ && polling_rt_ != nullptr) {
                (void)rtdbd_embed_wakeup(polling_rt_);
            }
        }
        cv_.notify_one();
        {
            std::unique_lock<std::mutex> lk(done_mu);
            done_cv.wait(lk, [&] { return done; });
        }
        if (!ok) {
            SetError(error, err);
        }
        return ok;
    }

    void WorkerMain() {
        for (;;) {
            Task task;
            rtdbd_runtime_t *poll_rt = nullptr;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] {
                    return !tasks_.empty() ||
                           (polling_ && polling_rt_ != nullptr) || shutdown_;
                });
                if (shutdown_ && tasks_.empty()) {
                    break;
                }
                if (!tasks_.empty()) {
                    task = std::move(tasks_.front());
                    tasks_.pop_front();
                } else if (polling_ && polling_rt_ != nullptr) {
                    poll_rt = polling_rt_;
                    lk.unlock();
                    const int rc = rtdbd_embed_poll(poll_rt, 50);
                    if (rc != RTDBD_EMBED_OK && rc != RTDBD_EMBED_ERR_STATE) {
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(10));
                    }
                    continue;
                } else {
                    continue;
                }
            }
            if (task) {
                std::string ignored;
                (void)task(&ignored);
            }
        }
    }

    RuntimeOptions options_;
    EffectiveOptions eff_;
    const RuntimeCapabilities capabilities_;
    std::mutex lifecycle_mu_;
    std::mutex sink_mu_;
    ChangeSink *sink_ = nullptr;

    /* 以下状态仅在 runtime 线程读写（polling 标志另由 mu_ 保护）。 */
    rtdbd_runtime_t *rt_ = nullptr;
    bool prepared_ = false;
    bool started_ = false;
    std::atomic<bool> ready_{false};
    std::map<std::string, PointDef, BytewiseLess> catalog_;
    std::map<uint32_t, std::string> id_to_name_;
    std::map<uint32_t, ChangeBaseline> last_change_;
    std::set<uint32_t> new_ids_;
    bool had_existing_points_ = false; /* Prepare 时旧段已有命名点（近似 segment_existed） */

    /* worker 线程与任务队列。 */
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<Task> tasks_;
    bool polling_ = false;
    rtdbd_runtime_t *polling_rt_ = nullptr;
    bool shutdown_ = false;
    bool accepting_ = false;
    std::thread worker_;
};

EmbeddedRuntime::EmbeddedRuntime(RuntimeOptions options)
    : impl_(new Impl(options)) {}

EmbeddedRuntime::~EmbeddedRuntime() = default;

RuntimeCapabilities EmbeddedRuntime::Capabilities() const {
    return impl_->Capabilities();
}

bool EmbeddedRuntime::Prepare(const RuntimeConfig &config,
                              const std::vector<PointDef> &catalog,
                              std::string *error) {
    return impl_->Prepare(config, catalog, error);
}

bool EmbeddedRuntime::Start(std::string *error) {
    return impl_->Start(error);
}

bool EmbeddedRuntime::IsReady() const { return impl_->IsReady(); }

ReadResponse EmbeddedRuntime::Read(const std::vector<std::string> &points) {
    return impl_->Read(points);
}

WriteResponse EmbeddedRuntime::Write(const std::vector<WriteItem> &writes,
                                     int timeout_ms) {
    return impl_->Write(writes, timeout_ms);
}

WriteResponse EmbeddedRuntime::WriteLocalInit(
    const std::vector<WriteItem> &writes) {
    return impl_->WriteLocalInit(writes);
}

ListResponse EmbeddedRuntime::List(const ListRequest &request) {
    return impl_->List(request);
}

bool EmbeddedRuntime::AppendCatalog(const std::vector<PointDef> &defs,
                                    std::string *error) {
    return impl_->AppendCatalog(defs, error);
}

void EmbeddedRuntime::SetChangeSink(ChangeSink *sink) {
    impl_->SetChangeSink(sink);
}

bool EmbeddedRuntime::Stop(StopMode mode, std::string *error) {
    return impl_->Stop(mode, error);
}

}  // namespace host
}  // namespace rtdbd
