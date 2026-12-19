/**
 * @file rtdbd_main.c
 * @brief rtdbd 独立可执行入口（CLI 解析 / supervisor / 进程信号 / 退出码映射）
 *
 * issue #42：运行时本体在 rtdbd_embed 库（rtdbd.c）；本文件仅承担独立进程形态
 * 需要的 shell 语义，保证 `rtdbd` 可执行行为（参数/退出码/supervisor）零回归。
 */
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef INDURTDB_ENABLE_VSOA
#include <arpa/inet.h>
#endif

#include <rtdbd/protocol.h>
#include <rtdbd/rtdbd_embed.h>

#include "cluster/rtdbd_peer_table.h"
#include "logbuf.h"
#include "rtdbd_conf.h"

#define RTDBD_EXIT_OK        0
#define RTDBD_EXIT_ERROR     1
#define RTDBD_EXIT_CONFIG    2
#define RTDBD_EXIT_SHM       3
#define RTDBD_EXIT_SELFCHECK 4
#define RTDBD_MAX_POINTS_LIMIT 1000000u

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_dump_stats = 0;

#ifdef INDURTDB_OS_LINUX
static irt_logbuf_t g_cli_logbuf;
#endif

static void on_signal(int sig)
{
    if (sig == SIGUSR1) { g_dump_stats = 1; return; }
    g_stop = 1;
}

static int parse_u32_cli(const char* s, uint32_t* out)
{
    if (!s || !out || s[0] == '\0') return -1;
    errno = 0;
    char* end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (end == s || !end || *end != '\0') return -1;
    if (errno == ERANGE || v > UINT32_MAX) return -1;
    *out = (uint32_t)v;
    return 0;
}

static void usage(FILE* out, const char* prog)
{
    fprintf(out,
            "Usage: %s [options]\n"
            "  -s, --socket PATH          UDS 监听路径（默认 /run/indurtdb/default.sock）\n"
            "  -i, --instance ID          实例 ID（共享内存段 /indurtdb_<ID>）\n"
            "  -p, --policy PATH          策略文件\n"
            "  -c, --config PATH          点位/容量/分区配置 YAML\n"
            "  -m, --max-points N         点位容量（默认 10000）\n"
            "  -b, --max-subs N           每连接订阅上限（默认 10000，范围 1..10000）\n"
            "      --max-clients N        同时连接上限（默认 128，范围 1..128）\n"
            "      --initial-clients N    启动预创建连接数（默认 32，范围 1..max-clients）\n"
            "      --initial-subs N       每连接初始订阅容量（默认 1024，范围 1..max-subs）\n"
            "      --max-batch N          单次批量读写上限（默认 1024，范围 1..1024）\n"
            "  -t, --timeout-ms N         全局默认点位超时毫秒（默认 0，0 = 不给全局默认）\n"
            "  -S, --supervise            以 supervisor 模式运行\n"
            "  -P, --pidfile PATH         supervisor 写入 worker pid 的文件\n"
            "  -F, --stats-file PATH      统计 dump 输出路径（默认 /tmp/rtdbd.stats）\n"
            "  -D, --delta-file PATH      运行时变更 delta 日志\n"
            "      --normalize-source-ts  写入口 source_ts_ns==0 归一化为墙钟\n"
            "      --sync-self-addr IP  本节点地址（SET_PEERS 含该地址即拒绝；IPv4 点分十进制）\n"
#ifdef INDURTDB_ENABLE_VSOA
            "      --vsoa-port N         VSOA 监听端口（0=系统分配；仅 VSOA 构建）\n"
            "      --vsoa-bind IP        VSOA 绑定具体 IPv4（默认 loopback；拒 0.0.0.0）\n"
            "      --vsoa-port-file PATH 写入实际绑定端口（便于端口发现）\n"
            "      --vsoa-token-file PATH 预共享 token 表（token uid partition service_id role）\n"
            "      --vsoa-peer-port N    peer VSOA 端口（默认 18998）\n"
            "      --vsoa-peer-port-file PATH peer 端口文件\n"
            "      --vsoa-peer-token-file PATH peer token 表（缺省回落 --vsoa-token-file）\n"
            "      --peer-token T        connector 侧 sync_peer token\n"
            "      --peer-service S      connector 侧 service_id\n"
            "      --pull-evidence-file PATH 全量拉取证据 JSON\n"
#endif
            "      --epoch-file PATH    共享内存 epoch sidecar（进程重启恢复）\n"
            "  -h, --help                 显示本帮助\n",
            prog ? prog : "rtdbd");
}

