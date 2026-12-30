/**
 * @file indurtdb.h
 * @brief InduRTDB 纯 C 公共 API（单例风格）
 * @version 3.3.0
 * @date 2026-07-15
 * @copyright MIT License
 */

#ifndef INDURTDB_INDURTDB_H_
#define INDURTDB_INDURTDB_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==== v3.7 主题B B5：v1 全局 API 弃用标记 ====
 *
 * v1 `indurtdb_*` 全局函数是"默认实例（g_default）"的薄封装，与 v2
 * `indurtdb_h_*` 句柄 API 签名同构。v3.7 起正式标注弃用：
 *   - 新代码请用 `indurtdb_h_*`（配合 `indurtdb_h_open()` 取得句柄）；
 *   - v1 在 v4.0 之前**仍然受支持且行为不变**，仅产生编译期告警；
 *   - 真正删除推迟到 v4.0。
 *
 * 纯函数（无实例语义、无 v2 对应者）**不标注**弃用，例如
 * `indurtdb_value_to_double` / `indurtdb_validate_point_meta` /
 * `indurtdb_quality_to_status_code` / `indurtdb_get_last_error`。
 *
 * 若确需继续使用 v1 且不想看到告警，可定义 `INDURTDB_NO_DEPRECATE_WARN`
 * （测试套件即如此，以便保留对 v1 的回归覆盖）。 */
#if defined(INDURTDB_NO_DEPRECATE_WARN)
#  define INDURTDB_DEPRECATED
#elif defined(__GNUC__) || defined(__clang__)
#  define INDURTDB_DEPRECATED __attribute__((deprecated))
#else
#  define INDURTDB_DEPRECATED
#endif

/* ==== 版本 (须与 VERSION 文件、CMake project(VERSION) 一致) ==== */
#define INDURTDB_VERSION_MAJOR 3
#define INDURTDB_VERSION_MINOR 12
#define INDURTDB_VERSION_PATCH 1
#define INDURTDB_VERSION_STRING "3.12.1"

/* ==== 点位类型/质量/权限常量 (与 v2.x 枚举值一致) ==== */
#define INDURTDB_TYPE_BOOL     0
#define INDURTDB_TYPE_INT32    1
#define INDURTDB_TYPE_DOUBLE   2
#define INDURTDB_TYPE_STRING   3
/* v3.4 T6 类型扩展：复用 value union 已有 32B，布局不变 */
#define INDURTDB_TYPE_INT64    4
#define INDURTDB_TYPE_UINT32   5
#define INDURTDB_TYPE_FLOAT    6

#define INDURTDB_QUALITY_GOOD        0
#define INDURTDB_QUALITY_BAD         1
#define INDURTDB_QUALITY_TIMEOUT     2
#define INDURTDB_QUALITY_SUBSTITUTED 3

/* 注：access 为「描述性元数据」（点位静态属性标记）。库与 rtdbd 写路径
 * 均不据此强制访问控制 —— 真正的写管控由 rtdbd 的 SO_PEERCRED + UID 策略
 * （deny by default）承担。请勿将 access 当作安全边界。 */
#define INDURTDB_ACCESS_READ_ONLY   1
#define INDURTDB_ACCESS_READ_WRITE  3

/* ==== 点位数据 (128 字节, 与 v2.x PointData 布局逐字节一致) ==== */
typedef struct {
    union {
        bool    b;
        int32_t i;
        int64_t i64;
        uint32_t u32;
        float   f;
        double  d;
        char    str[32];
    } value;
    uint64_t timestamp_ns;
    uint8_t  type;      /* INDURTDB_TYPE_*    */
    uint8_t  quality;   /* INDURTDB_QUALITY_* */
    uint16_t unit;
    uint8_t  access;    /* INDURTDB_ACCESS_*  */
    char     name[64];              /* 45–108  */
    uint8_t  padding[3];            /* 109–111: 保持 8B 对齐前导 */
    uint64_t source_timestamp_ns;   /* 112–119: 采集时刻(SourceTimestamp)，0=未提供 */
    uint32_t partition;             /* 120–123: 分区/命名空间 id（v3.9），0=默认分区 */
    uint8_t  reserved[4];           /* 124–127: 保留（须为 0） */
} __attribute__((packed, aligned(128))) indurtdb_point_t;

/* ---- 元数据 (v3.4 新增, 每点 32B, 冷数据, 按 point_id O(1) 索引) ----
 * 仅存储参数, 不参与热路径读写, 也不上送执行。 */
