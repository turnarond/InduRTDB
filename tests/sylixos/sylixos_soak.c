/**
 * @file sylixos_soak.c
 * @brief SylixOS ARM32 现场长稳测试（单进程多线程版）
 *
 * SylixOS 3.6.5 无 fork，不能直接使用 tests/soak/soak_test.c。
 * 本工具用 4 个 pthread 模拟并发写者，每个线程独占 16 个 int32 点位，
 * 持续 write → read 校验；周期输出 SOAK_HEARTBEAT 到日志，结束输出
 * SOAK_RESULT。进程 owner 被杀死后，重新拉起同一实例即可从 shm 中
 * 读取当前值并继续递增，验证跨进程崩溃恢复后的数据完整性。
 *
 * 用法: sylixos_soak <duration_sec> <instance_id> <log_path>
 * 退出: 0=PASS，非零=FAIL
 */
#include <indurtdb/indurtdb.h>
#include "osal/irt_osal.h"

#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SOAK_WORKERS       4u
#define PTS_PER_WORKER     16u
#define INTERVAL_NS        (10u * 1000000u)
#define HEARTBEAT_SEC      60u

static indurtdb_t *g_db = NULL;
static volatile int g_stop = 0;
static uint32_t g_errors = 0u;
static uint32_t g_collisions = 0u;
static uint32_t g_next[SOAK_WORKERS][PTS_PER_WORKER];
static FILE *g_log = NULL;

static uint32_t point_id(uint32_t wid, uint32_t idx)
{
    return 1u + wid * PTS_PER_WORKER + idx;
}

static void log_line(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log ? g_log : stdout, fmt, ap);
    va_end(ap);
    if (g_log) {
        fputc('\n', g_log);
        fflush(g_log);
    } else {
        fputc('\n', stdout);
        fflush(stdout);
    }
}

static int write_with_retry(uint32_t id, int32_t value)
{
    for (int attempt = 0; attempt < 16; ++attempt) {
        int rc = indurtdb_h_write_int32(g_db, id, value);
        if (rc == 0) return 0;
        if (rc != INDURTDB_ERR_BUSY) return rc;
        __atomic_fetch_add(&g_collisions, 1u, __ATOMIC_RELAXED);
        irt_time_sleep_ns(1000000ull);
    }
    return INDURTDB_ERR_BUSY;
}

static void *worker_main(void *arg)
{
    uint32_t wid = (uint32_t)(uintptr_t)arg;
    for (uint32_t i = 0u; i < PTS_PER_WORKER; ++i) {
        indurtdb_point_t p;
        memset(&p, 0, sizeof(p));
        uint32_t id = point_id(wid, i);
        if (indurtdb_h_read_point(g_db, id, &p) == 0 &&
            p.type == INDURTDB_TYPE_INT32 && p.value.i > 0) {
            g_next[wid][i] = (uint32_t)p.value.i;
        } else {
            if (write_with_retry(id, 1) != 0)
                __atomic_fetch_add(&g_errors, 1u, __ATOMIC_RELAXED);
            g_next[wid][i] = 1u;
        }
    }

    while (!g_stop) {
        for (uint32_t i = 0u; i < PTS_PER_WORKER && !g_stop; ++i) {
            uint32_t id = point_id(wid, i);
            int32_t value = (int32_t)(++g_next[wid][i]);
            if (write_with_retry(id, value) != 0) {
                __atomic_fetch_add(&g_errors, 1u, __ATOMIC_RELAXED);
                continue;
            }
            indurtdb_point_t p;
            memset(&p, 0, sizeof(p));
            if (indurtdb_h_read_point(g_db, id, &p) != 0 ||
                p.type != INDURTDB_TYPE_INT32 || p.value.i != value) {
                __atomic_fetch_add(&g_errors, 1u, __ATOMIC_RELAXED);
            }
        }
        irt_time_sleep_ns(INTERVAL_NS);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        printf("usage: sylixos_soak <duration_sec> <instance_id> <log_path>\n");
        printf("SOAK_RESULT: FAIL\n");
        return 1;
    }

    uint32_t duration_sec = (uint32_t)strtoul(argv[1], NULL, 10);
    const char *instance = argv[2];
    const char *log_path = argv[3];
    if (duration_sec == 0u) duration_sec = 86400u;

    g_log = fopen(log_path, "a");
    if (!g_log) {
        fprintf(stderr, "[soak] cannot open log: %s\n", log_path);
        printf("SOAK_RESULT: FAIL\n");
        return 1;
    }

    indurtdb_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.max_points = SOAK_WORKERS * PTS_PER_WORKER + 8u;
    cfg.max_subscribers = 8u;
    if (indurtdb_h_open(&g_db, instance, &cfg) != 0) {
        log_line("[soak] open failed: %s", indurtdb_get_last_error());
        printf("SOAK_RESULT: FAIL\n");
        return 1;
    }

    pthread_t threads[SOAK_WORKERS];
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    (void)pthread_attr_setstacksize(&attr, 128u * 1024u);
    for (uint32_t i = 0u; i < SOAK_WORKERS; ++i) {
        if (pthread_create(&threads[i], &attr, worker_main, (void *)(uintptr_t)i) != 0) {
            log_line("[soak] pthread_create failed worker=%u", i);
            printf("SOAK_RESULT: FAIL\n");
            return 1;
        }
    }
    pthread_attr_destroy(&attr);

    uint64_t start = irt_time_now_ns();
    uint64_t last_hb = 0u;
    while (1) {
        uint64_t elapsed = irt_time_now_ns() - start;
        if (elapsed >= (uint64_t)duration_sec * 1000000000ull) break;
        uint64_t elapsed_sec = elapsed / 1000000000ull;
        if (elapsed_sec / HEARTBEAT_SEC > last_hb) {
            last_hb = elapsed_sec / HEARTBEAT_SEC;
            log_line("SOAK_HEARTBEAT elapsed_sec=%llu writes=%llu errors=%u collisions=%u",
                     (unsigned long long)elapsed_sec,
                     (unsigned long long)indurtdb_h_get_write_count(g_db),
                     (unsigned)__atomic_load_n(&g_errors, __ATOMIC_RELAXED),
                     (unsigned)__atomic_load_n(&g_collisions, __ATOMIC_RELAXED));
        }
        irt_time_sleep_ns(1000000000ull);
    }

    g_stop = 1;
    for (uint32_t i = 0u; i < SOAK_WORKERS; ++i) pthread_join(threads[i], NULL);

    uint32_t errors = __atomic_load_n(&g_errors, __ATOMIC_RELAXED);
    uint64_t writes = indurtdb_h_get_write_count(g_db);
    log_line("SOAK_RESULT: %s elapsed_sec=%llu writes=%llu errors=%u collisions=%u",
             errors == 0u ? "PASS" : "FAIL",
             (unsigned long long)duration_sec, (unsigned long long)writes, (unsigned)errors,
             (unsigned)__atomic_load_n(&g_collisions, __ATOMIC_RELAXED));
    printf("SOAK_RESULT: %s\n", errors == 0u ? "PASS" : "FAIL");

    indurtdb_h_close(g_db);
    fclose(g_log);
    return errors == 0u ? 0 : 1;
}
