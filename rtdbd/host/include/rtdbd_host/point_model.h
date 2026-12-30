/**
 * @file point_model.h
 * @brief rtdbd_host 点模型（纯 C++17）：类型/权限/值/元数据/定义与值校验。
 *
 * 类型与权限的数值与 InduRTDB 公共头 `INDURTDB_TYPE_*` / `INDURTDB_ACCESS_*`
 * 逐项一致，由 static_assert 编译期锁定，避免跨模块转换漂移。
 */
#ifndef RTDBD_HOST_POINT_MODEL_H
#define RTDBD_HOST_POINT_MODEL_H

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>

#include <indurtdb/indurtdb.h>

namespace rtdbd {
namespace host {

enum class PointType : uint8_t {
    Bool = 0,
    Int32 = 1,
    Double = 2,
    String = 3,
    Int64 = 4,
    UInt32 = 5,
    Float = 6,
};

static_assert(static_cast<uint8_t>(PointType::Bool) == INDURTDB_TYPE_BOOL,
              "PointType::Bool must match INDURTDB_TYPE_BOOL");
static_assert(static_cast<uint8_t>(PointType::Int32) == INDURTDB_TYPE_INT32,
              "PointType::Int32 must match INDURTDB_TYPE_INT32");
static_assert(static_cast<uint8_t>(PointType::Double) == INDURTDB_TYPE_DOUBLE,
              "PointType::Double must match INDURTDB_TYPE_DOUBLE");
static_assert(static_cast<uint8_t>(PointType::String) == INDURTDB_TYPE_STRING,
              "PointType::String must match INDURTDB_TYPE_STRING");
static_assert(static_cast<uint8_t>(PointType::Int64) == INDURTDB_TYPE_INT64,
              "PointType::Int64 must match INDURTDB_TYPE_INT64");
static_assert(static_cast<uint8_t>(PointType::UInt32) == INDURTDB_TYPE_UINT32,
              "PointType::UInt32 must match INDURTDB_TYPE_UINT32");
static_assert(static_cast<uint8_t>(PointType::Float) == INDURTDB_TYPE_FLOAT,
              "PointType::Float must match INDURTDB_TYPE_FLOAT");

enum class PointAccess : uint8_t {
    ReadOnly = 1,
    ReadWrite = 3,
};

static_assert(static_cast<uint8_t>(PointAccess::ReadOnly) == INDURTDB_ACCESS_READ_ONLY,
              "PointAccess::ReadOnly must match INDURTDB_ACCESS_READ_ONLY");
static_assert(static_cast<uint8_t>(PointAccess::ReadWrite) == INDURTDB_ACCESS_READ_WRITE,
              "PointAccess::ReadWrite must match INDURTDB_ACCESS_READ_WRITE");

inline constexpr size_t kMaxStringBytes = 31;
inline constexpr size_t kMaxPointNameBytes = 63;

/** 类型化点位值（不依赖 JSON/库内部布局；整型分别独立存放避免经 double 失真）。 */
struct PointValue {
    PointType type = PointType::Int32;
    bool bool_value = false;
    int32_t i32_value = 0;
    uint32_t u32_value = 0;
    int64_t i64_value = 0;
    float f32_value = 0.0f;
    double f64_value = 0.0;
    std::string str_value;

    static PointValue MakeBool(bool v) {
        PointValue p;
        p.type = PointType::Bool;
        p.bool_value = v;
        return p;
    }
    static PointValue MakeInt32(int32_t v) {
        PointValue p;
        p.type = PointType::Int32;
        p.i32_value = v;
        return p;
    }
    static PointValue MakeUInt32(uint32_t v) {
        PointValue p;
        p.type = PointType::UInt32;
        p.u32_value = v;
        return p;
    }
    static PointValue MakeInt64(int64_t v) {
        PointValue p;
        p.type = PointType::Int64;
        p.i64_value = v;
        return p;
    }
    static PointValue MakeFloat(float v) {
        PointValue p;
        p.type = PointType::Float;
        p.f32_value = v;
        return p;
    }
    static PointValue MakeDouble(double v) {
        PointValue p;
        p.type = PointType::Double;
        p.f64_value = v;
        return p;
    }
    static PointValue MakeString(const std::string &v) {
        PointValue p;
        p.type = PointType::String;
        p.str_value = v;
        return p;
    }