typedef struct {
    double   eur_min;     /* 0–7   : 工程量程下限 */
    double   eur_max;     /* 8–15  : 工程量程上限 */
    float    deadband;    /* 16–19 : 变化阈值（只存参数） */
    uint32_t flags;       /* 20–23 : 是否启用量程 / 死区 / 超时（bit0=eur, bit1=deadband, bit2=deadband_pct, bit3=timeout） */
    uint8_t  reserved[8]; /* 24–31 : bit3=timeout 时 reserved[0..3] 存 timeout_ms (LE)，reserved[4..7] 必须为 0 */
} __attribute__((packed, aligned(32))) indurtdb_meta_t;

/* 元数据 flags 位定义（v3.7 主题A：死区/RBE + EURange 生效；v3.10：per-point 超时）
 * 仅新增位，结构体布局不变（仍 32B）。 */
#define INDURTDB_META_FLAG_EUR          (1u << 0)  /* 启用量程检查（EURange → 量程位） */
#define INDURTDB_META_FLAG_DEADBAND     (1u << 1)  /* 启用绝对死区 */
#define INDURTDB_META_FLAG_DEADBAND_PCT (1u << 2)  /* 死区为百分比模式（相对 eur 量程） */
#define INDURTDB_META_FLAG_TIMEOUT      (1u << 3)  /* 启用每点位超时（reserved[0..3] 存 timeout_ms） */

/* ---- 质量位（quality）分层布局 ----
 *   bit 0–3 : 基础质量码（16 种，现有 0–3 取值不变）
 *   bit 4–5 : 量程位（无 / Low / High / Constant）
 *   bit 6–7 : 预留（须为 0）
 *
 * 「值是否可用」只看基础码；量程位是与可用性正交的附加信息。
 */
#define INDURTDB_QUALITY_UNCERTAIN        4
#define INDURTDB_QUALITY_NOT_INITIALIZED  5
#define INDURTDB_QUALITY_OUT_OF_SERVICE   6
#define INDURTDB_QUALITY_COMM_FAILURE     7
#define INDURTDB_QUALITY_SENSOR_FAILURE   8
#define INDURTDB_QUALITY_LAST_KNOWN       9
#define INDURTDB_QUALITY_CONFIG_ERROR     10

#define INDURTDB_LIMIT_NONE     0u
#define INDURTDB_LIMIT_LOW      1u
#define INDURTDB_LIMIT_HIGH     2u
#define INDURTDB_LIMIT_CONSTANT 3u

#define INDURTDB_QUALITY_BASE(q)  ((uint8_t)((q) & 0x0Fu))
#define INDURTDB_QUALITY_LIMIT(q) ((uint8_t)(((q) >> 4) & 0x03u))
#define INDURTDB_QUALITY_MAKE(base, limit) \
        ((uint8_t)(((base) & 0x0Fu) | (((limit) & 0x03u) << 4)))

/* ==== v3.4 T6: 质量语义与 OPC UA 映射（纯函数，无状态） ====
 * 将分层质量码映射为 OPC UA StatusCode（供北向上送）。
 * - base 码决定 severity(bit30-31) + 子状态(code, bit0-15)；
 * - limit 位映射到 StatusCode 的保留位(bit28-29)——远离 severity(bit30-31)，且避开
 *   OPC UA 已定义位(bit24 StructureChanged / bit25 SemanticsChanged)，不污染 severity 与 code；
 * - 双向可逆（见 indurtdb.c 映射表），未知 StatusCode 回退为 BAD。 */
uint32_t indurtdb_quality_to_status_code(uint8_t quality);
uint8_t  indurtdb_status_code_to_quality(uint32_t status_code);
/* 「值是否可用」只看基础码（量程位是与可用性正交的附加信息） */
bool     indurtdb_quality_is_usable(uint8_t quality);

/* ==== v3.7 主题A：语义纯函数（无状态，可单测，不触共享内存） ==== */
/* 点位值 → double 归一化（供死区/RBE 与 EURange 比较；string 不适用，调用方应仅对数值类型使用）。
 * rtdbd 写权威复用此函数，避免各类型 memcpy 重复。 */
double  indurtdb_value_to_double(uint8_t type, const void* value_bits);
/* EURange 量程位：eur 未启用返回 NONE；value<eur_min→LOW，>eur_max→HIGH，区间内（含边界）→NONE。 */
uint8_t indurtdb_eurange_limit(bool eur_enabled, double eur_min, double eur_max, double value);
/* 死区是否越过：abs_mode=绝对阈值；否则(百分比)阈值=deadband%*(eur_max-eur_min)。
 * 严格大于阈值才触发（等号不触发）；百分比模式 eur_max==eur_min 时不触发（除零保护）。 */
