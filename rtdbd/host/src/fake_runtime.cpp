/**
 * @file fake_runtime.cpp
 * @brief FakeRuntime 实现（纯 C++17；语义对齐 Runtime 端口契约）。
 */
#include "rtdbd_host/fake_runtime.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <set>
#include <utility>

namespace rtdbd {
namespace host {

namespace {

int64_t RealtimeNs() {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL +
           static_cast<int64_t>(ts.tv_nsec);
}

/* 按类型构造默认点位值（与目录类型一致，保证初始读取通过类型校验）。 */
PointValue DefaultValueFor(PointType type) {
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

void SetError(std::string *error, const std::string &text) {
    if (error) {
        *error = text;
    }
}

double ValueToDouble(const PointValue &value) {
    switch (value.type) {
        case PointType::Bool: return value.bool_value ? 1.0 : 0.0;
        case PointType::Int32: return static_cast<double>(value.i32_value);
        case PointType::UInt32: return static_cast<double>(value.u32_value);
        case PointType::Int64: return static_cast<double>(value.i64_value);
        case PointType::Float: return static_cast<double>(value.f32_value);
        case PointType::Double: return value.f64_value;
        case PointType::String: return 0.0;
    }
    return 0.0;
}

/* 质量合成：基础质量码 + EURange 量程位（与 dispatch 同语义）。 */
uint8_t ComposeQuality(const PointDef &def, const PointValue &value,
                       uint8_t base_quality) {
    uint8_t limit = INDURTDB_LIMIT_NONE;
    if (def.has_meta && (def.meta.flags & INDURTDB_META_FLAG_EUR) != 0u) {
        const double x = ValueToDouble(value);
        if (x < def.meta.eur_min) {
            limit = INDURTDB_LIMIT_LOW;
        } else if (x > def.meta.eur_max) {
            limit = INDURTDB_LIMIT_HIGH;
        }
    }
    return INDURTDB_QUALITY_MAKE(base_quality, limit);
}

constexpr uint32_t kAllowedMetaFlags =
    INDURTDB_META_FLAG_EUR | INDURTDB_META_FLAG_DEADBAND |
    INDURTDB_META_FLAG_DEADBAND_PCT | INDURTDB_META_FLAG_TIMEOUT;

}  // namespace

FakeRuntime::FakeRuntime() = default;

RuntimeCapabilities FakeRuntime::Capabilities() const {
    /* 契约替身默认能力全开（用于宿主按能力分派的全路径测试）。 */
    RuntimeCapabilities caps;
    caps.embed_api = true;
    caps.lifecycle_api = true;
    caps.no_process_signals = true;
    caps.log_callback = true;
    caps.uds_v3 = true;
    caps.admin_vsoa_18999 = true;
    caps.sync_peer_18998 = true;
    caps.dispatch_authority = true;
    caps.entry_zero_normalize = true;
    caps.change_sink = true;
    caps.multi_vsoa_servers = true;
    caps.owner_preserve_protocol = true;
    return caps;
}

bool FakeRuntime::ValidateDefsLocked(const std::vector<PointDef> &defs,
                                     uint32_t max_points,
                                     bool check_id_contiguous,
                                     std::string *error) const {
    std::set<std::string> seen_names;
    std::set<uint32_t> seen_ids;
    for (const auto &kv : points_) {
        seen_names.insert(kv.first);
        seen_ids.insert(kv.second.def.id);
    }
    uint32_t next_id = 0;
    if (check_id_contiguous) {
        if (!seen_ids.empty()) {
            const uint32_t max_id = *seen_ids.rbegin();
            if (max_id == 0xFFFFFFFFu) {
                SetError(error, "point id space exhausted");
                return false;
            }
            next_id = max_id + 1u;
        }
    }
    std::set<uint32_t> batch_ids;
    for (const auto &d : defs) {
        if (!IsValidPointName(d.name)) {
            SetError(error, "invalid point name: " + d.name);
            return false;
        }
        if (!seen_names.insert(d.name).second) {
            SetError(error, "duplicate point name: " + d.name);
            return false;
        }
        if (static_cast<uint8_t>(d.type) > INDURTDB_TYPE_FLOAT) {
            SetError(error, "invalid point type for: " + d.name);
            return false;
        }
        if (d.access != PointAccess::ReadOnly &&
            d.access != PointAccess::ReadWrite) {
            SetError(error, "invalid point access for: " + d.name);
            return false;
        }
        if (max_points > 0u && d.id >= max_points) {
            SetError(error, "point id out of range for: " + d.name);
            return false;
        }
        if (!seen_ids.insert(d.id).second) {
            SetError(error, "duplicate point id: " + d.name);
            return false;
        }
        batch_ids.insert(d.id);
        if (d.has_initial && d.access != PointAccess::ReadWrite) {
            SetError(error, "initial value requires ReadWrite access for: " + d.name);
            return false;
        }
        if (d.has_meta) {
            if ((d.meta.flags & ~kAllowedMetaFlags) != 0u) {
                SetError(error, "invalid meta flags for: " + d.name);
                return false;
            }
            if ((d.meta.flags & INDURTDB_META_FLAG_EUR) != 0u &&
                (!std::isfinite(d.meta.eur_min) ||
                 !std::isfinite(d.meta.eur_max) ||
                 !(d.meta.eur_min < d.meta.eur_max))) {
                SetError(error, "invalid meta EUR range for: " + d.name);
                return false;
            }
            if (!(d.meta.deadband >= 0.0f)) {
                SetError(error, "negative meta deadband for: " + d.name);
                return false;
            }
            if ((d.meta.flags & INDURTDB_META_FLAG_DEADBAND_PCT) != 0u &&
                !(d.meta.deadband <= 100.0f)) {
                SetError(error, "percent meta deadband out of range for: " + d.name);
                return false;
            }
            const bool timeout_on =
                (d.meta.flags & INDURTDB_META_FLAG_TIMEOUT) != 0u;
            if (timeout_on != (d.meta.timeout_ms != 0u)) {
                SetError(error, "meta timeout_ms/flags mismatch for: " + d.name);
                return false;
            }
        }
        if (d.has_initial) {
            if (d.initial_value.type != d.type ||
                !ValidatePointValue(d.initial_value, nullptr)) {
                SetError(error, "invalid initial value for: " + d.name);
                return false;
            }
            if (d.initial_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
                SetError(error, "invalid initial quality for: " + d.name);
                return false;
            }
        }
    }
    if (check_id_contiguous) {
        for (uint32_t i = 0; i < defs.size(); ++i) {
            if (batch_ids.count(next_id + i) == 0u) {
                SetError(error, "appended point ids must be contiguous from "
                                + std::to_string(next_id));
                return false;
            }
        }
    }
    return true;
}

bool FakeRuntime::Prepare(const RuntimeConfig &config,
                          const std::vector<PointDef> &catalog,
                          std::string *error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (prepared_ || started_) {
        SetError(error, "fake runtime already prepared/started; stop before Prepare");
        return false;
    }
    if (!ValidateDefsLocked(catalog, config.max_points, false, error)) {
        return false;
    }
    config_ = config;
    catalog_ = catalog;
    points_.clear();
    new_ids_.clear();
    const int64_t now_ns = RealtimeNs();
    for (const auto &d : catalog_) {
        Entry e;
        e.def = d;
        e.value = DefaultValueFor(d.type);
        e.quality = INDURTDB_QUALITY_GOOD;
        e.timestamp_ns = now_ns;
        e.source_ts_ns = 0;
        points_.emplace(d.name, std::move(e));
        new_ids_.insert(d.id);
    }
    prepared_ = true;
    lifecycle_.push_back("Prepare");
    return true;
}

bool FakeRuntime::Start(std::string *error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!prepared_) {
        SetError(error, "fake runtime not prepared");
        return false;
    }
    if (started_) {
        SetError(error, "fake runtime already started");
        return false;
    }
    /* 全新启动：仅对新建点应用 has_initial 初值（不触发变更通知）。 */
    const int64_t now_ns = RealtimeNs();
    for (auto &kv : points_) {
        Entry &e = kv.second;
        if (e.def.has_initial && new_ids_.count(e.def.id) != 0u) {
            e.value = e.def.initial_value;
            e.quality = INDURTDB_QUALITY_MAKE(e.def.initial_quality, 0);
            e.timestamp_ns = now_ns;
            e.source_ts_ns = 0;
        }
    }
    new_ids_.clear();
    started_ = true;
    lifecycle_.push_back("Start");
    return true;
}

bool FakeRuntime::IsReadyLocked() const {
    return started_ && ready_injected_ && !storage_down_;
}

bool FakeRuntime::IsReady() const {
    std::lock_guard<std::mutex> lock(mu_);
    return IsReadyLocked();
}

void FakeRuntime::SetReady(bool ready) {
    std::lock_guard<std::mutex> lock(mu_);
    ready_injected_ = ready;
}

void FakeRuntime::SetStorageDown(bool down) {
    std::lock_guard<std::mutex> lock(mu_);
    storage_down_ = down;
}

bool FakeRuntime::IsPrepared() const {
    std::lock_guard<std::mutex> lock(mu_);
    return prepared_;
}

bool FakeRuntime::IsStarted() const {
    std::lock_guard<std::mutex> lock(mu_);
    return started_;
}

std::vector<std::string> FakeRuntime::LifecycleLog() const {
    std::lock_guard<std::mutex> lock(mu_);
    return lifecycle_;
}

StopMode FakeRuntime::LastStopMode() const {
    std::lock_guard<std::mutex> lock(mu_);
    return last_stop_mode_;
}

bool FakeRuntime::HasStopRecord() const {
    std::lock_guard<std::mutex> lock(mu_);
    return has_stop_;
}

RuntimeConfig FakeRuntime::PreparedConfig() const {
    std::lock_guard<std::mutex> lock(mu_);
    return config_;
}

std::vector<PointDef> FakeRuntime::PreparedCatalog() const {
    std::lock_guard<std::mutex> lock(mu_);
    return catalog_;
}

size_t FakeRuntime::PointCount() const {
    std::lock_guard<std::mutex> lock(mu_);
    return points_.size();
}

ReadResponse FakeRuntime::Read(const std::vector<std::string> &points) {
    ReadResponse resp;
    std::lock_guard<std::mutex> lock(mu_);
    if (!IsReadyLocked()) {
        resp.request_code = kCodeStorageNotReady;
        resp.message = "storage not ready";
        return resp;
    }
    resp.results.reserve(points.size());
    for (const auto &name : points) {
        ReadItemResult item;
        item.point = name;
        if (!IsValidPointName(name)) {
            item.ok = false;
            item.code = kCodeBadRequest;
            resp.results.push_back(std::move(item));
            continue;
        }
        auto it = points_.find(name);
        if (it == points_.end()) {
            item.ok = false;
            item.code = kCodeNotFound;
            resp.results.push_back(std::move(item));
            continue;
        }
        item.ok = true;
        item.code = kCodeOk;
        item.value = it->second.value;
        item.quality = it->second.quality;
        item.ts_ns = it->second.source_ts_ns != 0 ? it->second.source_ts_ns
                                                  : it->second.timestamp_ns;
        resp.results.push_back(std::move(item));
    }
    return resp;
}

WriteResponse FakeRuntime::Write(const std::vector<WriteItem> &writes,
                                 int timeout_ms) {
    /* fake 无真实分发延迟，timeout_ms 仅保留契约签名。 */
    (void)timeout_ms;
    WriteResponse resp;
    std::vector<ChangeEvent> events;
    ChangeSink *sink = nullptr;
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!IsReadyLocked()) {
            resp.request_code = kCodeStorageNotReady;
            resp.message = "storage not ready";
            return resp;
        }
        /* 同批 source_ts_ns==0/缺省共享同一 REALTIME 时刻（单批共享归一化）。 */
        const int64_t now_ns = RealtimeNs();
        resp.results.reserve(writes.size());
        for (const auto &w : writes) {
            WriteItemResult item;
            item.point = w.point;
            if (!IsValidPointName(w.point)) {
                item.ok = false;
                item.code = kCodeBadRequest;
                resp.results.push_back(std::move(item));
                continue;
            }
            auto it = points_.find(w.point);
            if (it == points_.end()) {
                item.ok = false;
                item.code = kCodeNotFound;
                resp.results.push_back(std::move(item));
                continue;
            }
            Entry &e = it->second;
            if (e.def.access != PointAccess::ReadWrite) {
                item.ok = false;
                item.code = kCodeBadRequest; /* 只读点写入按 40001 */
                resp.results.push_back(std::move(item));
                continue;
            }
            if (w.value.type != e.def.type ||
                !ValidatePointValue(w.value, nullptr)) {
                item.ok = false;
                item.code = kCodeBadRequest;
                resp.results.push_back(std::move(item));
                continue;
            }
            if (w.source_ts_ns < 0 ||
                w.base_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
                item.ok = false;
                item.code = kCodeBadRequest;
                resp.results.push_back(std::move(item));
                continue;
            }
            /* 0 不得落库：防御性归一化为当前 REALTIME（同批共享）。 */
            const int64_t effective =
                w.source_ts_ns == 0 ? now_ns : w.source_ts_ns;
            const uint8_t quality = ComposeQuality(e.def, w.value, w.base_quality);
            const bool changed = (e.value != w.value) || (e.quality != quality);
            e.value = w.value;
            e.quality = quality;
            e.source_ts_ns = effective;
            e.timestamp_ns = now_ns;
            if (changed) {
                ChangeEvent ev;
                ev.point = w.point;
                ev.value = e.value;
                ev.quality = e.quality;
                ev.effective_ts_ns = effective;
                ev.origin = ChangeOrigin::kDispatch;
                ev.changed = true;
                events.push_back(std::move(ev));
            }
            item.ok = true;
            item.code = kCodeOk;
            item.source_ts_ns = effective;
            item.quality = quality;
            resp.results.push_back(std::move(item));
        }
        sink = sink_;
    }
    /* 通知在锁外触发，避免与宿主/协议层锁顺序死锁。 */
    if (sink) {
        for (const auto &ev : events) {
            sink->OnPointChanged(ev);
        }
    }
    return resp;
}

