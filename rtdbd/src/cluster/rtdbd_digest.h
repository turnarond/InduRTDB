/**
 * @file rtdbd_digest.h
 * @brief S1：确定性点集摘要纯函数（P10 terminal_hash / P11 digest_match 地基）。
 *
 * 输入为点快照数组（不依赖 indurtdb_t 内部、不改 lib API/ABI）；
 * FNV-1a-64 字节累积，结构段与值段分离；按 type 定 value union 有效字节，
 * 避免尾部未初始化污染。算法版本标记 `fnv1a64-v1:` 防止跨版本误判。
 */
#ifndef RTDBD_DIGEST_H_
#define RTDBD_DIGEST_H_

#include <stdint.h>
#include <stdbool.h>

#include <indurtdb/indurtdb.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RTDBD_DIGEST_HEX_LEN 96u

typedef struct {
    uint64_t struct_hash;   /* (partition,name,type,access) 累积（id 为点位数组索引，不入摘要） */
    uint64_t value_digest;  /* (name,type,有效 value 字节,quality,source_ts) 累积 */
    uint32_t n_points;
    char hex[RTDBD_DIGEST_HEX_LEN]; /* fnv1a64-v1:<struct:016x>:<value:016x>:<n> */
} rtdbd_digest_t;

/* 流式摘要上下文（issue #31）：逐点 update，不要求调用方堆出整张点表。
 * 与 rtdbd_digest_compute 共享同一 FNV-1a-64 算法与 XOR 累积，结果逐字节一致。 */
typedef struct {
    uint64_t struct_hash;
    uint64_t value_digest;
    uint32_t n_points;
} rtdbd_digest_ctx_t;

/* 初始化/累积/收尾（ctx 或 out 为空时安全返回/返回 false）。 */
void rtdbd_digest_init(rtdbd_digest_ctx_t *ctx);
void rtdbd_digest_update(rtdbd_digest_ctx_t *ctx, const indurtdb_point_t *point);
bool rtdbd_digest_finalize(const rtdbd_digest_ctx_t *ctx, rtdbd_digest_t *out);

/* 计算摘要。points 可为 NULL 仅当 count==0；成功 true。 */
bool rtdbd_digest_compute(const indurtdb_point_t *points, uint32_t count,
                          rtdbd_digest_t *out);
/* 逐字段精确比较（非字符串前缀）。 */
bool rtdbd_digest_equal(const rtdbd_digest_t *a, const rtdbd_digest_t *b);

#ifdef __cplusplus
}
#endif
#endif /* RTDBD_DIGEST_H_ */