bool    indurtdb_deadband_exceeded(bool abs_mode, double deadband,
                                   double eur_min, double eur_max,
                                   double last, double cur);

/* ==== 错误码 (v3.4 起新增接口返回语义化负值) ====
 * 既有接口仍返回 -1（= INDURTDB_ERR_ARG 语义），新增接口使用下列码，
 * 便于调用方区分"参数错 / 没找到 / 空间满 / 未初始化 / 忙"。
 * 向前兼容：旧代码只判 < 0 或 != 0 的行为完全不变。 */
#define INDURTDB_OK          0
#define INDURTDB_ERR_ARG     (-1)   /* 参数非法（空指针、空名、越界 id） */
#define INDURTDB_ERR_NOT_FOUND (-2) /* 按名未找到点位 */
#define INDURTDB_ERR_FULL    (-3)   /* 索引/表已满，无法注册 */
#define INDURTDB_ERR_NOT_INIT (-4)  /* 未初始化 */
#define INDURTDB_ERR_BUSY    (-5)   /* 并发写冲突，重试耗尽 */
#define INDURTDB_ERR_READ_ONLY (-6) /* SRS §4.3：只读点位禁止写入 */

/* ==== 订阅回调 ==== */
typedef void (*indurtdb_callback_t)(uint32_t id,
    const indurtdb_point_t* data, void* user_data);

/* ==== 生命周期 ==== */
int  INDURTDB_DEPRECATED indurtdb_initialize(const char* instance_id,
                         uint32_t max_points, uint32_t max_subscribers);
/* 关闭并释放实例。owner 关闭时会 shm_unlink 该实例段（POSIX 语义）。 */
void INDURTDB_DEPRECATED indurtdb_shutdown(void);

/* v3.7 主题B B3：脱离实例但**保留共享内存段**（不 shm_unlink）。
 * 供 fail-fast 退出等「放弃接管但必须保留数据」的场景：段内已有点位与值
 * 不会因本次退出而销毁，下一次启动仍可 attach 并由运维修正问题。
 * 与 indurtdb_shutdown 的区别仅在是否 unlink；两者都会 unmap 并复位句柄。 */
void INDURTDB_DEPRECATED indurtdb_detach(void);
bool INDURTDB_DEPRECATED indurtdb_is_initialized(void);

/* ==== 单点写 ==== */
int INDURTDB_DEPRECATED indurtdb_write_bool(uint32_t id, bool value);
int INDURTDB_DEPRECATED indurtdb_write_int32(uint32_t id, int32_t value);
int INDURTDB_DEPRECATED indurtdb_write_double(uint32_t id, double value);
int INDURTDB_DEPRECATED indurtdb_write_string(uint32_t id, const char* value);

/* ==== 单点写（携带采集时刻 SourceTimestamp） ====
 * source_ts_ns 为数据在现场被采集的时刻；传 0 表示"未提供"，
 * 此时点位语义退化为仅使用入库时刻 timestamp_ns（旧行为不变）。
 */
int INDURTDB_DEPRECATED indurtdb_write_bool_ts(uint32_t id, bool value, uint64_t source_ts_ns);
int INDURTDB_DEPRECATED indurtdb_write_int32_ts(uint32_t id, int32_t value, uint64_t source_ts_ns);
int INDURTDB_DEPRECATED indurtdb_write_double_ts(uint32_t id, double value, uint64_t source_ts_ns);
int INDURTDB_DEPRECATED indurtdb_write_string_ts(uint32_t id, const char* value, uint64_t source_ts_ns);

/* v3.7 主题A：质量感知写入口（写权威 rtdbd 使用）。value 按 type 解释（与 indurtdb_value_to_double 一致）。
 * 一次性写入值 + 调用方计算好的 quality（含 EURange 量程位）。默认 indurtdb_write_* 不变（仍 GOOD）。 */
int INDURTDB_DEPRECATED indurtdb_write_quality_ts(uint32_t id, uint8_t type, const void* value,
                              uint64_t source_ts_ns, uint8_t quality);

/* ==== 质量标记 ====
 * 用于显式设置点位质量（如与控制面失联时标记 COMM_FAILURE）。
 * 取值见 INDURTDB_QUALITY_* 与 INDURTDB_QUALITY_MAKE()。
 */
int INDURTDB_DEPRECATED indurtdb_set_quality(uint32_t id, uint8_t quality);