WriteResponse FakeRuntime::WriteLocalInit(const std::vector<WriteItem> &writes) {
    WriteResponse resp;
    std::lock_guard<std::mutex> lock(mu_);
    if (!IsReadyLocked()) {
        resp.request_code = kCodeStorageNotReady;
        resp.message = "storage not ready";
        return resp;
    }
    const int64_t now_ns = RealtimeNs();
    resp.results.reserve(writes.size());
    for (const auto &w : writes) {
        WriteItemResult item;
        item.point = w.point;
        if (!IsValidPointName(w.point)) {
            item.ok = false;
            item.code = kCodeBadRequest;
            resp.results.push_back(std::move(item));
            continue;
        }
        auto it = points_.find(w.point);
        if (it == points_.end()) {
            item.ok = false;
            item.code = kCodeNotFound;
            resp.results.push_back(std::move(item));
            continue;
        }
        Entry &e = it->second;
        if (e.def.access != PointAccess::ReadWrite) {
            item.ok = false;
            item.code = kCodeBadRequest;
            resp.results.push_back(std::move(item));
            continue;
        }
        if (w.value.type != e.def.type ||
            !ValidatePointValue(w.value, nullptr)) {
            item.ok = false;
            item.code = kCodeBadRequest;
            resp.results.push_back(std::move(item));
            continue;
        }
        if (w.source_ts_ns < 0 ||
            w.base_quality > INDURTDB_QUALITY_CONFIG_ERROR) {
            item.ok = false;
            item.code = kCodeBadRequest;
            resp.results.push_back(std::move(item));
            continue;
        }
        /* 本地初始化：不归一化 0 时间戳、不计算量程位、不发送变更通知。 */
        e.value = w.value;
        e.quality = INDURTDB_QUALITY_MAKE(w.base_quality, 0);
        e.source_ts_ns = w.source_ts_ns;
        e.timestamp_ns = now_ns;
        item.ok = true;
        item.code = kCodeOk;
        item.source_ts_ns = w.source_ts_ns;
        item.quality = e.quality;
        resp.results.push_back(std::move(item));
    }
    return resp;
}

