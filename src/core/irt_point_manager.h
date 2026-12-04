/**
 * @file irt_point_manager.h
 * @brief 点位管理器 (直译自 v2.x PointManager)
 * @version 3.1.0
 * @date 2026-07-15
 * @copyright MIT License
 */

#ifndef IRT_CORE_IRT_POINT_MANAGER_H_
#define IRT_CORE_IRT_POINT_MANAGER_H_

#include "core/irt_shm.h"

typedef struct {
    irt_shm_t* shm;
    uint32_t   max_points;
} irt_pm_t;

/* 绑定到已初始化的共享内存段 */
void irt_pm_init(irt_pm_t* pm, irt_shm_t* shm);

/* 写入 (成功 0, id 无效 -1, 写冲突 -2, 只读点位 -3) */
int irt_pm_write_bool(irt_pm_t* pm, uint32_t id, bool value);
int irt_pm_write_int32(irt_pm_t* pm, uint32_t id, int32_t value);
int irt_pm_write_int64(irt_pm_t* pm, uint32_t id, int64_t value);
int irt_pm_write_uint32(irt_pm_t* pm, uint32_t id, uint32_t value);
int irt_pm_write_float(irt_pm_t* pm, uint32_t id, float value);
int irt_pm_write_double(irt_pm_t* pm, uint32_t id, double value);
int irt_pm_write_string(irt_pm_t* pm, uint32_t id, const char* value);

/* 携带采集时刻（SourceTimestamp）的写入，source_ts_ns=0 表示未提供 */
int irt_pm_write_bool_ts(irt_pm_t* pm, uint32_t id, bool value, uint64_t source_ts_ns);
int irt_pm_write_int32_ts(irt_pm_t* pm, uint32_t id, int32_t value, uint64_t source_ts_ns);
int irt_pm_write_int64_ts(irt_pm_t* pm, uint32_t id, int64_t value, uint64_t source_ts_ns);
int irt_pm_write_uint32_ts(irt_pm_t* pm, uint32_t id, uint32_t value, uint64_t source_ts_ns);
int irt_pm_write_float_ts(irt_pm_t* pm, uint32_t id, float value, uint64_t source_ts_ns);
int irt_pm_write_double_ts(irt_pm_t* pm, uint32_t id, double value, uint64_t source_ts_ns);
int irt_pm_write_string_ts(irt_pm_t* pm, uint32_t id, const char* value, uint64_t source_ts_ns);

/* v3.7 主题A：质量感知写入口（写权威 rtdbd 使用），一次性落值 + 调用方质量 */
int irt_pm_write_quality_ts(irt_pm_t* pm, uint32_t id, uint8_t type,
                            const void* value, uint64_t source_ts_ns, uint8_t quality);

/* 显式设置点位质量（如失联标记 COMM_FAILURE） */
int irt_pm_set_quality(irt_pm_t* pm, uint32_t id, uint8_t quality);

/* 读取 (seqlock 保护, 拷贝到 out, 成功 0) */
int irt_pm_read(irt_pm_t* pm, uint32_t id, indurtdb_point_t* out);

/* 单拷贝 peek (seqlock 保护, 返回指向线程本地缓冲的指针).
 * 与 read() 的区别: 无需调用方提供 out 缓冲, 但返回值在下次 peek() 时被覆盖. */
const indurtdb_point_t* irt_pm_peek(irt_pm_t* pm, uint32_t id);

/* 校验与统计 */
bool     irt_pm_validate_id(const irt_pm_t* pm, uint32_t id);
uint64_t irt_pm_write_count(const irt_pm_t* pm);
uint64_t irt_pm_timeout_count(const irt_pm_t* pm);

/* 超时检测: 扫描所有点位, 将超过 timeout_ns 未更新的点位标记为 QUALITY_TIMEOUT.
 * 返回本次检测到的超时点数. timeout_ns=0 则跳过. */
int irt_pm_check_timeouts(irt_pm_t* pm, uint64_t timeout_ns);

#endif /* IRT_CORE_IRT_POINT_MANAGER_H_ */