/* ==== 单点读 ==== */
int INDURTDB_DEPRECATED indurtdb_read_bool(uint32_t id, bool* value);
int INDURTDB_DEPRECATED indurtdb_read_int32(uint32_t id, int32_t* value);
int INDURTDB_DEPRECATED indurtdb_read_double(uint32_t id, double* value);
int INDURTDB_DEPRECATED indurtdb_read_string(uint32_t id, char* buffer, size_t buffer_size);
int INDURTDB_DEPRECATED indurtdb_read_point(uint32_t id, indurtdb_point_t* point_data);

/* ==== v3.4 T6: 类型扩展（int64 / uint32 / float，复用 value union 32B，布局不变） ==== */
int INDURTDB_DEPRECATED indurtdb_write_int64(uint32_t id, int64_t value);
int INDURTDB_DEPRECATED indurtdb_write_uint32(uint32_t id, uint32_t value);
int INDURTDB_DEPRECATED indurtdb_write_float(uint32_t id, float value);
int INDURTDB_DEPRECATED indurtdb_read_int64(uint32_t id, int64_t* value);
int INDURTDB_DEPRECATED indurtdb_read_uint32(uint32_t id, uint32_t* value);
int INDURTDB_DEPRECATED indurtdb_read_float(uint32_t id, float* value);
int INDURTDB_DEPRECATED indurtdb_write_int64_ts(uint32_t id, int64_t value, uint64_t source_ts_ns);
int INDURTDB_DEPRECATED indurtdb_write_uint32_ts(uint32_t id, uint32_t value, uint64_t source_ts_ns);
int INDURTDB_DEPRECATED indurtdb_write_float_ts(uint32_t id, float value, uint64_t source_ts_ns);
/** 单拷贝快速读取点位数据 (seqlock 保护, 拷贝到线程本地缓冲后返回其指针).
 * 返回的指针在下一次 indurtdb_peek() 调用时被覆盖 (同线程).
 * 如需长期持有数据, 请用 indurtdb_read_point() 拷贝到自管理的缓冲区. */
const indurtdb_point_t* INDURTDB_DEPRECATED indurtdb_peek(uint32_t id);

/* ==== 批量 (返回实际处理点数, 负值=参数错误) ==== */
int INDURTDB_DEPRECATED indurtdb_read_range(uint32_t start_id, uint16_t count,
                        indurtdb_point_t* out_buf, uint16_t out_cap);
int INDURTDB_DEPRECATED indurtdb_write_range_bool(uint32_t start_id, const bool* values, uint16_t count);
int INDURTDB_DEPRECATED indurtdb_write_range_int32(uint32_t start_id, const int32_t* values, uint16_t count);
int INDURTDB_DEPRECATED indurtdb_write_range_double(uint32_t start_id, const double* values, uint16_t count);

/* ==== 订阅 ==== */
int INDURTDB_DEPRECATED indurtdb_subscribe(uint32_t id, indurtdb_callback_t cb, void* user_data);
int INDURTDB_DEPRECATED indurtdb_unsubscribe(uint32_t id);

/* ==== 配置/心跳 ==== */
int  INDURTDB_DEPRECATED indurtdb_load_config(const char* config_path);
void INDURTDB_DEPRECATED indurtdb_update_heartbeat(void);

/* ==== 校验/统计/错误 ==== */
int INDURTDB_DEPRECATED indurtdb_validate_id(uint32_t id);

/* v3.4: 按点位名查找 id（共享内存内 name→id 索引，全局一致）。
 * 成功返回 INDURTDB_OK(0) 并写 *out_id；未找到返回 INDURTDB_ERR_NOT_FOUND；
 * 参数非法 INDURTDB_ERR_ARG；并发冲突重试耗尽 INDURTDB_ERR_BUSY。
 * 点位名须先经 indurtdb_load_config() 注册（或由 rtdbd 注册，T9）。 */
int INDURTDB_DEPRECATED indurtdb_find_by_name(const char* name, uint32_t* out_id);

/* v3.4 T3: 读写点位元数据 (每点 32B: eur_min/max/deadband/flags)。
 * 冷数据, 按 id O(1) 索引, 不进入读写热路径, 也不上送执行。
 * set 成功返回 INDURTDB_OK(0); 越界 id / 空指针返回 INDURTDB_ERR_ARG;
 * 未初始化 INDURTDB_ERR_NOT_INIT; 并发写冲突重试耗尽 INDURTDB_ERR_BUSY。
 * 读/写前须确保 id 对应的点已存在 (注册), 否则数据无意义。 */