ListResponse FakeRuntime::List(const ListRequest &request) {
    ListResponse resp;
    std::lock_guard<std::mutex> lock(mu_);
    if (!IsReadyLocked()) {
        resp.request_code = kCodeStorageNotReady;
        resp.message = "storage not ready";
        return resp;
    }
    size_t limit = request.limit;
    if (limit == 0) {
        limit = kDefaultListLimit;
    }
    if (limit > kMaxListLimit) {
        limit = kMaxListLimit;
    }
    std::vector<std::string> names;
    names.reserve(points_.size());
    for (const auto &kv : points_) {
        if (kv.first.compare(0, request.prefix.size(), request.prefix) == 0) {
            names.push_back(kv.first);
        }
    }
    /* 按点名字节序升序；cursor 非空时从严格大于 cursor 的第一个点继续。 */
    std::sort(names.begin(), names.end(), BytewiseNameLess());
    size_t start = 0;
    if (!request.cursor.empty()) {
        while (start < names.size() &&
               !BytewiseNameLess()(request.cursor, names[start])) {
            ++start;
        }
    }
    size_t end = start + limit;
    if (end > names.size()) {
        end = names.size();
    }
    resp.points.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        auto it = points_.find(names[i]);
        if (it != points_.end()) {
            PointInfo info;
            info.name = it->second.def.name;
            info.id = it->second.def.id;
            info.partition = it->second.def.partition;
            info.type = it->second.def.type;
            info.access = it->second.def.access;
            resp.points.push_back(std::move(info));
        }
    }
    if (end < names.size() && end > start) {
        resp.next_cursor = names[end - 1];
    }
    return resp;
}