    bool operator==(const PointValue &other) const {
        if (type != other.type) {
            return false;
        }
        switch (type) {
            case PointType::Bool: return bool_value == other.bool_value;
            case PointType::Int32: return i32_value == other.i32_value;
            case PointType::UInt32: return u32_value == other.u32_value;
            case PointType::Int64: return i64_value == other.i64_value;
            case PointType::Float: return f32_value == other.f32_value;
            case PointType::Double: return f64_value == other.f64_value;
            case PointType::String: return str_value == other.str_value;
        }
        return false;
    }
    bool operator!=(const PointValue &other) const { return !(*this == other); }
};

/** 校验 UTF-8 编码合法性（RFC 3629，拒绝过长编码/代理区/越界码点）。 */
inline bool IsValidUtf8(const std::string &text) {
    const unsigned char *s = reinterpret_cast<const unsigned char *>(text.data());
    const size_t n = text.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = s[i];
        if (c <= 0x7F) {
            ++i;
            continue;
        }
        size_t need = 0;
        uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            cp = c & 0x07;
        } else {
            return false; /* 0x80..0xC1 / 0xF5..0xFF 非法起始字节 */
        }
        if (i + need >= n) {
            return false; /* 剩余字节不足 */
        }
        for (size_t k = 1; k <= need; ++k) {
            const unsigned char cc = s[i + k];
            if ((cc & 0xC0) != 0x80) {
                return false;
            }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (need == 2 && cp < 0x800) return false;
        if (need == 3 && cp < 0x10000) return false;
        if (cp >= 0xD800 && cp <= 0xDFFF) return false; /* 代理区 */
        if (cp > 0x10FFFF) return false;
        i += need + 1;
    }
    return true;
}

/** 校验值是否满足类型约束：string <=31B 且合法 UTF-8；float/double 有限。 */
inline bool ValidatePointValue(const PointValue &value, std::string *reason) {
    auto fail = [&](const char *why) {
        if (reason) {
            *reason = why;
        }
        return false;
    };
    switch (value.type) {
        case PointType::Bool:
        case PointType::Int32:
        case PointType::UInt32:
        case PointType::Int64:
            return true;
        case PointType::Float:
            if (!std::isfinite(value.f32_value)) {
                return fail("float value is NaN or Inf");
            }
            return true;
        case PointType::Double:
            if (!std::isfinite(value.f64_value)) {
                return fail("double value is NaN or Inf");
            }
            return true;
        case PointType::String:
            if (value.str_value.size() > kMaxStringBytes) {
                return fail("string longer than 31 bytes");
            }
            if (!IsValidUtf8(value.str_value)) {
                return fail("string is not valid UTF-8");
            }
            return true;
    }
    return fail("unknown point type");
}

/** 点名格式校验：非空、<=63 字节、合法 UTF-8、无内嵌 NUL。 */
inline bool IsValidPointName(const std::string &name) {
    if (name.empty() || name.size() > kMaxPointNameBytes) {
        return false;
    }
    if (name.find('\0') != std::string::npos) {
        return false;
    }
    return IsValidUtf8(name);
}

/** 点位元数据参数（flags 语义与 INDURTDB_META_FLAG_* 一致）。 */
struct PointMeta {
    double eur_min = 0.0;
    double eur_max = 0.0;
    float deadband = 0.0f;
    uint32_t flags = 0;
    uint32_t timeout_ms = 0; /* 仅 flags 含 TIMEOUT 时有效（须 >0） */
};

/** 点位定义（目录条目 + 可选元数据/启动初值）。 */
struct PointDef {
    std::string name;
    uint32_t id = 0;
    uint32_t partition = 0;
    PointType type = PointType::Int32;
    PointAccess access = PointAccess::ReadOnly;
    bool has_meta = false;
    PointMeta meta;
    bool has_initial = false;
    PointValue initial_value;
    uint8_t initial_quality = 0;
};

}  // namespace host
}  // namespace rtdbd

#endif  // RTDBD_HOST_POINT_MODEL_H