int INDURTDB_DEPRECATED indurtdb_get_meta(uint32_t id, indurtdb_meta_t* meta);
int INDURTDB_DEPRECATED indurtdb_set_meta(uint32_t id, const indurtdb_meta_t* meta);
int INDURTDB_DEPRECATED indurtdb_create_point(uint32_t id, const char* name, int type, int access);
int INDURTDB_DEPRECATED indurtdb_delete_point(uint32_t id);
int INDURTDB_DEPRECATED indurtdb_rename_point(uint32_t id, const char* name);
int  INDURTDB_DEPRECATED indurtdb_check_timeouts(uint64_t timeout_ns);
uint64_t INDURTDB_DEPRECATED indurtdb_get_write_count(void);
uint64_t INDURTDB_DEPRECATED indurtdb_get_timeout_count(void);
uint64_t INDURTDB_DEPRECATED indurtdb_get_scan_skipped(void);  /* v3.4 T7: 被超时扫描跳过的点数（可观测） */
const char* indurtdb_get_last_error(void);

/* ==== API v2: 句柄化 (v3.4 新增) ====
 * 去单例化: 同一进程可同时持有多个实例 (indurtdb_t* 不透明句柄),
 * 各自读写互不干扰。v1 的全局函数保留为默认句柄的薄封装 (见下), 不破既有调用方。
 *
 * 命名: v2 一律加 `_h_` 前缀 (C 无重载); 与内部 `irt_` 前缀不冲突。 */
typedef struct indurtdb indurtdb_t;   /* 不透明句柄, 定义见库实现 */

typedef struct {
    uint32_t max_points;        /* 必填 > 0 */
    uint32_t max_subscribers;   /* 0 表示不订阅 */
} indurtdb_cfg_t;

/* 打开/创建一个实例。成功返回 0 并把实例写入 *out;
 * 参数非法 INDURTDB_ERR_ARG; 实例槽位耗尽 INDURTDB_ERR_FULL。
 * 同 instance_id 跨进程仍共享同一段 (与 v1 行为一致)。
 * attach 既有段时请求 max_points 与 max_subscribers 必须均与段内记录严格相等，
 * 否则 fail-closed 返回 INDURTDB_ERR_ARG 并保留既有段（不按小尺寸重映射、不隐藏旧点）。 */
int indurtdb_h_open(indurtdb_t** out, const char* instance_id,
                    const indurtdb_cfg_t* cfg);
/* 关闭实例 (进程本地 detach; owner 进程负责 shm_unlink)。
 * 对同一句柄多次调用安全 (幂等)。 */
void indurtdb_h_close(indurtdb_t* h);
/* v3.12.1（issue #42）：脱离实例但保留共享内存段（不 shm_unlink）。
 * owner 调用时清零 header.owner_pid 并置 IRT_HDR_FLAG_DETACHED（CRC 重封），
 * 后续 attach 可重新接管所有权并清标记；非 owner 调用（含 fork 后子进程）
 * 等价于 close，不改写段头。
 * 句柄释放，对同一句柄再次调用安全（幂等）。
 * 并发约束：detach 与后续 attach 须由调用方串行（旧句柄释放后新进程再 attach），
 * 不支持无协调的并发接管。 */
void indurtdb_h_detach(indurtdb_t* h);
bool indurtdb_h_is_initialized(const indurtdb_t* h);

int indurtdb_h_write_bool(indurtdb_t* h, uint32_t id, bool value);
int indurtdb_h_write_int32(indurtdb_t* h, uint32_t id, int32_t value);
int indurtdb_h_write_double(indurtdb_t* h, uint32_t id, double value);
int indurtdb_h_write_string(indurtdb_t* h, uint32_t id, const char* value);
int indurtdb_h_write_bool_ts(indurtdb_t* h, uint32_t id, bool value, uint64_t source_ts_ns);
int indurtdb_h_write_int32_ts(indurtdb_t* h, uint32_t id, int32_t value, uint64_t source_ts_ns);
int indurtdb_h_write_double_ts(indurtdb_t* h, uint32_t id, double value, uint64_t source_ts_ns);
int indurtdb_h_write_string_ts(indurtdb_t* h, uint32_t id, const char* value, uint64_t source_ts_ns);

/* v3.7 主题A：质量感知写入口（写权威 rtdbd 使用），句柄化版本 */
int indurtdb_h_write_quality_ts(indurtdb_t* h, uint32_t id, uint8_t type, const void* value,
                                uint64_t source_ts_ns, uint8_t quality);

