/**
 * @file logbuf.h
 * @brief 运行日志：定长环形缓冲（无堆分配）
 *
 * 记录 rtdbd 自身运行事件（启动/监听/配置加载/管控写/worker 重启/停止等），
 * 供监控台「运行日志」页面与终端 `logs` 命令读取（OP_GET_LOG）。
 *
 * 与审计(audit)的区别：audit 记「谁在何时写了哪个点」；logbuf 记进程自身运行事件。
 *
 * 并发：rtdbd 为单线程串行处理（poll 循环），无需加锁。
 */
#ifndef RTDBD_LOGBUF_H_
#define RTDBD_LOGBUF_H_

#include <rtdbd/protocol.h>
#include <stddef.h>
#include <stdint.h>

/* 日志外部 sink（issue #42 嵌入）：设置后替代默认 stdout/stderr 输出。
 * level 为 RTDBD_LOG_*；msg 为已格式化的 NUL 结尾字符串（与环形缓冲一致）。 */
typedef void (*irt_logbuf_sink_fn)(void* ctx, uint8_t level, const char* msg);

typedef struct {
    rtdbd_log_entry_t entries[RTDBD_LOG_CAPACITY];
    uint32_t          head;  /* 下一个写入位置 */
    uint32_t          count; /* 当前有效条目数（上限 RTDBD_LOG_CAPACITY） */
    irt_logbuf_sink_fn sink;      /* NULL = 默认 stdout/stderr */
    void*              sink_ctx;
} irt_logbuf_t;

void irt_logbuf_init(irt_logbuf_t* b);
/* 设置/清除外部 sink（fn=NULL 恢复默认控制台输出）。 */
void irt_logbuf_set_sink(irt_logbuf_t* b, irt_logbuf_sink_fn fn, void* ctx);

/* 记录一条日志：同时输出到 stderr/stdout（保持既有控制台行为）并入环形缓冲。
 * msg 超过 RTDBD_LOG_ENTRY_MSG_MAX-1 会被截断。 */
void irt_logbuf_emit(irt_logbuf_t* b, uint8_t level, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* 进程级全局 sink（issue #42 嵌入）：供没有 logbuf 实例的模块（跨机连接器、
 * epoch 告警等）复用宿主日志出口。未设置 sink 时保持原行为输出到 stderr。
 * 单线程契约：读写由运行时串行化保证。 */
void irt_logbuf_set_global_sink(irt_logbuf_sink_fn fn, void* ctx);
void irt_logbuf_emit_global(uint8_t level, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

/* 按最旧→最新顺序导出，最多 cap 条；返回实际导出条数 */
uint32_t irt_logbuf_dump(const irt_logbuf_t* b, rtdbd_log_entry_t* out, uint32_t cap);

/* 同序导出到任意对齐的字节缓冲（out_cap 为字节容量），内部逐条 memcpy，
 * 供 dispatch/协议层直接写入线缆字节缓冲（避免非对齐结构指针 UB）。 */
uint32_t irt_logbuf_dump_bytes(const irt_logbuf_t* b, void* out,
                               size_t out_cap, uint32_t cap);

#endif /* RTDBD_LOGBUF_H_ */