static int exit_from_status(int rc)
{
    switch (rc) {
    case RTDBD_EMBED_OK:            return RTDBD_EXIT_OK;
    case RTDBD_EMBED_ERR_CONFIG:    return RTDBD_EXIT_CONFIG;
    case RTDBD_EMBED_ERR_SHM:       return RTDBD_EXIT_SHM;
    case RTDBD_EMBED_ERR_SELFCHECK: return RTDBD_EXIT_SELFCHECK;
    default:                        return RTDBD_EXIT_ERROR;
    }
}

#ifdef INDURTDB_OS_LINUX
static void write_pidfile(const char* path, pid_t pid)
{
    if (!path) return;
    FILE* f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%d\n", (int)pid);
    fclose(f);
}

/* 终止并回收一个子进程：SIGTERM → 有界等待 → 超时 SIGKILL → 最终回收。 */
static int terminate_and_reap(pid_t pid)
{
    if (pid <= 0) return -1;
    kill(pid, SIGTERM);
    {
        int waited_us = 0;
        int step_us   = 200;
        while (waited_us < 500000) {
            int st = 0;
            pid_t r = waitpid(pid, &st, WNOHANG);
            if (r == pid) return 0;
            if (r < 0 && errno == ECHILD) return -1;
            usleep((useconds_t)step_us);
            waited_us += step_us;
            if (step_us < 10000) step_us *= 5;
        }
    }
    kill(pid, SIGKILL);
    for (;;) {
        int st = 0;
        pid_t r = waitpid(pid, &st, 0);
        if (r == pid) return 0;
        if (r < 0 && errno == EINTR) continue;
        return -1;
    }
}

/* supervisor：worker 挂了立刻拉起；fork + execv 自身（去掉 --supervise）。 */
static int supervise_loop(int argc, char** argv, const char* pidfile,
                          const char* sock_path)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    char* wargv[32];
    int n = 0;
    wargv[n++] = (char*)"/proc/self/exe";
    for (int i = 1; i < argc && n < 31; ++i) {
        if (strcmp(argv[i], "--supervise") == 0) continue;
        if (strcmp(argv[i], "--pidfile") == 0) { i++; continue; }
        wargv[n++] = argv[i];
    }
    wargv[n] = NULL;

    irt_logbuf_init(&g_cli_logbuf);
    irt_logbuf_emit(&g_cli_logbuf, RTDBD_LOG_INFO, "rtdbd supervisor started");

    pid_t cur = -1;
    for (;;) {
        if (g_stop) {
            if (cur > 0) { terminate_and_reap(cur); cur = -1; }
            break;
        }
        pid_t child = fork();
        if (child < 0) { usleep(10000); continue; }
        if (child == 0) {
            execv("/proc/self/exe", wargv);
            _exit(127);
        }
        cur = child;
        write_pidfile(pidfile, child);
        irt_logbuf_emit(&g_cli_logbuf, RTDBD_LOG_INFO, "rtdbd worker pid=%d", (int)child);

        int status = 0;
        for (;;) {
            pid_t r = waitpid(child, &status, 0);
            if (r == child) break;
            if (r < 0 && errno == EINTR) {
                if (g_stop) { terminate_and_reap(child); cur = -1; goto supervisor_done; }
                continue;
            }
            terminate_and_reap(child);
            cur = -1;
            goto supervisor_done;
        }
        cur = -1;
        if (g_stop) break;

        if (WIFEXITED(status)) {
            int code = WEXITSTATUS(status);
            if (code == RTDBD_EXIT_CONFIG || code == RTDBD_EXIT_SELFCHECK) {
                irt_logbuf_emit(&g_cli_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: worker %d exited with fatal code %d, "
                                "not respawning", (int)child, code);
                irt_logbuf_emit(&g_cli_logbuf, RTDBD_LOG_ERROR,
                                "rtdbd: supervisor stopped due to fatal config/self-check");
                if (pidfile)   unlink(pidfile);
                if (sock_path) unlink(sock_path);
                return code;
            }
        }
        irt_logbuf_emit(&g_cli_logbuf, RTDBD_LOG_WARN,
                        "rtdbd: worker %d exited, respawning", (int)child);
        usleep(1000);
    }