int indurtdb_h_read_bool(indurtdb_t* h, uint32_t id, bool* value);
int indurtdb_h_read_int32(indurtdb_t* h, uint32_t id, int32_t* value);
int indurtdb_h_read_double(indurtdb_t* h, uint32_t id, double* value);
int indurtdb_h_read_string(indurtdb_t* h, uint32_t id, char* buffer, size_t buffer_size);
int indurtdb_h_read_point(indurtdb_t* h, uint32_t id, indurtdb_point_t* point_data);
const indurtdb_point_t* indurtdb_h_peek(indurtdb_t* h, uint32_t id);
int indurtdb_h_read_range(indurtdb_t* h, uint32_t start_id, uint16_t count,
                          indurtdb_point_t* out_buf, uint16_t out_cap);
int indurtdb_h_write_range_bool(indurtdb_t* h, uint32_t start_id, const bool* values, uint16_t count);
int indurtdb_h_write_range_int32(indurtdb_t* h, uint32_t start_id, const int32_t* values, uint16_t count);
int indurtdb_h_write_range_double(indurtdb_t* h, uint32_t start_id, const double* values, uint16_t count);

/* v3.4 T6: 类型扩展（int64 / uint32 / float，复用 value union 32B，布局不变） */
int indurtdb_h_write_int64(indurtdb_t* h, uint32_t id, int64_t value);
int indurtdb_h_write_uint32(indurtdb_t* h, uint32_t id, uint32_t value);
int indurtdb_h_write_float(indurtdb_t* h, uint32_t id, float value);
int indurtdb_h_read_int64(indurtdb_t* h, uint32_t id, int64_t* value);
int indurtdb_h_read_uint32(indurtdb_t* h, uint32_t id, uint32_t* value);
int indurtdb_h_read_float(indurtdb_t* h, uint32_t id, float* value);
int indurtdb_h_write_int64_ts(indurtdb_t* h, uint32_t id, int64_t value, uint64_t source_ts_ns);
int indurtdb_h_write_uint32_ts(indurtdb_t* h, uint32_t id, uint32_t value, uint64_t source_ts_ns);
int indurtdb_h_write_float_ts(indurtdb_t* h, uint32_t id, float value, uint64_t source_ts_ns);

int indurtdb_h_subscribe(indurtdb_t* h, uint32_t id, indurtdb_callback_t cb, void* user_data);
int indurtdb_h_unsubscribe(indurtdb_t* h, uint32_t id);
int indurtdb_h_load_config(indurtdb_t* h, const char* config_path);
int indurtdb_h_set_quality(indurtdb_t* h, uint32_t id, uint8_t quality);
void indurtdb_h_update_heartbeat(indurtdb_t* h);

int indurtdb_h_find_by_name(indurtdb_t* h, const char* name, uint32_t* out_id);
int indurtdb_h_get_meta(indurtdb_t* h, uint32_t id, indurtdb_meta_t* meta);
int indurtdb_h_set_meta(indurtdb_t* h, uint32_t id, const indurtdb_meta_t* meta);

/* v3.6 管控写通道：点位 CRUD（运行时注册表增删改名；须配合 rtdbd 的 uid 鉴权使用）。
 * create: 在空闲槽(id 对应点位 name[0]=='\0')注册；同名已存在(指其他 id)返回 ERR_ARG；
 *         同 id 已注册返回 ERR_FULL（非幂等更新）。索引插入失败(BUSY/FULL)会回滚注册。
 * delete: 清空 name[0] 并注销 name→id 索引；点位不存在返回 ERR_NOT_FOUND。
 * rename: 改 name 并同步索引（原子）；点位不存在返回 ERR_NOT_FOUND；同名(同 id)为幂等 no-op。
 * 返回 INDURTDB_OK / INDURTDB_ERR_ARG / INDURTDB_ERR_NOT_FOUND / INDURTDB_ERR_FULL / INDURTDB_ERR_BUSY。
 *
 * v3.9：名称域以 (partition, name) 为唯一键。下面四个旧签名函数**按句柄默认分区**
 * （初值 0，见 indurtdb_h_set_partition）在对应分区内操作，行为在默认分区 0 下与 v3.8 逐位等价。 */
int indurtdb_h_create_point(indurtdb_t* h, uint32_t id, const char* name, int type, int access);
int indurtdb_h_delete_point(indurtdb_t* h, uint32_t id);
int indurtdb_h_rename_point(indurtdb_t* h, uint32_t id, const char* name);

