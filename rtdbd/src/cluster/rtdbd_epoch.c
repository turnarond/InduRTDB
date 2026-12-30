/**
 * @file rtdbd_epoch.c
 * @brief S1：进程级全局 epoch 实现（见 rtdbd_epoch.h）。
 */
#include "rtdbd_epoch.h"

#include <stdio.h>
#include <string.h>

#include "logbuf.h"

static uint64_t g_current_epoch = 0u;
/* S2c epoch 分离：known_max = hello 观察到的对端最大 epoch（单调不回退）；
 * current = 本机已应用数据 epoch（仅 next()/advance_to() 推进）。二者解耦。 */
static uint64_t g_known_max_epoch = 0u;
/* issue #32：复合 epoch 的节点索引（--sync-node-id 的 FNV-1a 低 16 位）。 */
static uint16_t g_node_index = 0u;

static uint64_t fnv1a64(const char *s)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (const unsigned char *p = (const unsigned char *)s; p && *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= 0x100000001b3ull;
    }
    return h;
}

void rtdbd_epoch_bind_node(const char *node_id)
{
    g_node_index = (node_id && node_id[0] != '\0')
                       ? (uint16_t)(fnv1a64(node_id) & RTDBD_EPOCH_NODE_MASK)
                       : 0u;
}

uint16_t rtdbd_epoch_node_index(void)
{
    return g_node_index;
}

uint64_t rtdbd_epoch_rebase_persisted(uint64_t persisted, uint16_t node_index)
{
    if (persisted == 0u) return 0u;
    const uint64_t max_seq = UINT64_MAX >> RTDBD_EPOCH_SEQ_SHIFT;
    const uint64_t seq = (persisted > max_seq) ? max_seq : persisted;
    return (seq << RTDBD_EPOCH_SEQ_SHIFT) | (uint64_t)node_index;
}

uint64_t rtdbd_epoch_restore_value(uint32_t fmt, uint64_t persisted,
                                   uint16_t node_index)
{
    if (persisted == 0u) return 0u;
    /* fmt=2 原样：复合值可能来自 apply 对端快照（低 16 位是对端索引），
     * 位型猜测会把对端索引误当旧纯序号并二次编码（评审 P1）。 */
    if (fmt >= RTDBD_EPOCH_FILE_FMT_COMPOSITE) return persisted;
    return rtdbd_epoch_rebase_persisted(persisted, node_index);
}

uint64_t rtdbd_epoch_known_max(void)
{
    return g_known_max_epoch;
}

void rtdbd_epoch_observe_known_max(uint64_t epoch)
{
    if (epoch > g_known_max_epoch) g_known_max_epoch = epoch;
}

uint64_t rtdbd_epoch_next(void)
{
    /* 复合序：seq 递增，低 16 位固定为本机节点索引。不同节点在同一 seq 上
     * 并发写会产生不同的 epoch（issue #32：消除同 epoch 数据分裂）。 */
    uint64_t seq = (g_current_epoch >> RTDBD_EPOCH_SEQ_SHIFT) + 1u;
    const uint64_t max_seq = UINT64_MAX >> RTDBD_EPOCH_SEQ_SHIFT;
    if (seq == 0u || seq > max_seq) {
        /* 饱和（理论极限 2^48 次写）：此时 next 不再前进，同步判据会熄灭；
         * 明确告警一次，避免静默停摆。 */
        static bool saturated_warned = false;
        if (!saturated_warned) {
            saturated_warned = true;
            irt_logbuf_emit_global(RTDBD_LOG_ERROR,
                    "rtdbd: epoch seq saturated at max %llu; sync will stall\n",
                    (unsigned long long)max_seq);
        }
        seq = max_seq;
    }
    g_current_epoch = (seq << RTDBD_EPOCH_SEQ_SHIFT) | (uint64_t)g_node_index;
    if (g_current_epoch == 0u) g_current_epoch = 1u; /* 理论不可达（seq≥1） */
    return g_current_epoch;
}

uint64_t rtdbd_epoch_current(void)
{
    return g_current_epoch;
}