bool FakeRuntime::AppendCatalog(const std::vector<PointDef> &defs,
                                std::string *error) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!prepared_) {
        SetError(error, "fake runtime not prepared");
        return false;
    }
    if (defs.empty()) {
        return true;
    }
    if (!ValidateDefsLocked(defs, config_.max_points, true, error)) {
        return false;
    }
    const int64_t now_ns = RealtimeNs();
    for (const auto &d : defs) {
        Entry e;
        e.def = d;
        e.value = DefaultValueFor(d.type);
        e.quality = INDURTDB_QUALITY_GOOD;
        e.timestamp_ns = now_ns;
        e.source_ts_ns = 0;
        if (started_ && d.has_initial) {
            /* 运行期追加：立即应用初值（不触发变更通知，与真实实现一致）。 */
            e.value = d.initial_value;
            e.quality = INDURTDB_QUALITY_MAKE(d.initial_quality, 0);
        } else if (!started_) {
            new_ids_.insert(d.id);
        }
        points_.emplace(d.name, std::move(e));
        catalog_.push_back(d);
    }
    return true;
}

void FakeRuntime::SetChangeSink(ChangeSink *sink) {
    std::lock_guard<std::mutex> lock(mu_);
    sink_ = sink;
}

bool FakeRuntime::Stop(StopMode mode, std::string *error) {
    (void)error;
    std::lock_guard<std::mutex> lock(mu_);
    last_stop_mode_ = mode;
    has_stop_ = true;
    lifecycle_.push_back("Stop");
    /* Stop 清空运行态与点位数据（kPreserve/kDestroy 仅记录模式，由上层真实
     * 实现决定是否保留持久化状态）。 */
    points_.clear();
    catalog_.clear();
    new_ids_.clear();
    sink_ = nullptr;
    prepared_ = false;
    started_ = false;
    return true;
}

}  // namespace host
}  // namespace rtdbd