/* ==== v3.9：分区（partition）重载族 + 句柄默认分区 ====
 *
 * 分区语义（方案 §1–§3，裁定 Q1=A / Q4+Q5 / Q7 / Q8 / Q9）：
 *   - 分区限定的是**名字**：点位名在 (partition, name) 上唯一；同名可跨分区共存。
 *   - point_id 仍**全局唯一且稠密**：分区不改变 id 空间，不做数据重分区。
 *   - 默认分区为 0；`indurtdb_h_set_partition` 只改**本句柄**后续非显式调用的默认值
 *     （显式传入的 partition 形参始终优先）。
 *   - 分区在创建时固定、**不可移动**：rename/delete 若传入与点位不同的 partition
 *     返回 INDURTDB_ERR_NOT_FOUND（跨分区迁移只能 delete + create）。
 *   - **分区不是安全边界**（Q7）：它只解决命名冲突/组织问题；管控写鉴权仍由 rtdbd 的
 *     UID 策略承担。不要用分区做访问隔离。
 *
 * 无分区表（Q8）：任意 uint32 值均合法，不校验存在性。 */

/* 设置本句柄的默认分区（影响上面 4 个旧签名函数的名称域调用；显式形参始终优先）。
 * 复位为 0 即调用 indurtdb_h_set_partition(h, 0)。成功返回 INDURTDB_OK；
 * 句柄未初始化/为空返回 INDURTDB_ERR_NOT_INIT。 */
int indurtdb_h_set_partition(indurtdb_t* h, uint32_t partition);

/* 显式分区版的名称域 CRUD：语义与上方旧签名函数相同，但在给定 partition 内操作。
 * create_point_in: 校验同 create_point（空名/类型/access/id 越界 → ERR_ARG），
 *   并以 (partition, name) 做重名检查；点位的 partition 字段被置为 partition。
 *   槽已占用返回 ERR_FULL；索引插入失败会回滚名字注册。
 * rename_point_in: 在 partition 内改名；点位不存在，或其 partition != 形参，
 *   返回 INDURTDB_ERR_NOT_FOUND（分区不可移动）；同名(同 id)为幂等 no-op。
 * delete_point_in: 仅当点位 partition == 形参时删除，否则 INDURTDB_ERR_NOT_FOUND。
 * find_by_name_in: 按 (partition, name) 查找；未找到 ERR_NOT_FOUND，参数非法 ERR_ARG，
 *   并发冲突重试耗尽 ERR_BUSY。 */
int indurtdb_h_find_by_name_in(indurtdb_t* h, uint32_t partition, const char* name, uint32_t* out_id);
int indurtdb_h_create_point_in(indurtdb_t* h, uint32_t partition, uint32_t id, const char* name, int type, int access);
int indurtdb_h_rename_point_in(indurtdb_t* h, uint32_t partition, uint32_t id, const char* name);
int indurtdb_h_delete_point_in(indurtdb_t* h, uint32_t partition, uint32_t id);

int indurtdb_h_check_timeouts(indurtdb_t* h, uint64_t timeout_ns);
uint64_t indurtdb_h_get_write_count(indurtdb_t* h);
uint64_t indurtdb_h_get_timeout_count(indurtdb_t* h);
uint64_t indurtdb_h_get_scan_skipped(indurtdb_t* h);  /* v3.4 T7 */
int indurtdb_h_validate_id(indurtdb_t* h, uint32_t id);

/* ==== v3.7 主题B B1：进程/实例自检（健康探测） ==== */

/* 健康状态枚举。核心 self_check 当前只产出 OK / UNHEALTHY；
 * DEGRADED 预留给调用方分层判定（如 rtdbd 依错误计数降级），核心不自行发出。 */
#define INDURTDB_HEALTH_OK        0
#define INDURTDB_HEALTH_DEGRADED  1
#define INDURTDB_HEALTH_UNHEALTHY 2

/* 自检共享内存段头：校验 magic == IRT_MAGIC、version == IRT_SHM_VERSION，
 * 以及段存在且已初始化。纯读、无锁、不改写任何状态（可在 poll 循环/信号 dump
 * 路径安全调用）。失败详情见 indurtdb_get_last_error()。
 * 返回 INDURTDB_HEALTH_OK 或 INDURTDB_HEALTH_UNHEALTHY。 */
int indurtdb_h_self_check(indurtdb_t* h);
int INDURTDB_DEPRECATED indurtdb_self_check(void);   /* v1 薄封装（默认句柄） */

/* ==== v3.7 主题B B3：配置校验 + fail-fast ==== */