bool rtdbd_epoch_is_stale(uint64_t frame_epoch)
{
    /* 13 号 §8.3：epoch < current 为陈旧帧拒绝；未来帧（> current）由 S2
     * backlog 暂存/重放处理，不在本原语层判 stale。 */
    return frame_epoch < g_current_epoch;
}

void rtdbd_epoch_advance_to(uint64_t epoch)
{
    if (epoch > g_current_epoch) g_current_epoch = epoch;
}

rtdbd_epoch_key_status_t rtdbd_epoch_key(uint64_t epoch, uint64_t boot_id,
                                          const char *node_id, rtdbd_epoch_key_t *out)
{
    if (!node_id || !out) return RTDBD_EPOCH_KEY_ARG;
    memset(out, 0, sizeof(*out));
    out->epoch = epoch;
    out->boot_id = boot_id;
    size_t n = strlen(node_id);
    if (n >= sizeof(out->node_id)) n = sizeof(out->node_id) - 1u;
    memcpy(out->node_id, node_id, n);
    return RTDBD_EPOCH_KEY_OK;
}

int rtdbd_epoch_key_compare(const rtdbd_epoch_key_t *a, const rtdbd_epoch_key_t *b)
{
    if (!a || !b) return 0;
    if (a->epoch < b->epoch) return -1;
    if (a->epoch > b->epoch) return 1;
    int c = strncmp(a->node_id, b->node_id, sizeof(a->node_id));
    if (c != 0) return c < 0 ? -1 : 1;
    if (a->boot_id < b->boot_id) return -1;
    if (a->boot_id > b->boot_id) return 1;
    return 0;
}

void rtdbd_epoch_reset(void)
{
    g_current_epoch = 0u;
    g_known_max_epoch = 0u; /* 双清：known_max/current 分离后必须同时复位 */
    g_node_index = 0u;      /* 单测复位（生产由 bind 在启动时设置一次） */
}

void rtdbd_epoch_reset_for_test(void)
{
    rtdbd_epoch_reset();
}

uint32_t rtdbd_epoch_file_format(char *buf, size_t cap, const char *instance,
                                 uint64_t epoch, const char *node_id, uint64_t created_ns)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(buf, cap,
                     "instance=%s epoch=%llu fmt=%u node=%s created_ns=%llu\n",
                     instance ? instance : "", (unsigned long long)epoch,
                     RTDBD_EPOCH_FILE_FMT_COMPOSITE,
                     node_id ? node_id : "", (unsigned long long)created_ns);
    return n > 0 && (size_t)n < cap ? (uint32_t)n : 0u;
}

bool rtdbd_epoch_file_parse(const char *text, char *instance, size_t inst_cap,
                            uint64_t *epoch, uint32_t *fmt,
                            char *node_id, size_t node_cap,
                            uint64_t *created_ns)
{
    if (!text || !instance || inst_cap == 0u || !epoch || !fmt || !node_id ||
        node_cap == 0u || !created_ns) return false;
    unsigned long long e = 0ull, c = 0ull;
    unsigned f = 0u;
    char inst[64] = {0}, node[64] = {0};
    if (sscanf(text, "instance=%63s epoch=%llu fmt=%u node=%63s created_ns=%llu",
               inst, &e, &f, node, &c) == 5) {
        if (f == 0u) return false;
        *fmt = (uint32_t)f;
    } else if (sscanf(text, "instance=%63s epoch=%llu node=%63s created_ns=%llu",
                      inst, &e, node, &c) == 4) {
        *fmt = RTDBD_EPOCH_FILE_FMT_LEGACY; /* 旧格式：纯序号 */
    } else {
        return false;
    }
    if (e == 0ull) return false;
    strncpy(instance, inst, inst_cap - 1u); instance[inst_cap - 1u] = '\0';
    strncpy(node_id, node, node_cap - 1u); node_id[node_cap - 1u] = '\0';
    *epoch = (uint64_t)e; *created_ns = (uint64_t)c;
    return true;
}

bool rtdbd_epoch_restore_allowed(bool segment_existed, uint64_t persisted_epoch,
                                 uint64_t current_epoch)
{
    return segment_existed && persisted_epoch > current_epoch;
}