supervisor_done:
    if (pidfile) unlink(pidfile);
    irt_logbuf_emit(&g_cli_logbuf, RTDBD_LOG_INFO, "rtdbd supervisor stopped");
    return 0;
}
#endif /* INDURTDB_OS_LINUX */

int main(int argc, char** argv)
{
    rtdbd_embed_cfg_t cfg;
    rtdbd_embed_cfg_init(&cfg);

    bool supervise = false;
    const char* pidfile = NULL;
    uint32_t max_points = 10000u;
    uint32_t timeout_ms = 0u;
    bool has_max_clients = false, has_initial_clients = false;
    bool has_max_subs = false, has_initial_subs = false, has_max_batch = false;

    static struct option long_opts[] = {
        {"socket",     required_argument, 0, 's'},
        {"instance",   required_argument, 0, 'i'},
        {"policy",     required_argument, 0, 'p'},
        {"config",     required_argument, 0, 'c'},
        {"max-points", required_argument, 0, 'm'},
        {"max-subs",   required_argument, 0, 'b'},
        {"max-clients", required_argument, 0, 1000},
        {"initial-clients", required_argument, 0, 1001},
        {"initial-subs", required_argument, 0, 1002},
        {"max-batch", required_argument, 0, 1003},
        {"timeout-ms", required_argument, 0, 't'},
        {"supervise",  no_argument,       0, 'S'},
        {"pidfile",    required_argument, 0, 'P'},
        {"stats-file", required_argument, 0, 'F'},
        {"delta-file", required_argument, 0, 'D'},
        {"normalize-source-ts", no_argument, 0, 1018},
        {"sync-self-addr", required_argument, 0, 1004},
        {"sync-node-id",   required_argument, 0, 1009},
        {"peers-file", required_argument, 0, 1008},
#ifdef INDURTDB_ENABLE_VSOA
        {"vsoa-port",      required_argument, 0, 1005},
        {"vsoa-port-file", required_argument, 0, 1006},
        {"vsoa-token-file", required_argument, 0, 1007},
        {"vsoa-bind",      required_argument, 0, 1010},
        {"vsoa-peer-port", required_argument, 0, 1014},
        {"vsoa-peer-port-file", required_argument, 0, 1015},
        {"vsoa-peer-token-file", required_argument, 0, 1016},
        {"peer-token",     required_argument, 0, 1011},
        {"peer-service",   required_argument, 0, 1012},
        {"pull-evidence-file", required_argument, 0, 1013},
        {"epoch-file", required_argument, 0, 1017},
#endif
        {"help",       no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int c;
    while ((c = getopt_long(argc, argv, "s:i:p:c:m:b:t:SP:F:D:h", long_opts, NULL)) != -1) {
        switch (c) {
        case 's': cfg.socket_path = optarg; break;
        case 'i': cfg.instance = optarg; break;
        case 'p': cfg.policy_path = optarg; break;
        case 'c': cfg.config_path = optarg; break;
        case 'm':
            if (parse_u32_cli(optarg, &max_points) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-points '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cfg.max_points = max_points;
            break;
        case 'b':
            if (parse_u32_cli(optarg, &cfg.max_subs) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-subs '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            has_max_subs = true;
            break;
        case 1000:
            if (parse_u32_cli(optarg, &cfg.max_clients) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-clients '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            has_max_clients = true;
            break;
        case 1001:
            if (parse_u32_cli(optarg, &cfg.initial_clients) != 0) {
                fprintf(stderr, "rtdbd: invalid --initial-clients '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            has_initial_clients = true;
            break;
        case 1002:
            if (parse_u32_cli(optarg, &cfg.initial_subs) != 0) {
                fprintf(stderr, "rtdbd: invalid --initial-subs '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            has_initial_subs = true;
            break;
        case 1003:
            if (parse_u32_cli(optarg, &cfg.max_batch) != 0) {
                fprintf(stderr, "rtdbd: invalid --max-batch '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            has_max_batch = true;
            break;
        case 't':
            if (parse_u32_cli(optarg, &timeout_ms) != 0) {
                fprintf(stderr, "rtdbd: invalid --timeout-ms '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cfg.timeout_ms = timeout_ms;
            break;
        case 1018:
            cfg.normalize_source_ts_ns = true;
            break;
#ifdef INDURTDB_ENABLE_VSOA
        case 1005:
            {
                uint32_t vp = 0;
                if (parse_u32_cli(optarg, &vp) != 0 || vp > 65535u) {
                    fprintf(stderr, "rtdbd: invalid --vsoa-port '%s'\n", optarg);
                    return RTDBD_EXIT_ERROR;
                }
                cfg.vsoa_port = (uint16_t)vp;
                cfg.enable_vsoa_admin = true;
                cfg.enable_vsoa_peer = true;
            }
            break;
        case 1011: cfg.peer_token = optarg; break;
        case 1014:
            {
                uint32_t vp = 0;
                if (parse_u32_cli(optarg, &vp) != 0 || vp > 65535u) {
                    fprintf(stderr, "rtdbd: invalid --vsoa-peer-port '%s'\n", optarg);
                    return RTDBD_EXIT_ERROR;
                }
                cfg.vsoa_peer_port = (uint16_t)vp;
                cfg.enable_vsoa_admin = true;
                cfg.enable_vsoa_peer = true;
            }
            break;
        case 1015: cfg.vsoa_peer_port_file = optarg; break;
        case 1016: cfg.vsoa_peer_token_file = optarg; break;
        case 1012: cfg.peer_service = optarg; break;
        case 1013: cfg.pull_evidence_file = optarg; break;
        case 1017: cfg.epoch_file = optarg; break;
        case 1010:
            {
                struct in_addr a;
                if (inet_pton(AF_INET, optarg, &a) != 1u || a.s_addr == htonl(INADDR_ANY)) {
                    fprintf(stderr, "rtdbd: invalid --vsoa-bind '%s' (need concrete IPv4)\n", optarg);
                    return RTDBD_EXIT_ERROR;
                }
                cfg.vsoa_bind = optarg;
                cfg.enable_vsoa_admin = true;
                cfg.enable_vsoa_peer = true;
            }
            break;
        case 1006:
            cfg.vsoa_port_file = optarg;
            cfg.enable_vsoa_admin = true;
            cfg.enable_vsoa_peer = true;
            break;
        case 1007:
            cfg.vsoa_token_file = optarg;
            cfg.enable_vsoa_admin = true;
            cfg.enable_vsoa_peer = true;
            break;
#endif
        case 1004:
            /* issue #42 评审 P1-1：与旧 CLI 一致，在 supervisor 分支前立即校验；
             * 否则 worker 以退出码 1 失败，supervisor 只对 2/4 停止 respawn 会无限拉起。 */
            if (!rtdbd_peer_addr_valid(optarg)) {
                fprintf(stderr, "rtdbd: invalid --sync-self-addr '%s'\n", optarg);
                return RTDBD_EXIT_ERROR;
            }
            cfg.sync_self_addr = optarg;
            break;
        case 1008:
            cfg.peers_file = optarg;
            break;
        case 1009:
            cfg.sync_node_id = optarg;
            break;
        case 'S': supervise = true; break;
        case 'P': pidfile = optarg; break;
        case 'F': cfg.stats_file = optarg; break;
        case 'D': cfg.delta_file = optarg; break;
        case 'h':
            usage(stdout, argv[0]);
            return RTDBD_EXIT_OK;
        default: break;
        }
    }

    /* 与旧 main 一致的早期校验（supervisor 分支也依赖） */
    if (!cfg.instance || cfg.instance[0] == '\0') {
        fprintf(stderr, "rtdbd: invalid --instance (empty)\n");
        return RTDBD_EXIT_ERROR;
    }
    for (const char* q = cfg.instance; *q; ++q) {
        int okc = (*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') ||
                  (*q >= '0' && *q <= '9') || *q == '_' || *q == '-';
        if (!okc) {
            fprintf(stderr,
                    "rtdbd: invalid --instance '%s' (allowed: [A-Za-z0-9_-])\n", cfg.instance);
            return RTDBD_EXIT_ERROR;
        }
    }
    if (cfg.max_points == 0u || cfg.max_points > RTDBD_MAX_POINTS_LIMIT) {
        fprintf(stderr, "rtdbd: invalid --max-points (must be in [1,%u])\n",
                (unsigned)RTDBD_MAX_POINTS_LIMIT);
        return RTDBD_EXIT_ERROR;
    }
    if (!cfg.socket_path || cfg.socket_path[0] == '\0' ||
        strlen(cfg.socket_path) >= sizeof(((struct sockaddr_un*)0)->sun_path)) {
        fprintf(stderr, "rtdbd: invalid --socket (empty or too long)\n");
        return RTDBD_EXIT_ERROR;
    }
    /* 显式容量参数校验（保留旧退出码 2 与文案；cfg 中 0 = auto） */
    if (has_max_clients && (cfg.max_clients == 0u || cfg.max_clients > (uint32_t)RTDBD_CONF_MAX_CLIENTS)) {
        fprintf(stderr, "rtdbd: invalid max_clients (must be in [1,%u])\n",
                (unsigned)RTDBD_CONF_MAX_CLIENTS);
        return RTDBD_EXIT_CONFIG;
    }
    if (has_initial_clients && (cfg.initial_clients == 0u ||
                                cfg.initial_clients > (uint32_t)RTDBD_CONF_MAX_CLIENTS)) {
        fprintf(stderr, "rtdbd: invalid initial_clients (must be in [1,%u])\n",
                (unsigned)RTDBD_CONF_MAX_CLIENTS);
        return RTDBD_EXIT_CONFIG;
    }
    if (has_max_subs && (cfg.max_subs == 0u || cfg.max_subs > RTDBD_SUB_MAX_PER_CONN)) {
        fprintf(stderr, "rtdbd: invalid --max-subs (must be in [1,%u])\n",
                (unsigned)RTDBD_SUB_MAX_PER_CONN);
        return RTDBD_EXIT_CONFIG;
    }
    if (has_initial_subs && (cfg.initial_subs == 0u ||
                             cfg.initial_subs > RTDBD_SUB_MAX_PER_CONN)) {
        fprintf(stderr, "rtdbd: invalid initial_subs_per_conn (must be in [1,%u])\n",
                (unsigned)RTDBD_SUB_MAX_PER_CONN);
        return RTDBD_EXIT_CONFIG;
    }
    if (has_max_batch && (cfg.max_batch == 0u || cfg.max_batch > RTDBD_BATCH_MAX)) {
        fprintf(stderr, "rtdbd: invalid max_batch (must be in [1,%u])\n",
                (unsigned)RTDBD_BATCH_MAX);
        return RTDBD_EXIT_CONFIG;
    }

#ifdef INDURTDB_OS_LINUX
    if (supervise) {
        return supervise_loop(argc, argv, pidfile, cfg.socket_path);
    }
#else
    /* SylixOS 无 fork/supervisor 实现：CLI 仍解析 -S/-P，但不派生 worker。 */
    (void)supervise;
    (void)pidfile;
#endif

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGUSR1, on_signal);

    rtdbd_runtime_t* rt = NULL;
    int rc = rtdbd_embed_start(&cfg, &rt);
    if (rc != RTDBD_EMBED_OK) {
        return exit_from_status(rc);
    }

    while (!g_stop) {
        if (g_dump_stats) {
            g_dump_stats = 0;
            (void)rtdbd_embed_dump_stats(rt, NULL);
        }
        int pr = rtdbd_embed_poll(rt, -1);
        if (pr != RTDBD_EMBED_OK) break;
    }
    if (g_dump_stats) {
        g_dump_stats = 0;
        (void)rtdbd_embed_dump_stats(rt, NULL);
    }
    (void)rtdbd_embed_stop(rt, false);
    rtdbd_embed_destroy(rt);
    return RTDBD_EXIT_OK;
}