/* 元数据/点位语义校验结果（indurtdb_validate_point_meta 返回值） */
#define INDURTDB_CFG_OK               0  /* 合法 */
#define INDURTDB_CFG_ERR_NULL         1  /* meta 指针为空 */
#define INDURTDB_CFG_ERR_EUR_RANGE    2  /* 启用量程但 eur_min >= eur_max */
#define INDURTDB_CFG_ERR_DEADBAND     3  /* deadband 为负 */
#define INDURTDB_CFG_ERR_DEADBAND_PCT 4  /* 百分比死区不在 [0,100] */
#define INDURTDB_CFG_ERR_FLAGS        5  /* flags 含未知位 */
#define INDURTDB_CFG_ERR_TYPE         6  /* 点位 type 非法 */
#define INDURTDB_CFG_ERR_NAME         7  /* 点位名为空 */
#define INDURTDB_CFG_ERR_ACCESS       8  /* access 非法 */

/* 出错字段标识（写入 *err_field，便于打印明确原因） */
#define INDURTDB_CFG_FLD_NONE     0
#define INDURTDB_CFG_FLD_EUR_MIN  1
#define INDURTDB_CFG_FLD_EUR_MAX  2
#define INDURTDB_CFG_FLD_DEADBAND 3
#define INDURTDB_CFG_FLD_FLAGS    4
#define INDURTDB_CFG_FLD_TYPE     5
#define INDURTDB_CFG_FLD_NAME     6
#define INDURTDB_CFG_FLD_ACCESS   7

/* 纯函数：校验单点元数据语义（不触共享内存，可单测）。
 * 规则：EUR 启用时 eur_min < eur_max；deadband >= 0；百分比死区 ∈ [0,100]；
 *       flags 仅含 INDURTDB_META_FLAG_* 已知位。
 * 合法返回 INDURTDB_CFG_OK；否则返回错误码，并把字段标识写入 *err_field
 * （err_field 可为 NULL）。
 * 注：百分比死区只借用 eur_min/eur_max 作跨度基准，与 EUR 位（quality 量程位）
 *     正交，故不强制二者同时启用；跨度 <= 0 的静默失效用下面的谓词提示。 */
int indurtdb_validate_point_meta(const indurtdb_meta_t* m, uint32_t* err_field);

/* 便捷谓词：置了百分比死区但量程跨度无效（eur_max <= eur_min）。
 * 此时阈值为 0，死区永不触发 —— 属可观测的静默失效，非致命配置错误。
 * 供 rtdbd 启动时打 WARN 提示（不拒绝启动）。 */
bool indurtdb_meta_pct_without_range(const indurtdb_meta_t* m);

/* 遍历默认实例已注册点位，逐点校验（type/access 合法 + 元数据语义）。
 *
 * 返回 INDURTDB_CFG_OK 表示全部合法；否则返回错误码，并把首个非法点 id 写入
 * *bad_id（可为 NULL）。err_field / err_reason 亦可为空。
 *
 * 注：用返回值区分「合法 / 非法」而非用点 id，是因为点 id 0 是合法点——
 * 若以 0 表示"全合法"，则 id 为 0 的非法点会被误判为配置合法而绕过 fail-fast。 */
int indurtdb_validate_config(uint32_t* bad_id, uint32_t* err_field,
                             const char** err_reason);

/* v3.7 主题B B4：运行时变更 delta 日志（配置持久化）。
 *
 * 解决「v3.6 CRUD 重启即丢」：运行时 CREATE/DELETE/RENAME 追加写定长记录到
 * <path>，启动时在 load_config(base) 之后回放，使点位跨重启存在。
 *
 * - **base 配置不可变**：不回写 YAML，只追加 delta（保审计性、避免并发写冲突）。
 * - **默认不启用**：不调用 enable_delta 时行为与现状完全一致（运行时点位重启即丢）。
 * - delta_replay 返回已应用记录数（0 表示无历史）。
 */
int indurtdb_h_enable_delta(indurtdb_t* h, const char* path);
int indurtdb_h_delta_replay(indurtdb_t* h, const char* path);
int INDURTDB_DEPRECATED indurtdb_enable_delta(const char* path);
int INDURTDB_DEPRECATED indurtdb_delta_replay(const char* path);

/* 字段标识 → 人类可读原因文本（静态字符串，零分配）。 */
const char* indurtdb_cfg_error_reason(int err_code);

/* v1 全局函数 (= 默认句柄的薄封装) 仍全部保留, 行为不变 ——
 * 仅在 v3.5 起标注 INDURTDB_DEPRECATED 并移除 (届时同步迁移测试/调用方)。 */

#ifdef __cplusplus
}
#endif

#endif /* INDURTDB_INDURTDB_H_ */
