/**
 * @file rtdbd_epoch.c
 * @brief S1：进程级全局 epoch 实现（见 rtdbd_epoch.h）。
 */
#include "rtdbd_epoch.h"

#include <stdio.h>
#include <string.h>

static uint64_t g_current_epoch = 0u;
/* S2c epoch 分离：known_max = hello 观察到的对端最大 epoch（单调不回退）；
 * current = 本机已应用数据 epoch（仅 next()/advance_to() 推进）。二者解耦。 */
static uint64_t g_known_max_epoch = 0u;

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
    g_current_epoch++;
    if (g_current_epoch == 0u) g_current_epoch = 1u; /* 跳过回绕 0（非零约束） */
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

void rtdbd_epoch_reset_for_test(void)
{
    g_current_epoch = 0u;
    g_known_max_epoch = 0u; /* 双清：known_max/current 分离后必须同时复位 */
}

uint32_t rtdbd_epoch_file_format(char *buf, size_t cap, const char *instance,
                                 uint64_t epoch, const char *node_id, uint64_t created_ns)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(buf, cap, "instance=%s epoch=%llu node=%s created_ns=%llu\n",
                     instance ? instance : "", (unsigned long long)epoch,
                     node_id ? node_id : "", (unsigned long long)created_ns);
    return n > 0 && (size_t)n < cap ? (uint32_t)n : 0u;
}

bool rtdbd_epoch_file_parse(const char *text, char *instance, size_t inst_cap,
                            uint64_t *epoch, char *node_id, size_t node_cap,
                            uint64_t *created_ns)
{
    if (!text || !instance || inst_cap == 0u || !epoch || !node_id ||
        node_cap == 0u || !created_ns) return false;
    unsigned long long e = 0ull, c = 0ull;
    char inst[64] = {0}, node[64] = {0};
    if (sscanf(text, "instance=%63s epoch=%llu node=%63s created_ns=%llu",
               inst, &e, node, &c) != 4) return false;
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
