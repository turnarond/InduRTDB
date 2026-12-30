/**
 * @file test_embed_runtime.cpp
 * @brief issue #42：rtdbd 可嵌入运行时（rtdbd_embed 库目标）集成测试
 *
 * 验证：
 *   - 同进程 start → poll 驱动 UDS PING/HEALTH/WRITE/GET → stop(keep_shm)
 *   - keep_shm 保段后同进程可再次 start/attach，普通 stop 清理段
 *   - normalize_source_ts_ns 选项（默认关闭 / 打开归一化）
 *   - change sink（写成功回调）与 log sink（不改 stdout 默认行为）
 *   - enable_uds=false 不创建 socket
 */
#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" {
#include <indurtdb/indurtdb.h>
#include <rtdbd/protocol.h>
#include <rtdbd/rtdbd_embed.h>
}

namespace {

std::string g_embed_dir = "/tmp";

std::string make_tmp_file(const std::string& name, const std::string& content)
{
    std::string path = g_embed_dir + "/" + name;
    FILE* f = fopen(path.c_str(), "w");
    if (f) {
        fwrite(content.data(), 1, content.size(), f);
        fclose(f);
    }
    return path;
}

std::string uniq(const char* tag)
{
    static int seq = 0;
    char buf[96];
    snprintf(buf, sizeof(buf), "embed_%s_%d_%d", tag, (int)getpid(), ++seq);
    return std::string(buf);
}

std::string policy_for_uid(unsigned long uid)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%lu:*:0:63\n", uid);
    return std::string(buf);
}

const char* kEmbedPointsYaml =
    "points:\n"
    "  - id: 1\n"
    "    name: \"p1\"\n"
    "    type: double\n"
    "    access: 3\n"
    "  - id: 2\n"
    "    name: \"p2\"\n"
    "    type: int32\n"
    "    access: 3\n";

int connect_to(const std::string& sock)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool send_req(int fd, uint16_t opcode, const void* payload, uint32_t len)
{
    rtdbd_req_hdr_t h;
    memset(&h, 0, sizeof(h));
    h.magic       = RTDBD_MAGIC;
    h.version     = RTDBD_PROTO_VERSION;
    h.opcode      = opcode;
    h.payload_len = len;
    if (send(fd, &h, sizeof(h), MSG_NOSIGNAL) != (ssize_t)sizeof(h)) return false;
    if (len > 0 && payload &&
        send(fd, payload, len, MSG_NOSIGNAL) != (ssize_t)len) return false;
    return true;
}

/* 驱动 runtime poll 直到 fd 可读，再读响应头与可选响应体。 */
bool embed_exchange(rtdbd_runtime_t* rt, int fd, uint16_t opcode,
                    const void* payload, uint32_t len,
                    rtdbd_resp_hdr_t* resp, void* body, uint32_t body_cap,
                    uint32_t* body_len)
{
    if (body_len) *body_len = 0;
    if (!send_req(fd, opcode, payload, len)) return false;

    for (int i = 0; i < 1000; ++i) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) break;
        int rc = rtdbd_embed_poll(rt, 2);
        if (rc != RTDBD_EMBED_OK) return false;
    }
    if (recv(fd, resp, sizeof(*resp), MSG_WAITALL) != (ssize_t)sizeof(*resp)) return false;
    if (resp->payload_len > 0) {
        if (body_cap < resp->payload_len) return false;
        if (body) {
            /* 响应体与头在同一次 poll 内发送；驱动到可读完为止。 */
            size_t got = 0;
            while (got < resp->payload_len) {
                ssize_t n = recv(fd, (char*)body + got, resp->payload_len - got, MSG_DONTWAIT);
                if (n > 0) { got += (size_t)n; continue; }
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    if (rtdbd_embed_poll(rt, 2) != RTDBD_EMBED_OK) return false;
                    continue;
                }
                return false;
            }
        }
        if (body_len) *body_len = resp->payload_len;
    }
    return true;
}

struct ChangeCapture {
    std::vector<rtdbd_embed_change_t> events;
};

void on_change(void* ctx, const rtdbd_embed_change_t* ch)
{
    if (ctx && ch) static_cast<ChangeCapture*>(ctx)->events.push_back(*ch);
}

struct LogCapture {
    std::vector<std::string> lines;
};

void on_log(void* ctx, int level, const char* msg)
{
    (void)level;
    if (ctx && msg) static_cast<LogCapture*>(ctx)->lines.push_back(msg);
}

/* 配置 + 生命周期 RAII，确保断言失败时也能 stop/destroy 并清理段/socket。 */
struct EmbedEnv {
    rtdbd_embed_cfg_t cfg;
    rtdbd_runtime_t*   rt = nullptr;
    std::string        tag;
    std::string        sock;
    std::string        instance;
    std::string        policy_path;
    std::string        config_path;

    explicit EmbedEnv(const char* tag_in) : tag(uniq(tag_in))
    {
        rtdbd_embed_cfg_init(&cfg);
        instance    = tag;
        sock        = g_embed_dir + "/" + tag + ".sock";
        policy_path = make_tmp_file(tag + "_policy.txt",
                                    policy_for_uid((unsigned long)getuid()));
        config_path = make_tmp_file(tag + "_points.yaml", kEmbedPointsYaml);
        cfg.instance    = instance.c_str();
        cfg.socket_path = sock.c_str();
        cfg.policy_path = policy_path.c_str();
        cfg.config_path = config_path.c_str();
        cfg.max_points  = 64;
        unlink(sock.c_str());
        shm_unlink(("/indurtdb_" + instance).c_str());
    }

    ~EmbedEnv()
    {
        if (rt) {
            if (rtdbd_embed_health(rt, nullptr) >= 0) {
                (void)rtdbd_embed_stop(rt, false);
            }
            rtdbd_embed_destroy(rt);
            rt = nullptr;
        }
        unlink(sock.c_str());
        unlink(policy_path.c_str());
        unlink(config_path.c_str());
        shm_unlink(("/indurtdb_" + instance).c_str());
    }

    int start()
    {
        return rtdbd_embed_start(&cfg, &rt);
    }
};

bool write_point(rtdbd_runtime_t* rt, int fd, uint32_t id, uint8_t type,
                 uint64_t value_bits, uint64_t source_ts,
                 uint16_t expected_st = RTDBD_ST_OK)
{
    rtdbd_write_req_t w;
    memset(&w, 0, sizeof(w));
    w.point_id     = id;
    w.type         = type;
    w.value_bits   = value_bits;
    w.source_ts_ns = source_ts;
    rtdbd_resp_hdr_t resp;
    if (!embed_exchange(rt, fd, RTDBD_OP_WRITE, &w, sizeof(w), &resp, nullptr, 0, nullptr)) {
        return false;
    }
    if (resp.status != expected_st) {
        fprintf(stderr, "write_point status=%u expected=%u\n",
                (unsigned)resp.status, (unsigned)expected_st);
        return false;
    }
    return true;
}

bool get_point(rtdbd_runtime_t* rt, int fd, uint32_t id, rtdbd_get_resp_t* out)
{
    rtdbd_get_req_t q;
    q.point_id = id;
    rtdbd_resp_hdr_t resp;
    uint32_t blen = 0;
    if (!embed_exchange(rt, fd, RTDBD_OP_GET, &q, sizeof(q), &resp,
                        out, sizeof(*out), &blen)) {
        return false;
    }
    if (resp.status != RTDBD_ST_OK || blen != sizeof(*out)) {
        fprintf(stderr, "get_point status=%u blen=%u\n", (unsigned)resp.status, (unsigned)blen);
        return false;
    }
    return true;
}

TEST(EmbedRuntime, StartPollUdsWriteReadHealth)
{
    EmbedEnv env("basic");
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);
    ASSERT_NE(env.rt, nullptr);

    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0) << "start 后应立即监听配置的 UDS socket";

    /* PING */
    rtdbd_resp_hdr_t resp;
    ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_PING, nullptr, 0, &resp,
                               nullptr, 0, nullptr));
    EXPECT_EQ(resp.status, RTDBD_ST_OK);

    /* HEALTH（协议响应）*/
    rtdbd_health_t hw;
    memset(&hw, 0, sizeof(hw));
    uint32_t blen = 0;
    ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_HEALTH, nullptr, 0, &resp,
                               &hw, sizeof(hw), &blen));
    EXPECT_EQ(resp.status, RTDBD_ST_OK);
    EXPECT_EQ(blen, sizeof(hw));
    EXPECT_EQ(hw.health, (uint32_t)RTDBD_HEALTH_OK);

    /* WRITE 点 1 (double 12.5) */
    double v = 12.5;
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(v));
    ASSERT_TRUE(write_point(env.rt, fd, 1, RTDBD_TYPE_DOUBLE, bits, 0));
    ASSERT_EQ(changes.events.size(), 1u);
    EXPECT_EQ(changes.events[0].point_id, 1u);
    EXPECT_EQ(changes.events[0].type, (uint8_t)RTDBD_TYPE_DOUBLE);
    EXPECT_EQ(changes.events[0].quality, (uint8_t)INDURTDB_QUALITY_GOOD);
    EXPECT_EQ(changes.events[0].source_ts_ns, 0u);
    EXPECT_GT(changes.events[0].timestamp_ns, 0u);
    double ev = 0.0;
    memcpy(&ev, &changes.events[0].value_bits, sizeof(ev));
    EXPECT_DOUBLE_EQ(ev, 12.5);

    /* GET 读回 */
    rtdbd_get_resp_t g;
    memset(&g, 0, sizeof(g));
    ASSERT_TRUE(get_point(env.rt, fd, 1, &g));
    double gv = 0.0;
    memcpy(&gv, &g.value_bits, sizeof(gv));
    EXPECT_DOUBLE_EQ(gv, 12.5);
    EXPECT_EQ(g.source_ts_ns, 0u);
    EXPECT_EQ(g.quality, (uint8_t)INDURTDB_QUALITY_GOOD);

    /* embed health API */
    rtdbd_health_t hs;
    memset(&hs, 0, sizeof(hs));
    ASSERT_EQ(rtdbd_embed_health(env.rt, &hs), RTDBD_EMBED_OK);
    EXPECT_EQ(hs.health, (uint32_t)RTDBD_HEALTH_OK);

    /* 显式 stats dump API（替代 SIGUSR1） */
    std::string stats_path = g_embed_dir + "/" + env.tag + "_stats.txt";
    unlink(stats_path.c_str());
    ASSERT_EQ(rtdbd_embed_dump_stats(env.rt, stats_path.c_str()), RTDBD_EMBED_OK);
    struct stat sst;
    ASSERT_EQ(stat(stats_path.c_str(), &sst), 0);
    EXPECT_GT(sst.st_size, 0);
    unlink(stats_path.c_str());

    /* stop(keep=false) 清理 socket 与 shm 段；stop 幂等 */
    close(fd);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    EXPECT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    struct stat st;
    EXPECT_NE(stat(env.sock.c_str(), &st), 0);
    int sfd = shm_open(("/indurtdb_" + env.instance).c_str(), O_RDONLY, 0);
    EXPECT_EQ(sfd, -1);
    if (sfd >= 0) close(sfd);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, UdsListBatchAndDeniedWriteNoChangeEvent)
{
    EmbedEnv env("batch");
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);
    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);

    /* LIST 全部点位：2 个点（id 1/2） */
    rtdbd_list_req_t lr;
    memset(&lr, 0, sizeof(lr));
    lr.max = 0;
    lr.offset = 0;
    lr.partition = RTDBD_PARTITION_ALL;
    rtdbd_resp_hdr_t resp;
    std::vector<uint8_t> lbuf(4096);
    uint32_t llen = 0;
    ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_LIST, &lr, sizeof(lr), &resp,
                               lbuf.data(), (uint32_t)lbuf.size(), &llen));
    ASSERT_EQ(resp.status, RTDBD_ST_OK);
    ASSERT_EQ(llen % sizeof(rtdbd_point_info_t), 0u);
    ASSERT_EQ(llen / sizeof(rtdbd_point_info_t), 2u);
    rtdbd_point_info_t infos[2];
    memcpy(infos, lbuf.data(), sizeof(infos));
    EXPECT_EQ(infos[0].point_id, 1u);
    EXPECT_EQ(infos[1].point_id, 2u);

    /* BATCH_WRITE 两点 */
    std::vector<rtdbd_write_req_t> writes(2);
    memset(writes.data(), 0, writes.size() * sizeof(writes[0]));
    int32_t iv1 = 111, iv2 = 222;
    writes[0].point_id = 1;
    writes[0].type = RTDBD_TYPE_DOUBLE;
    double dv = 3.5;
    memcpy(&writes[0].value_bits, &dv, sizeof(dv));
    writes[0].source_ts_ns = 100;
    writes[1].point_id = 2;
    writes[1].type = RTDBD_TYPE_INT32;
    memcpy(&writes[1].value_bits, &iv2, sizeof(iv2));
    writes[1].source_ts_ns = 200;
    (void)iv1;
    std::vector<uint8_t> wpayload(4 + writes.size() * sizeof(rtdbd_write_req_t));
    uint32_t wcount = (uint32_t)writes.size();
    memcpy(wpayload.data(), &wcount, 4);
    memcpy(wpayload.data() + 4, writes.data(),
           writes.size() * sizeof(rtdbd_write_req_t));
    std::vector<uint8_t> wresp(4 + 2 * sizeof(rtdbd_batch_write_item_t));
    uint32_t wlen = 0;
    ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_BATCH_WRITE, wpayload.data(),
                               (uint32_t)wpayload.size(), &resp,
                               wresp.data(), (uint32_t)wresp.size(), &wlen));
    ASSERT_EQ(resp.status, RTDBD_ST_OK);
    ASSERT_EQ(wlen, wresp.size());
    uint32_t out_n = 0;
    memcpy(&out_n, wresp.data(), 4);
    ASSERT_EQ(out_n, 2u);
    rtdbd_batch_write_item_t witems[2];
    memcpy(witems, wresp.data() + 4, sizeof(witems));
    EXPECT_EQ(witems[0].status, RTDBD_ST_OK);
    EXPECT_EQ(witems[1].status, RTDBD_ST_OK);
    ASSERT_EQ(changes.events.size(), 2u);
    EXPECT_EQ(changes.events[0].point_id, 1u);
    EXPECT_EQ(changes.events[0].source_ts_ns, 100u);
    EXPECT_EQ(changes.events[1].point_id, 2u);
    EXPECT_EQ(changes.events[1].source_ts_ns, 200u);

    /* BATCH_READ 读回两点 */
    std::vector<uint8_t> rpayload(4 + 2 * 4);
    uint32_t rcount = 2;
    uint32_t rids[2] = { 1, 2 };
    memcpy(rpayload.data(), &rcount, 4);
    memcpy(rpayload.data() + 4, rids, sizeof(rids));
    std::vector<uint8_t> rresp(4 + 2 * sizeof(rtdbd_batch_read_item_t));
    uint32_t rlen = 0;
    ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_BATCH_READ, rpayload.data(),
                               (uint32_t)rpayload.size(), &resp,
                               rresp.data(), (uint32_t)rresp.size(), &rlen));
    ASSERT_EQ(resp.status, RTDBD_ST_OK);
    ASSERT_EQ(rlen, rresp.size());
    memcpy(&out_n, rresp.data(), 4);
    ASSERT_EQ(out_n, 2u);
    rtdbd_batch_read_item_t ritems[2];
    memcpy(ritems, rresp.data() + 4, sizeof(ritems));
    EXPECT_EQ(ritems[0].status, RTDBD_ST_OK);
    EXPECT_EQ(ritems[1].status, RTDBD_ST_OK);
    double rv = 0.0;
    memcpy(&rv, &ritems[0].value.value_bits, sizeof(rv));
    EXPECT_DOUBLE_EQ(rv, 3.5);
    int32_t ri = 0;
    memcpy(&ri, &ritems[1].value.value_bits, sizeof(ri));
    EXPECT_EQ(ri, 222);

    close(fd);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, DeniedWriteDoesNotEmitChangeEvent)
{
    EmbedEnv env("denied");
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    /* 策略只允许另一个 uid：当前连接 SO_PEERCRED 应被 DENIED。 */
    unsigned long other = (getuid() == 0) ? 12345ul : 0ul;
    char pol[128];
    snprintf(pol, sizeof(pol), "%lu:*:0:63\n", other);
    std::string denied_pol = make_tmp_file(env.tag + "_denied_pol.txt", pol);
    env.cfg.policy_path = denied_pol.c_str();
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);

    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);
    int32_t v = 1;
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(v));
    ASSERT_TRUE(write_point(env.rt, fd, 2, RTDBD_TYPE_INT32, bits, 0,
                            RTDBD_ST_DENIED));
    EXPECT_TRUE(changes.events.empty()) << "鉴权拒绝不得触发 change sink";

    close(fd);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    unlink(denied_pol.c_str());
}

static int count_open_fds()
{
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (readdir(d) != nullptr) ++n;
    closedir(d);
    return n;
}

TEST(EmbedRuntime, RepeatedStartStopDoesNotLeakFds)
{
    EmbedEnv env("restart");
    const int before = count_open_fds();
    ASSERT_GE(before, 0);
    for (int i = 0; i < 8; ++i) {
        ASSERT_EQ(env.start(), RTDBD_EMBED_OK) << "iteration " << i;
        int fd = connect_to(env.sock);
        ASSERT_GE(fd, 0) << "iteration " << i;
        rtdbd_resp_hdr_t resp;
        ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_PING, nullptr, 0,
                                   &resp, nullptr, 0, nullptr));
        close(fd);
        ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
        rtdbd_embed_destroy(env.rt);
        env.rt = nullptr;
    }
    const int after = count_open_fds();
    EXPECT_EQ(after, before) << "start/stop 循环后 fd 数必须回到基线";
}

TEST(EmbedRuntime, KeepShmStopThenRestartAndAttach)
{
    EmbedEnv env("keep");
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);

    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);
    double v = 7.25;
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(v));
    ASSERT_TRUE(write_point(env.rt, fd, 1, RTDBD_TYPE_DOUBLE, bits, 0));
    close(fd);

    /* 保段 stop：段必须仍在 */
    ASSERT_EQ(rtdbd_embed_stop(env.rt, true), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    int sfd = shm_open(("/indurtdb_" + env.instance).c_str(), O_RDONLY, 0);
    ASSERT_GE(sfd, 0) << "keep_shm=true 时不得 shm_unlink 段";
    close(sfd);

    /* 同进程再次 start：应 attach 既有段并读回原值 */
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);
    fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);
    rtdbd_get_resp_t g;
    memset(&g, 0, sizeof(g));
    ASSERT_TRUE(get_point(env.rt, fd, 1, &g));
    double gv = 0.0;
    memcpy(&gv, &g.value_bits, sizeof(gv));
    EXPECT_DOUBLE_EQ(gv, 7.25);
    close(fd);

    /* 普通 stop 清理段 */
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    sfd = shm_open(("/indurtdb_" + env.instance).c_str(), O_RDONLY, 0);
    EXPECT_EQ(sfd, -1);
    if (sfd >= 0) close(sfd);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, NormalizeSourceTimestampOption)
{
    EmbedEnv env("norm");
    env.cfg.normalize_source_ts_ns = true;
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);

    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);
    int32_t v = 123;
    uint64_t bits = 0;
    memcpy(&bits, &v, sizeof(v));
    ASSERT_TRUE(write_point(env.rt, fd, 2, RTDBD_TYPE_INT32, bits, 0));

    rtdbd_get_resp_t g;
    memset(&g, 0, sizeof(g));
    ASSERT_TRUE(get_point(env.rt, fd, 2, &g));
    EXPECT_NE(g.source_ts_ns, 0u) << "normalize_source_ts_ns=true 时 0 时间戳应归一化为墙钟";
    /* 墙钟合理性（2024 年之后） */
    EXPECT_GT(g.source_ts_ns, 1700000000000000000ull);
    ASSERT_EQ(changes.events.size(), 1u);
    EXPECT_EQ(changes.events[0].source_ts_ns, g.source_ts_ns);

    close(fd);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, LogSinkAndDisableUds)
{
    EmbedEnv env("nouds");
    LogCapture logs;
    env.cfg.enable_uds = false;
    env.cfg.log_fn = on_log;
    env.cfg.log_ctx = &logs;

    /* 捕获 stdout/stderr：设置 log_fn 后运行时不得向宿主控制台输出日志。 */
    int capfd[2];
    ASSERT_EQ(pipe(capfd), 0);
    int saved_out = dup(STDOUT_FILENO);
    int saved_err = dup(STDERR_FILENO);
    ASSERT_GE(saved_out, 0);
    ASSERT_GE(saved_err, 0);
    fflush(stdout);
    fflush(stderr);
    ASSERT_EQ(dup2(capfd[1], STDOUT_FILENO), STDOUT_FILENO);
    ASSERT_EQ(dup2(capfd[1], STDERR_FILENO), STDERR_FILENO);
    close(capfd[1]);

    int rc_start = env.start();
    int rc_poll = RTDBD_EMBED_OK;
    if (rc_start == RTDBD_EMBED_OK) {
        for (int i = 0; i < 3; ++i) {
            rc_poll = rtdbd_embed_poll(env.rt, 1);
            if (rc_poll != RTDBD_EMBED_OK) break;
        }
    }
    int rc_stop = RTDBD_EMBED_ERR_ARG;
    if (env.rt) rc_stop = rtdbd_embed_stop(env.rt, false);

    fflush(stdout);
    fflush(stderr);
    ASSERT_EQ(dup2(saved_out, STDOUT_FILENO), STDOUT_FILENO);
    ASSERT_EQ(dup2(saved_err, STDERR_FILENO), STDERR_FILENO);
    close(saved_out);
    close(saved_err);
    std::string captured;
    char cbuf[256];
    ssize_t rn = 0;
    while ((rn = read(capfd[0], cbuf, sizeof(cbuf))) > 0) captured.append(cbuf, (size_t)rn);
    close(capfd[0]);

    ASSERT_EQ(rc_start, RTDBD_EMBED_OK);
    ASSERT_EQ(rc_poll, RTDBD_EMBED_OK);
    ASSERT_EQ(rc_stop, RTDBD_EMBED_OK);
    EXPECT_TRUE(captured.empty()) << "log_fn 设置后不应写 stdout/stderr: " << captured;
    struct stat st;
    EXPECT_NE(stat(env.sock.c_str(), &st), 0) << "enable_uds=false 不应创建 socket";
    EXPECT_FALSE(logs.lines.empty()) << "log_fn 应收到运行时日志";

    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, SyncYamlOverlayAndCliPrecedence)
{
    EmbedEnv env("syncyaml");
    std::string yaml = "sync:\n"
                       "  node_id: yamlNode\n"
                       "  self_addr: not-an-ip\n" +
                       std::string(kEmbedPointsYaml);
    std::string sync_cfg = make_tmp_file(env.tag + "_sync.yaml", yaml);
    LogCapture logs;
    env.cfg.config_path = sync_cfg.c_str();
    env.cfg.log_fn = on_log;
    env.cfg.log_ctx = &logs;
    /* CLI/embed 显式字段优先：覆盖 YAML 中非法的 self_addr。 */
    env.cfg.sync_self_addr = "127.0.0.1";
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);
    bool saw_node = false;
    for (const auto& line : logs.lines) {
        if (line.find("node_id=yamlNode") != std::string::npos) saw_node = true;
    }
    EXPECT_TRUE(saw_node) << "YAML sync.node_id 必须先生效再绑定 epoch node";

    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    unlink(sync_cfg.c_str());
}

TEST(EmbedRuntime, SyncYamlInvalidSelfAddrRejected)
{
    EmbedEnv env("syncbadaddr");
    std::string yaml = "sync:\n"
                       "  self_addr: not-an-ip\n" +
                       std::string(kEmbedPointsYaml);
    std::string sync_cfg = make_tmp_file(env.tag + "_syncbad.yaml", yaml);
    env.cfg.config_path = sync_cfg.c_str();
    int rc = env.start();
    EXPECT_EQ(rc, RTDBD_EMBED_ERR_CONFIG);
    EXPECT_EQ(env.rt, nullptr);
    unlink(sync_cfg.c_str());
}

TEST(EmbedRuntime, SyncUnsupportedKeyFailsConfig)
{
    EmbedEnv env("syncunsup");
    std::string yaml = "sync:\n"
                       "  listen: 0.0.0.0\n" +
                       std::string(kEmbedPointsYaml);
    std::string sync_cfg = make_tmp_file(env.tag + "_syncunsup.yaml", yaml);
    env.cfg.config_path = sync_cfg.c_str();
    EXPECT_EQ(env.start(), RTDBD_EMBED_ERR_CONFIG);
    EXPECT_EQ(env.rt, nullptr);
    unlink(sync_cfg.c_str());
}

#ifndef INDURTDB_ENABLE_VSOA
TEST(EmbedRuntime, SyncEnabledTrueWithoutVsoaFailsConfig)
{
    EmbedEnv env("syncenoff");
    std::string yaml = "sync:\n"
                       "  enabled: true\n" +
                       std::string(kEmbedPointsYaml);
    std::string sync_cfg = make_tmp_file(env.tag + "_syncen.yaml", yaml);
    env.cfg.config_path = sync_cfg.c_str();
    EXPECT_EQ(env.start(), RTDBD_EMBED_ERR_CONFIG);
    EXPECT_EQ(env.rt, nullptr);
    unlink(sync_cfg.c_str());
}
#endif

#ifdef INDURTDB_ENABLE_VSOA
TEST(EmbedRuntime, VsoaAdminPeerEmbedStartPollStop)
{
    EmbedEnv env("vsoa");
    env.cfg.enable_uds = false;
    env.cfg.enable_vsoa_admin = true;
    env.cfg.enable_vsoa_peer = true;
    env.cfg.vsoa_port = 0;
    env.cfg.vsoa_peer_port = (uint16_t)(30000u + (unsigned)(getpid() % 20000));
    std::string admin_pf = g_embed_dir + "/" + env.tag + "_admin.port";
    std::string peer_pf  = g_embed_dir + "/" + env.tag + "_peer.port";
    unlink(admin_pf.c_str());
    unlink(peer_pf.c_str());
    env.cfg.vsoa_port_file = admin_pf.c_str();
    env.cfg.vsoa_peer_port_file = peer_pf.c_str();

    const int before = count_open_fds();
    ASSERT_GE(before, 0);
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);
    for (int i = 0; i < 3; ++i) {
        ASSERT_EQ(rtdbd_embed_poll(env.rt, 1), RTDBD_EMBED_OK);
    }
    struct stat st;
    EXPECT_EQ(stat(admin_pf.c_str(), &st), 0) << "admin 端口文件应写入";
    EXPECT_EQ(stat(peer_pf.c_str(), &st), 0) << "peer 端口文件应写入";
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    EXPECT_NE(stat(admin_pf.c_str(), &st), 0) << "stop 应清理自己的端口文件";
    EXPECT_NE(stat(peer_pf.c_str(), &st), 0) << "stop 应清理自己的端口文件";
    EXPECT_EQ(count_open_fds(), before) << "VSOA 嵌入 start/stop 不得泄漏 fd";
    unlink(admin_pf.c_str());
    unlink(peer_pf.c_str());
}

TEST(EmbedRuntime, VsoaInvalidBindRejectedBeforeStart)
{
    EmbedEnv env("vsoabadbind");
    env.cfg.enable_uds = false;
    env.cfg.enable_vsoa_admin = true;
    env.cfg.vsoa_bind = "0.0.0.0";
    EXPECT_EQ(env.start(), RTDBD_EMBED_ERR_ARG);
    EXPECT_EQ(env.rt, nullptr);
}
#endif

TEST(EmbedRuntime, SignalDispositionUntouchedAndClosedPeerNoSigpipe)
{
    struct sigaction old_pipe;
    ASSERT_EQ(sigaction(SIGPIPE, nullptr, &old_pipe), 0);
    struct sigaction dfl;
    memset(&dfl, 0, sizeof(dfl));
    dfl.sa_handler = SIG_DFL;
    ASSERT_EQ(sigaction(SIGPIPE, &dfl, nullptr), 0);

    EmbedEnv env("sigpipe");
    ASSERT_EQ(env.start(), RTDBD_EMBED_OK);

    /* 运行时不得安装任何信号处理：SIGPIPE 仍为 SIG_DFL。 */
    struct sigaction now;
    ASSERT_EQ(sigaction(SIGPIPE, nullptr, &now), 0);
    EXPECT_EQ(now.sa_handler, SIG_DFL);

    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);
    ASSERT_TRUE(send_req(fd, RTDBD_OP_PING, nullptr, 0));
    /* 在对端处理前关闭：服务端向失效 socket 写响应不得触发 SIGPIPE 杀死宿主。 */
    close(fd);
    for (int i = 0; i < 10; ++i) {
        ASSERT_EQ(rtdbd_embed_poll(env.rt, 1), RTDBD_EMBED_OK);
    }
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;

    sigaction(SIGPIPE, &old_pipe, nullptr);
}

TEST(EmbedRuntime, StartRejectsBadConfig)
{
    EmbedEnv env("badcfg");
    env.cfg.instance = nullptr;
    rtdbd_runtime_t* rt = nullptr;
    int rc = rtdbd_embed_start(&env.cfg, &rt);
    EXPECT_NE(rc, RTDBD_EMBED_OK);
    EXPECT_EQ(rt, nullptr);
}

/* ---- issue #44：宿主数据面 / 目录 / 唤醒 / 能力内省 ---- */

static rtdbd_embed_point_def_t make_def(const char* name, uint32_t id,
                                        uint8_t type, uint8_t access = 3,
                                        uint32_t partition = 0)
{
    rtdbd_embed_point_def_t d;
    memset(&d, 0, sizeof(d));
    strncpy(d.name, name, sizeof(d.name) - 1u);
    d.point_id  = id;
    d.partition = partition;
    d.type      = type;
    d.access    = access;
    return d;
}

static rtdbd_embed_write_req_t make_wreq(uint32_t id, uint8_t type,
                                         uint64_t bits, uint64_t source_ts,
                                         uint32_t uid, uint32_t partition = 0)
{
    rtdbd_embed_write_req_t w;
    memset(&w, 0, sizeof(w));
    w.point_id     = id;
    w.type         = type;
    w.value_bits   = bits;
    w.source_ts_ns = source_ts;
    w.uid          = uid;
    w.partition    = partition;
    return w;
}

static uint64_t double_bits(double v)
{
    uint64_t b = 0;
    memcpy(&b, &v, sizeof(v));
    return b;
}

TEST(EmbedRuntime, CapsAbiAndStructLayout)
{
    EXPECT_GE(RTDBD_EMBED_ABI_VERSION, 2u);
    EXPECT_EQ(sizeof(rtdbd_embed_change_t), 72u);
    EXPECT_EQ(offsetof(rtdbd_embed_change_t, source_ts_ns), 24u);
    EXPECT_EQ(offsetof(rtdbd_embed_change_t, value_str), 32u);
    EXPECT_EQ(offsetof(rtdbd_embed_change_t, source), 64u);
    EXPECT_EQ(sizeof(rtdbd_embed_write_req_t), 64u);
    EXPECT_EQ(sizeof(rtdbd_embed_write_resp_t), 32u);
    EXPECT_EQ(sizeof(rtdbd_embed_point_def_t), 76u);
    EXPECT_EQ(sizeof(rtdbd_embed_catalog_diff_t), 156u);

    const uint64_t caps = rtdbd_embed_capabilities(nullptr);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_UDS, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_NORMALIZE_TS, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_STRING, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_READ, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_BATCH_READ, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_LIST, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_META, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_FIND_BY_NAME, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_DISPATCH_WRITE, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_CATALOG, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_WAKEUP, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_CHANGE_SOURCE, 0u);
#ifdef INDURTDB_ENABLE_VSOA
    EXPECT_NE(caps & RTDBD_EMBED_CAP_VSOA, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_VSOA_ADMIN, 0u);
    EXPECT_NE(caps & RTDBD_EMBED_CAP_VSOA_PEER, 0u);
#else
    EXPECT_EQ(caps & RTDBD_EMBED_CAP_VSOA, 0u);
    EXPECT_EQ(caps & RTDBD_EMBED_CAP_VSOA_ADMIN, 0u);
    EXPECT_EQ(caps & RTDBD_EMBED_CAP_VSOA_PEER, 0u);
#endif
    EXPECT_STREQ(rtdbd_embed_result_strerror(RTDBD_EMBED_RESULT_OK), "ok");
    EXPECT_STRNE(rtdbd_embed_result_strerror(RTDBD_EMBED_RESULT_NOT_FOUND), "");
}

TEST(EmbedRuntime, PrepareCatalogRegisterStartDataPlane)
{
    EmbedEnv env("hostdp");
    env.cfg.config_path = nullptr;
    env.cfg.max_points  = 64;
    env.cfg.normalize_source_ts_ns = true;
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    const uint32_t uid = (uint32_t)getuid();
    char all_pol_text[96];
    snprintf(all_pol_text, sizeof(all_pol_text), "%u:*:0:4294967295\n",
             (unsigned)uid);
    std::string all_pol = make_tmp_file(env.tag + "_all_policy.txt", all_pol_text);
    env.cfg.policy_path = all_pol.c_str();

    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    ASSERT_NE(env.rt, nullptr);
    struct stat st;
    EXPECT_NE(stat(env.sock.c_str(), &st), 0) << "prepare 阶段不得绑定 UDS";
    EXPECT_EQ(rtdbd_embed_poll(env.rt, 0), RTDBD_EMBED_ERR_STATE);
    EXPECT_EQ(rtdbd_embed_wakeup(env.rt), RTDBD_EMBED_ERR_STATE);

    std::vector<rtdbd_embed_point_def_t> defs;
    defs.push_back(make_def("t0_bool",   0, RTDBD_TYPE_BOOL, 3));
    defs.push_back(make_def("t1_int32",  1, RTDBD_TYPE_INT32, 3));
    defs.push_back(make_def("t2_double", 2, RTDBD_TYPE_DOUBLE, 3));
    defs.push_back(make_def("t3_string", 3, RTDBD_TYPE_STRING, 3));
    defs.push_back(make_def("t4_int64",  4, RTDBD_TYPE_INT64, 3));
    defs.push_back(make_def("t5_uint32", 5, RTDBD_TYPE_UINT32, 3));
    defs.push_back(make_def("t6_float",  6, RTDBD_TYPE_FLOAT, 3));
    defs.push_back(make_def("t7_ro",     7, RTDBD_TYPE_DOUBLE, 1));
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, defs.data(), defs.size()),
              RTDBD_EMBED_RESULT_OK);

    /* prepared 状态允许只读查询，写返回 NOT_READY */
    rtdbd_get_resp_t rd;
    memset(&rd, 0, sizeof(rd));
    EXPECT_EQ(rtdbd_embed_read(env.rt, 0, &rd), RTDBD_EMBED_RESULT_OK);
    rtdbd_embed_write_req_t preq = make_wreq(2, RTDBD_TYPE_DOUBLE,
                                             double_bits(1.0), 0, uid);
    rtdbd_embed_write_resp_t presp;
    memset(&presp, 0, sizeof(presp));
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &preq, 1, &presp),
              RTDBD_EMBED_RESULT_NOT_READY);
    EXPECT_EQ(presp.status, 0u);

    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
    EXPECT_EQ(stat(env.sock.c_str(), &st), 0) << "start_prepared 后应启动 UDS";

    int ufd = connect_to(env.sock);
    ASSERT_GE(ufd, 0);
    rtdbd_resp_hdr_t uresp;
    ASSERT_TRUE(embed_exchange(env.rt, ufd, RTDBD_OP_PING, nullptr, 0,
                               &uresp, nullptr, 0, nullptr));
    EXPECT_EQ(uresp.status, RTDBD_ST_OK);
    close(ufd);

    /* 单点 double 写（source=0 归一化） */
    rtdbd_embed_write_req_t w = make_wreq(2, RTDBD_TYPE_DOUBLE,
                                          double_bits(42.5), 0, uid);
    rtdbd_embed_write_resp_t wr;
    memset(&wr, 0, sizeof(wr));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, 1, &wr), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(wr.status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.point_id, 2u);
    EXPECT_GT(wr.effective_source_ts_ns, 1700000000000000000ull);
    EXPECT_GT(wr.timestamp_ns, 0u);
    EXPECT_EQ(wr.type, (uint8_t)RTDBD_TYPE_DOUBLE);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(wr.quality), INDURTDB_QUALITY_GOOD);
    ASSERT_EQ(changes.events.size(), 1u);
    EXPECT_EQ(changes.events[0].point_id, 2u);
    EXPECT_EQ(changes.events[0].source, (uint8_t)RTDBD_EMBED_CHANGE_SRC_DISPATCH);
    EXPECT_EQ(changes.events[0].value_str[0], '\0');
    EXPECT_EQ(changes.events[0].value_len, 0u);
    double evd = 0.0;
    memcpy(&evd, &changes.events[0].value_bits, sizeof(evd));
    EXPECT_DOUBLE_EQ(evd, 42.5);
    EXPECT_EQ(changes.events[0].source_ts_ns, wr.effective_source_ts_ns);
    const uint64_t eff2 = wr.effective_source_ts_ns;

    /* string 写与变更事件 */
    rtdbd_embed_write_req_t ws = make_wreq(3, RTDBD_TYPE_STRING, 0,
                                           5555u, uid);
    strcpy(ws.value_str, "hello-rtdb");
    memset(&wr, 0, sizeof(wr));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &ws, 1, &wr), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(wr.status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.effective_source_ts_ns, 5555u);
    EXPECT_EQ(wr.type, (uint8_t)RTDBD_TYPE_STRING);
    ASSERT_EQ(changes.events.size(), 2u);
    EXPECT_STREQ(changes.events[1].value_str, "hello-rtdb");
    EXPECT_EQ(changes.events[1].value_len, (uint8_t)10);
    EXPECT_EQ(changes.events[1].value_bits, 0u);
    EXPECT_EQ(changes.events[1].source, (uint8_t)RTDBD_EMBED_CHANGE_SRC_DISPATCH);
    EXPECT_EQ(changes.events[1].source_ts_ns, 5555u);

    /* 批量写：部分成功、逐项错误区分 */
    std::vector<rtdbd_embed_write_req_t> batch;
    batch.push_back(make_wreq(0, RTDBD_TYPE_BOOL, 1u, 11u, uid));
    int32_t iv = -77;
    uint64_t ibits = 0;
    memcpy(&ibits, &iv, sizeof(iv));
    batch.push_back(make_wreq(1, RTDBD_TYPE_INT32, ibits, 22u, uid));
    batch.push_back(make_wreq(2, RTDBD_TYPE_INT32, ibits, 33u, uid)); /* 类型错 */
    int64_t i64 = -1234567890123LL;
    uint64_t i64b = 0;
    memcpy(&i64b, &i64, sizeof(i64));
    batch.push_back(make_wreq(4, RTDBD_TYPE_INT64, i64b, 44u, uid));
    uint32_t u32 = 3000000000u;
    uint64_t u32b = 0;
    memcpy(&u32b, &u32, sizeof(u32));
    batch.push_back(make_wreq(5, RTDBD_TYPE_UINT32, u32b, 55u, uid));
    float fv = 1.25f;
    uint64_t fbits = 0;
    memcpy(&fbits, &fv, sizeof(fv));
    batch.push_back(make_wreq(6, RTDBD_TYPE_FLOAT, fbits, 66u, uid));
    std::vector<rtdbd_embed_write_resp_t> bres(batch.size());
    memset(bres.data(), 0, bres.size() * sizeof(bres[0]));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, batch.data(), batch.size(),
                                         bres.data()),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(bres[0].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(bres[1].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(bres[2].status, RTDBD_EMBED_RESULT_TYPE_MISMATCH);
    EXPECT_EQ(bres[3].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(bres[4].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(bres[5].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(changes.events.size(), 7u); /* 2 + 6 批次中 5 个成功 */

    /* 只读 / 未注册 / 越界 / 策略拒绝 / string 超长 */
    rtdbd_embed_write_req_t ro = make_wreq(7, RTDBD_TYPE_DOUBLE,
                                           double_bits(1.0), 1u, uid);
    memset(&wr, 0, sizeof(wr));
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &ro, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_READ_ONLY);
    rtdbd_embed_write_req_t unreg = make_wreq(10, RTDBD_TYPE_DOUBLE,
                                              double_bits(1.0), 1u, uid);
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &unreg, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_UNREGISTERED);
    rtdbd_embed_write_req_t oor = make_wreq(999, RTDBD_TYPE_DOUBLE,
                                            double_bits(1.0), 1u, uid);
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &oor, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_NOT_FOUND);
    rtdbd_embed_write_req_t denied = make_wreq(2, RTDBD_TYPE_DOUBLE,
                                               double_bits(1.0), 1u, uid + 1u);
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &denied, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_DENIED);
    rtdbd_embed_write_req_t toolong = make_wreq(3, RTDBD_TYPE_STRING, 0, 1u, uid);
    memset(toolong.value_str, 'x', sizeof(toolong.value_str));
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &toolong, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_STRING_TOO_LONG);
    EXPECT_EQ(changes.events.size(), 7u) << "失败写不得触发 change 事件";

    /* 参数边界 */
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, nullptr, 1, &wr),
              RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, 0, &wr),
              RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, RTDBD_BATCH_MAX + 1u, &wr),
              RTDBD_EMBED_RESULT_INVALID_ARG);

    /* 读 API：7 类型 + string */
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 2, &rd), RTDBD_EMBED_RESULT_OK);
    double gd = 0.0;
    memcpy(&gd, &rd.value_bits, sizeof(gd));
    EXPECT_DOUBLE_EQ(gd, 42.5);
    EXPECT_EQ(rd.source_ts_ns, eff2);
    EXPECT_GT(rd.source_ts_ns, 0u);
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 3, &rd), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rd.type, (uint8_t)RTDBD_TYPE_STRING);
    EXPECT_STREQ(rd.value_str, "hello-rtdb");
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &rd), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rd.type, (uint8_t)RTDBD_TYPE_BOOL);
    EXPECT_NE(rd.value_bits & 1u, 0u);
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 1, &rd), RTDBD_EMBED_RESULT_OK);
    int32_t gi = 0;
    memcpy(&gi, &rd.value_bits, sizeof(gi));
    EXPECT_EQ(gi, -77);
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 4, &rd), RTDBD_EMBED_RESULT_OK);
    int64_t gi64 = 0;
    memcpy(&gi64, &rd.value_bits, sizeof(gi64));
    EXPECT_EQ(gi64, -1234567890123LL);
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 5, &rd), RTDBD_EMBED_RESULT_OK);
    uint32_t gu32 = 0;
    memcpy(&gu32, &rd.value_bits, sizeof(gu32));
    EXPECT_EQ(gu32, 3000000000u);
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 6, &rd), RTDBD_EMBED_RESULT_OK);
    float gf = 0.0f;
    memcpy(&gf, &rd.value_bits, sizeof(gf));
    EXPECT_FLOAT_EQ(gf, 1.25f);
    EXPECT_EQ(rtdbd_embed_read(env.rt, 10, &rd), RTDBD_EMBED_RESULT_NOT_FOUND);
    EXPECT_EQ(rtdbd_embed_read(env.rt, 2, nullptr), RTDBD_EMBED_RESULT_INVALID_ARG);

    /* batch_read */
    uint32_t rids[3] = { 0, 10, 3 };
    rtdbd_get_resp_t rout[3];
    uint16_t rst[3];
    memset(rout, 0, sizeof(rout));
    memset(rst, 0, sizeof(rst));
    ASSERT_EQ(rtdbd_embed_batch_read(env.rt, rids, 3, rout, rst),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rst[0], RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rst[1], RTDBD_EMBED_RESULT_NOT_FOUND);
    EXPECT_EQ(rst[2], RTDBD_EMBED_RESULT_OK);
    EXPECT_STREQ(rout[2].value_str, "hello-rtdb");

    /* list 分页 */
    std::vector<rtdbd_point_info_t> listed;
    uint32_t off = 0;
    for (int guard = 0; guard < 16; ++guard) {
        rtdbd_point_info_t page[3];
        size_t n = 0;
        uint32_t next = 0;
        ASSERT_EQ(rtdbd_embed_list(env.rt, RTDBD_PARTITION_ALL, off,
                                   page, 3, &n, &next),
                  RTDBD_EMBED_RESULT_OK);
        for (size_t i = 0; i < n; ++i) listed.push_back(page[i]);
        if (next == RTDBD_EMBED_CURSOR_END) break;
        off = next;
    }
    ASSERT_EQ(listed.size(), 8u);
    for (uint32_t i = 0; i < 8; ++i) EXPECT_EQ(listed[i].point_id, i);

    /* get_meta / find_by_name */
    rtdbd_meta_payload_t meta;
    memset(&meta, 0, sizeof(meta));
    ASSERT_EQ(rtdbd_embed_get_meta(env.rt, 2, &meta), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rtdbd_embed_get_meta(env.rt, 10, &meta), RTDBD_EMBED_RESULT_NOT_FOUND);
    EXPECT_EQ(rtdbd_embed_get_meta(env.rt, 2, nullptr), RTDBD_EMBED_RESULT_INVALID_ARG);
    uint32_t found = 0;
    ASSERT_EQ(rtdbd_embed_find_by_name(env.rt, 0, "t3_string", &found),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(found, 3u);
    EXPECT_EQ(rtdbd_embed_find_by_name(env.rt, 0, "missing", &found),
              RTDBD_EMBED_RESULT_NOT_FOUND);
    std::string longname(64, 'a');
    EXPECT_EQ(rtdbd_embed_find_by_name(env.rt, 0, longname.c_str(), &found),
              RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(rtdbd_embed_find_by_name(env.rt, 0, nullptr, &found),
              RTDBD_EMBED_RESULT_INVALID_ARG);

    /* string 边界：31B 合法、空串合法；running 状态禁止目录注册 */
    rtdbd_embed_write_req_t len31 = make_wreq(3, RTDBD_TYPE_STRING, 0, 77u, uid);
    memset(len31.value_str, 'a', 31);
    len31.value_str[31] = '\0';
    memset(&wr, 0, sizeof(wr));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &len31, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(changes.events.size(), 8u);
    EXPECT_EQ(changes.events[7].value_len, (uint8_t)31);
    EXPECT_STREQ(changes.events[7].value_str, len31.value_str);
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 3, &rd), RTDBD_EMBED_RESULT_OK);
    EXPECT_STREQ(rd.value_str, len31.value_str);
    rtdbd_embed_write_req_t empty_s = make_wreq(3, RTDBD_TYPE_STRING, 0, 78u, uid);
    empty_s.value_str[0] = '\0';
    memset(&wr, 0, sizeof(wr));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &empty_s, 1, &wr), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(changes.events.size(), 9u);
    EXPECT_EQ(changes.events[8].value_len, 0u);
    EXPECT_EQ(changes.events[8].value_str[0], '\0');
    rtdbd_embed_point_def_t late = make_def("late", 9, RTDBD_TYPE_DOUBLE);
    EXPECT_EQ(rtdbd_embed_catalog_register(env.rt, &late, 1),
              RTDBD_EMBED_RESULT_STATE);

    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    unlink(all_pol.c_str());
}

TEST(EmbedRuntime, CatalogValidateAndZeroSideEffectRegister)
{
    EmbedEnv env("catval");
    std::string part_cfg = make_tmp_file(env.tag + "_partitions.yaml",
                                         "partitions: [0]\n");
    env.cfg.config_path = part_cfg.c_str();
    env.cfg.max_points  = 16;
    const uint32_t uid = (uint32_t)getuid();

    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    std::vector<rtdbd_embed_point_def_t> base;
    base.push_back(make_def("p0", 0, RTDBD_TYPE_DOUBLE, 3));
    base.push_back(make_def("p1", 1, RTDBD_TYPE_INT32, 1));
    base.push_back(make_def("p2", 2, RTDBD_TYPE_DOUBLE, 3));
    base.push_back(make_def("p3", 3, RTDBD_TYPE_DOUBLE, 3));
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, base.data(), base.size()),
              RTDBD_EMBED_RESULT_OK);
    rtdbd_embed_point_def_t p5 = make_def("p5", 5, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &p5, 1),
              RTDBD_EMBED_RESULT_OK);

    auto scan_count = [&](std::vector<rtdbd_embed_point_def_t>* out) -> int {
        out->clear();
        uint32_t off = 0;
        for (int guard = 0; guard < 32; ++guard) {
            rtdbd_embed_point_def_t page[4];
            size_t n = 0;
            uint32_t next = 0;
            int rc = rtdbd_embed_catalog_scan(env.rt, off, page, 4, &n, &next);
            if (rc != RTDBD_EMBED_RESULT_OK) return rc;
            for (size_t i = 0; i < n; ++i) out->push_back(page[i]);
            if (next == RTDBD_EMBED_CURSOR_END) break;
            off = next;
        }
        return RTDBD_EMBED_RESULT_OK;
    };
    std::vector<rtdbd_embed_point_def_t> seen;
    ASSERT_EQ(scan_count(&seen), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(seen.size(), 5u);
    EXPECT_EQ(seen[0].point_id, 0u);
    EXPECT_EQ(seen[1].point_id, 1u);
    EXPECT_EQ(seen[2].point_id, 2u);
    EXPECT_EQ(seen[3].point_id, 3u);
    EXPECT_EQ(seen[4].point_id, 5u);
    EXPECT_STREQ(seen[4].name, "p5");

    /* 失败注册必须零副作用 */
    auto expect_register_fails = [&](const std::vector<rtdbd_embed_point_def_t>& bad,
                                     int want) {
        EXPECT_EQ(rtdbd_embed_catalog_register(env.rt, bad.data(), bad.size()), want);
        std::vector<rtdbd_embed_point_def_t> after;
        ASSERT_EQ(scan_count(&after), RTDBD_EMBED_RESULT_OK);
        EXPECT_EQ(after.size(), 5u) << "失败注册不得改变旧段点集";
    };
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("dup", 4, RTDBD_TYPE_DOUBLE));
        bad.push_back(make_def("dup", 6, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_DUPLICATE);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("x", 4, RTDBD_TYPE_DOUBLE));
        bad.push_back(make_def("y", 4, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_DUPLICATE);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("x", 4, RTDBD_TYPE_DOUBLE));
        bad.push_back(make_def("y", 6, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_INVALID_ARG);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("x", 4, 7));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_INVALID_ARG);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("x", 4, RTDBD_TYPE_DOUBLE, 2));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_INVALID_ARG);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("", 4, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_INVALID_ARG);
    }
    {
        rtdbd_embed_point_def_t bad = make_def("x", 4, RTDBD_TYPE_DOUBLE);
        memset(bad.name, 'a', sizeof(bad.name));
        std::vector<rtdbd_embed_point_def_t> v{bad};
        expect_register_fails(v, RTDBD_EMBED_RESULT_INVALID_ARG);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("x", 4, RTDBD_TYPE_DOUBLE, 3, 1));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_DENIED);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("x", 16, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_INVALID_ARG);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("other", 1, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_DUPLICATE);
    }
    {
        std::vector<rtdbd_embed_point_def_t> bad;
        bad.push_back(make_def("p0", 4, RTDBD_TYPE_DOUBLE));
        expect_register_fails(bad, RTDBD_EMBED_RESULT_DUPLICATE);
    }
    EXPECT_EQ(rtdbd_embed_catalog_register(env.rt, nullptr, 1),
              RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(rtdbd_embed_catalog_register(env.rt, nullptr, 0),
              RTDBD_EMBED_RESULT_OK);

    /* 全量比对：id1 类型/权限错、id2 名称错、id4 缺失、id5 额外 */
    std::vector<rtdbd_embed_point_def_t> expected;
    expected.push_back(make_def("p0", 0, RTDBD_TYPE_DOUBLE, 3));
    expected.push_back(make_def("p1", 1, RTDBD_TYPE_DOUBLE, 3));
    expected.push_back(make_def("p2new", 2, RTDBD_TYPE_DOUBLE, 3));
    expected.push_back(make_def("p3", 3, RTDBD_TYPE_DOUBLE, 3));
    expected.push_back(make_def("p4", 4, RTDBD_TYPE_DOUBLE, 3));
    rtdbd_embed_catalog_diff_t small[2];
    size_t ndiff = 123;
    EXPECT_EQ(rtdbd_embed_catalog_validate(env.rt, expected.data(), expected.size(),
                                           small, 2, &ndiff),
              RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL);
    EXPECT_EQ(ndiff, 4u);
    std::vector<rtdbd_embed_catalog_diff_t> diffs(8);
    memset(diffs.data(), 0, diffs.size() * sizeof(diffs[0]));
    ASSERT_EQ(rtdbd_embed_catalog_validate(env.rt, expected.data(), expected.size(),
                                           diffs.data(), diffs.size(), &ndiff),
              RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(ndiff, 4u);
    bool saw_mismatch1 = false, saw_mismatch2 = false,
         saw_missing = false, saw_extra = false;
    for (size_t i = 0; i < ndiff; ++i) {
        const auto& d = diffs[i];
        if (d.kind == RTDBD_EMBED_CATALOG_DIFF_MISMATCH &&
            d.actual.point_id == 1) {
            saw_mismatch1 = true;
            EXPECT_EQ(d.fields, (uint8_t)(RTDBD_EMBED_DIFF_F_TYPE |
                                          RTDBD_EMBED_DIFF_F_ACCESS));
        }
        if (d.kind == RTDBD_EMBED_CATALOG_DIFF_MISMATCH &&
            d.actual.point_id == 2) {
            saw_mismatch2 = true;
            EXPECT_EQ(d.fields, (uint8_t)RTDBD_EMBED_DIFF_F_NAME);
        }
        if (d.kind == RTDBD_EMBED_CATALOG_DIFF_MISSING) {
            saw_missing = true;
            EXPECT_EQ(d.expected.point_id, 4u);
        }
        if (d.kind == RTDBD_EMBED_CATALOG_DIFF_EXTRA) {
            saw_extra = true;
            EXPECT_EQ(d.actual.point_id, 5u);
        }
    }
    EXPECT_TRUE(saw_mismatch1 && saw_mismatch2 && saw_missing && saw_extra);
    size_t qdiff = 0;
    EXPECT_EQ(rtdbd_embed_catalog_validate(env.rt, expected.data(), expected.size(),
                                           nullptr, 0, &qdiff),
              RTDBD_EMBED_RESULT_BUFFER_TOO_SMALL);
    EXPECT_EQ(qdiff, 4u);

    /* validate 输入校验 */
    std::vector<rtdbd_embed_point_def_t> dup_exp;
    dup_exp.push_back(make_def("p0", 0, RTDBD_TYPE_DOUBLE, 3));
    dup_exp.push_back(make_def("p0", 1, RTDBD_TYPE_DOUBLE, 3));
    EXPECT_EQ(rtdbd_embed_catalog_validate(env.rt, dup_exp.data(), dup_exp.size(),
                                           diffs.data(), diffs.size(), &ndiff),
              RTDBD_EMBED_RESULT_DUPLICATE);
    EXPECT_EQ(ndiff, 0u);
    std::vector<rtdbd_embed_point_def_t> bad_part;
    bad_part.push_back(make_def("p0", 0, RTDBD_TYPE_DOUBLE, 3, 1));
    EXPECT_EQ(rtdbd_embed_catalog_validate(env.rt, bad_part.data(), bad_part.size(),
                                           diffs.data(), diffs.size(), &ndiff),
              RTDBD_EMBED_RESULT_DENIED);
    EXPECT_EQ(rtdbd_embed_read(env.rt, 4, nullptr), RTDBD_EMBED_RESULT_INVALID_ARG);

    /* 保段重启：旧段可见并继续补注册 */
    ASSERT_EQ(rtdbd_embed_stop(env.rt, true), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    ASSERT_EQ(scan_count(&seen), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(seen.size(), 5u);
    ndiff = 0;
    ASSERT_EQ(rtdbd_embed_catalog_validate(env.rt, expected.data(), expected.size(),
                                           diffs.data(), diffs.size(), &ndiff),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(ndiff, 4u);
    rtdbd_embed_point_def_t p4 = make_def("p4", 4, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &p4, 1), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
    rtdbd_get_resp_t rd;
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 4, &rd), RTDBD_EMBED_RESULT_OK);

    /* 分区白名单（[0]）：list 非法具体分区→空，find→NOT_FOUND，写→DENIED */
    rtdbd_point_info_t lp[2];
    size_t lcount = 99u;
    uint32_t lnext = 0u;
    ASSERT_EQ(rtdbd_embed_list(env.rt, 1u, 0u, lp, 2u, &lcount, &lnext),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(lcount, 0u);
    EXPECT_EQ(lnext, RTDBD_EMBED_CURSOR_END);
    uint32_t fid = 0u;
    EXPECT_EQ(rtdbd_embed_find_by_name(env.rt, 1u, "p4", &fid),
              RTDBD_EMBED_RESULT_NOT_FOUND);
    rtdbd_embed_write_req_t wp = make_wreq(4, RTDBD_TYPE_DOUBLE,
                                           double_bits(2.0), 1u, uid, 1u);
    rtdbd_embed_write_resp_t wpr;
    memset(&wpr, 0, sizeof(wpr));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &wp, 1, &wpr),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(wpr.status, RTDBD_EMBED_RESULT_DENIED);

    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    unlink(part_cfg.c_str());
}

TEST(EmbedRuntime, WakeupInterruptsPollAndStopRace)
{
    EmbedEnv env("wake");
    env.cfg.enable_uds = false;
    env.cfg.config_path = nullptr;
    env.cfg.max_points  = 16;
    ASSERT_EQ(rtdbd_embed_start(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    for (int round = 0; round < 3; ++round) {
        std::atomic<bool> woke{false};
        auto t0 = std::chrono::steady_clock::now();
        std::thread th([&]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            int rc = rtdbd_embed_wakeup(env.rt);
            woke.store(rc == RTDBD_EMBED_OK, std::memory_order_release);
        });
        int rc = rtdbd_embed_poll(env.rt, 2000);
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        th.join();
        ASSERT_EQ(rc, RTDBD_EMBED_OK);
        EXPECT_TRUE(woke.load(std::memory_order_acquire)) << "round " << round;
        EXPECT_LT(elapsed, 800) << "wakeup 应打断长阻塞 poll";
    }
    ASSERT_EQ(rtdbd_embed_wakeup(nullptr), RTDBD_EMBED_ERR_ARG);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    EXPECT_EQ(rtdbd_embed_wakeup(env.rt), RTDBD_EMBED_ERR_STATE);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, HostWriteNotifiesUdsSubscriber)
{
    EmbedEnv env("hostnotify");
    env.cfg.config_path = nullptr;
    env.cfg.max_points  = 16;
    const uint32_t uid = (uint32_t)getuid();
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t d = make_def("nv", 1, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    int fd = connect_to(env.sock);
    ASSERT_GE(fd, 0);
    rtdbd_sub_req_t sr;
    sr.point_id = 1;
    rtdbd_resp_hdr_t resp;
    ASSERT_TRUE(embed_exchange(env.rt, fd, RTDBD_OP_SUBSCRIBE, &sr, sizeof(sr),
                               &resp, nullptr, 0, nullptr));
    ASSERT_EQ(resp.status, RTDBD_ST_OK);

    rtdbd_embed_write_req_t w = make_wreq(1, RTDBD_TYPE_DOUBLE,
                                          double_bits(9.5), 123u, uid);
    rtdbd_embed_write_resp_t wr;
    memset(&wr, 0, sizeof(wr));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, 1, &wr), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(wr.status, RTDBD_EMBED_RESULT_OK);

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    for (int i = 0; i < 100 && poll(&pfd, 1, 0) <= 0; ++i) {
        ASSERT_EQ(rtdbd_embed_poll(env.rt, 2), RTDBD_EMBED_OK);
    }
    ASSERT_GT(poll(&pfd, 1, 0), 0);
    rtdbd_req_hdr_t hdr;
    rtdbd_notify_t nt;
    ASSERT_EQ(recv(fd, &hdr, sizeof(hdr), MSG_WAITALL), (ssize_t)sizeof(hdr));
    ASSERT_EQ(hdr.opcode, RTDBD_OP_NOTIFY);
    ASSERT_EQ(hdr.payload_len, (uint32_t)sizeof(nt));
    ASSERT_EQ(recv(fd, &nt, sizeof(nt), MSG_WAITALL), (ssize_t)sizeof(nt));
    EXPECT_EQ(nt.point_id, 1u);
    EXPECT_EQ(nt.type, (uint8_t)RTDBD_TYPE_DOUBLE);
    double got = 0.0;
    memcpy(&got, &nt.value_bits, sizeof(got));
    EXPECT_DOUBLE_EQ(got, 9.5);
    close(fd);

    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, DestroyPreparedPreservesExistingSegment)
{
    EmbedEnv env("dprep");
    env.cfg.config_path = nullptr;
    env.cfg.enable_uds = false;
    env.cfg.max_points = 16;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t d = make_def("keep_me", 2, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, true), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;

    /* prepared 后直接 destroy：既有旧段必须保留（不得 unlink） */
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_get_resp_t rd;
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 2, &rd), RTDBD_EMBED_RESULT_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    int sfd = shm_open(("/indurtdb_" + env.instance).c_str(), O_RDONLY, 0);
    ASSERT_GE(sfd, 0) << "prepared destroy 不得删除既有旧段";
    close(sfd);

    /* 清理：重新 prepare 后 stop(false) 由 owner 删除 */
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, CatalogPartitionDiffAndCrossPartitionScan)
{
    EmbedEnv env("catpart");
    env.cfg.config_path = nullptr;
    env.cfg.max_points  = 16;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    std::vector<rtdbd_embed_point_def_t> defs;
    defs.push_back(make_def("a", 0, RTDBD_TYPE_DOUBLE, 3, 0));
    defs.push_back(make_def("b", 1, RTDBD_TYPE_DOUBLE, 3, 1));
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, defs.data(), defs.size()),
              RTDBD_EMBED_RESULT_OK);

    rtdbd_embed_point_def_t page[8];
    size_t n = 0;
    uint32_t next = 0;
    ASSERT_EQ(rtdbd_embed_catalog_scan(env.rt, 0, page, 8, &n, &next),
              RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(n, 2u);
    EXPECT_EQ(next, RTDBD_EMBED_CURSOR_END);
    EXPECT_EQ(page[0].partition, 0u);
    EXPECT_EQ(page[1].partition, 1u);

    /* 期望把 id1 分区写成 0 → MISMATCH + PARTITION 位 */
    std::vector<rtdbd_embed_point_def_t> expected;
    expected.push_back(make_def("a", 0, RTDBD_TYPE_DOUBLE, 3, 0));
    expected.push_back(make_def("b", 1, RTDBD_TYPE_DOUBLE, 3, 0));
    rtdbd_embed_catalog_diff_t diffs[4];
    memset(diffs, 0, sizeof(diffs));
    size_t ndiff = 0;
    ASSERT_EQ(rtdbd_embed_catalog_validate(env.rt, expected.data(), expected.size(),
                                           diffs, 4, &ndiff),
              RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(ndiff, 1u);
    EXPECT_EQ(diffs[0].kind, RTDBD_EMBED_CATALOG_DIFF_MISMATCH);
    EXPECT_EQ(diffs[0].actual.point_id, 1u);
    EXPECT_EQ(diffs[0].fields, (uint8_t)RTDBD_EMBED_DIFF_F_PARTITION);
    EXPECT_EQ(diffs[0].actual.partition, 1u);
    EXPECT_EQ(diffs[0].expected.partition, 0u);

    expected[1].partition = 1u;
    ASSERT_EQ(rtdbd_embed_catalog_validate(env.rt, expected.data(), expected.size(),
                                           diffs, 4, &ndiff),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(ndiff, 0u);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, HostWriteDenyByDefaultAndNoNormalize)
{
    /* 无 policy：deny by default，宿主写逐项 DENIED 且不增 n_writes */
    {
        EmbedEnv env("hostdeny");
        env.cfg.config_path = nullptr;
        env.cfg.policy_path = nullptr;
        env.cfg.max_points  = 16;
        ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
        rtdbd_embed_point_def_t d = make_def("p", 0, RTDBD_TYPE_DOUBLE, 3);
        ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1),
                  RTDBD_EMBED_RESULT_OK);
        ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
        rtdbd_embed_write_req_t w = make_wreq(0, RTDBD_TYPE_DOUBLE,
                                              double_bits(1.0), 0,
                                              (uint32_t)getuid());
        rtdbd_embed_write_resp_t wr;
        memset(&wr, 0, sizeof(wr));
        ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, 1, &wr),
                  RTDBD_EMBED_RESULT_OK);
        EXPECT_EQ(wr.status, RTDBD_EMBED_RESULT_DENIED);
        rtdbd_health_t hw;
        memset(&hw, 0, sizeof(hw));
        ASSERT_EQ(rtdbd_embed_health(env.rt, &hw), RTDBD_EMBED_OK);
        EXPECT_EQ(hw.n_writes, 0u);
        EXPECT_GE(hw.write_rejected, 1u);
        ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
        rtdbd_embed_destroy(env.rt);
        env.rt = nullptr;
    }
    /* normalize 默认关闭：source_ts=0 原样保存，resp.effective=0 */
    {
        EmbedEnv env("hostnonorm");
        env.cfg.config_path = nullptr;
        env.cfg.max_points  = 16;
        ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
        rtdbd_embed_point_def_t d = make_def("p", 0, RTDBD_TYPE_DOUBLE, 3);
        ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1),
                  RTDBD_EMBED_RESULT_OK);
        ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
        rtdbd_embed_write_req_t w = make_wreq(0, RTDBD_TYPE_DOUBLE,
                                              double_bits(2.0), 0,
                                              (uint32_t)getuid());
        rtdbd_embed_write_resp_t wr;
        memset(&wr, 0, sizeof(wr));
        ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, 1, &wr),
                  RTDBD_EMBED_RESULT_OK);
        ASSERT_EQ(wr.status, RTDBD_EMBED_RESULT_OK);
        EXPECT_EQ(wr.effective_source_ts_ns, 0u);
        EXPECT_GT(wr.timestamp_ns, 0u);
        rtdbd_get_resp_t rd;
        memset(&rd, 0, sizeof(rd));
        ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &rd), RTDBD_EMBED_RESULT_OK);
        EXPECT_EQ(rd.source_ts_ns, 0u);
        ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
        rtdbd_embed_destroy(env.rt);
        env.rt = nullptr;
    }
}

TEST(EmbedRuntime, PrepareDefersYamlPointsUntilStartPrepared)
{
    EmbedEnv env("yprep"); /* 默认 config_path 含 kEmbedPointsYaml（p1/p2） */
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t page[8];
    size_t n = 99;
    uint32_t next = 0;
    ASSERT_EQ(rtdbd_embed_catalog_scan(env.rt, 0, page, 8, &n, &next),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(n, 0u) << "prepare 阶段不得加载 YAML points";
    EXPECT_EQ(next, RTDBD_EMBED_CURSOR_END);

    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
    n = 0;
    next = 0;
    ASSERT_EQ(rtdbd_embed_catalog_scan(env.rt, 0, page, 8, &n, &next),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(n, 2u) << "start_prepared 加载 YAML points";
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, PrepareRejectsCapacityMismatchAndPreservesSegment)
{
    EmbedEnv env("capmis");
    env.cfg.config_path = nullptr;
    env.cfg.max_points  = 16;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t d = make_def("keep", 0, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1),
              RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, true), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;

    env.cfg.max_points = 8;
    rtdbd_runtime_t* rt2 = nullptr;
    EXPECT_EQ(rtdbd_embed_prepare(&env.cfg, &rt2), RTDBD_EMBED_ERR_SHM);
    EXPECT_EQ(rt2, nullptr);
    int sfd = shm_open(("/indurtdb_" + env.instance).c_str(), O_RDONLY, 0);
    ASSERT_GE(sfd, 0) << "容量不匹配失败后旧段必须保留";
    close(sfd);

    env.cfg.max_points = 16;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_get_resp_t rd;
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &rd), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
}

TEST(EmbedRuntime, StartPreparedFailureCleansNewSegmentPreservesExisting)
{
    EmbedEnv env("spfailnew");
    env.cfg.config_path = nullptr;
    env.cfg.max_points  = 16;
    std::string missing_sock = g_embed_dir + "/" + env.tag + "_nodir/rtdbd.sock";
    env.cfg.socket_path = missing_sock.c_str();
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t d = make_def("keep", 0, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_ERR_GENERAL);
    int sfd = shm_open(("/indurtdb_" + env.instance).c_str(), O_RDONLY, 0);
    EXPECT_LT(sfd, 0) << "start_prepared 失败须清理本次新建段";
    if (sfd >= 0) close(sfd);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;

    /* 既有旧段：start_prepared 失败必须保留（与 keep_shm 语义一致） */
    EmbedEnv old("spfailold");
    old.cfg.config_path = nullptr;
    old.cfg.max_points  = 16;
    ASSERT_EQ(rtdbd_embed_prepare(&old.cfg, &old.rt), RTDBD_EMBED_OK);
    ASSERT_EQ(rtdbd_embed_catalog_register(old.rt, &d, 1),
              RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_stop(old.rt, true), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(old.rt);
    old.rt = nullptr;

    std::string missing_sock2 = g_embed_dir + "/" + old.tag + "_nodir/rtdbd.sock";
    old.cfg.socket_path = missing_sock2.c_str();
    ASSERT_EQ(rtdbd_embed_prepare(&old.cfg, &old.rt), RTDBD_EMBED_OK);
    EXPECT_EQ(rtdbd_embed_start_prepared(old.rt), RTDBD_EMBED_ERR_GENERAL);
    int sfd2 = shm_open(("/indurtdb_" + old.instance).c_str(), O_RDONLY, 0);
    ASSERT_GE(sfd2, 0) << "start_prepared 失败必须保留既有旧段";
    close(sfd2);
    rtdbd_embed_destroy(old.rt);
    old.rt = nullptr;
}

#ifdef INDURTDB_ENABLE_VSOA
TEST(EmbedRuntime, VsoaWakeupWithHighFdDoesNotTouchVsoaReadySets)
{
    EmbedEnv env("vsoahighfd");
    env.cfg.config_path = nullptr;
    env.cfg.enable_uds = false;
    env.cfg.enable_vsoa_admin = true;
    env.cfg.vsoa_port = 0;
    env.cfg.max_points = 16;

    std::vector<int> reserve;
    while (true) {
        int fd = open("/dev/null", O_RDONLY);
        if (fd < 0) break;
        reserve.push_back(fd);
        if (fd >= FD_SETSIZE + 8) break;
    }
    uint64_t cap = rtdbd_embed_capabilities(nullptr);
    ASSERT_NE(cap & RTDBD_EMBED_CAP_VSOA_ADMIN, 0u);
    ASSERT_FALSE(reserve.empty());
    ASSERT_GE(reserve.back(), FD_SETSIZE + 8) << "无法预留高编号 fd";

    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    int rc = rtdbd_embed_start_prepared(env.rt);
    if (rc != RTDBD_EMBED_OK) {
        for (int fd : reserve) close(fd);
        rtdbd_embed_destroy(env.rt);
        env.rt = nullptr;
        FAIL() << "high-fd VSOA start_prepared failed: " << rc;
    }
    /* wakeup fd 此时 > FD_SETSIZE；触发 POLLIN 后 VSOA 就绪收集循环不得越界访问 fd_set。 */
    ASSERT_EQ(rtdbd_embed_wakeup(env.rt), RTDBD_EMBED_OK);
    EXPECT_EQ(rtdbd_embed_poll(env.rt, 200), RTDBD_EMBED_OK);
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    for (int fd : reserve) close(fd);
}

TEST(EmbedRuntime, VsoaPrepareDoesNotBindUntilStartPrepared)
{
    EmbedEnv env("vsoaprep");
    env.cfg.config_path = nullptr;
    env.cfg.enable_uds = false;
    env.cfg.enable_vsoa_admin = true;
    env.cfg.vsoa_port = 0;
    std::string pf = g_embed_dir + "/" + env.tag + "_admin.port";
    unlink(pf.c_str());
    env.cfg.vsoa_port_file = pf.c_str();
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    struct stat st;
    EXPECT_NE(stat(pf.c_str(), &st), 0) << "prepare 不得绑定 VSOA/写端口文件";
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
    EXPECT_EQ(stat(pf.c_str(), &st), 0) << "start_prepared 后才绑定 VSOA";
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    EXPECT_NE(stat(pf.c_str(), &st), 0);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    unlink(pf.c_str());
}
#endif

static void count_change_cb(void* ctx, const rtdbd_embed_change_t* ch)
{
    (void)ch;
    if (ctx) (*(uint64_t*)ctx)++;
}

TEST(EmbedRuntime, CatalogScale262144AndHostWrites)
{
    const uint32_t kN = 262144u;
    EmbedEnv env("scale");
    env.cfg.config_path = nullptr;
    env.cfg.enable_uds = false;
    env.cfg.max_points = kN;
    const uint32_t uid = (uint32_t)getuid();
    char pol[96];
    snprintf(pol, sizeof(pol), "%u:*:0:4294967295\n", (unsigned)uid);
    std::string pol_path = make_tmp_file(env.tag + "_scale_pol.txt", pol);
    env.cfg.policy_path = pol_path.c_str();
    uint64_t change_count = 0;
    env.cfg.change_fn = count_change_cb;
    env.cfg.change_ctx = &change_count;

    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    std::vector<rtdbd_embed_point_def_t> defs(kN);
    for (uint32_t i = 0; i < kN; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "p_%u", i);
        defs[i] = make_def(name, i, (uint8_t)(i % 7u), 3, 0);
    }
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, defs.data(), defs.size()),
              RTDBD_EMBED_RESULT_OK);

    /* 分页全量扫描并核对顺序/内容 */
    uint32_t off = 0;
    uint32_t seen = 0;
    for (int guard = 0; guard < 1024; ++guard) {
        rtdbd_embed_point_def_t page[1024];
        size_t n = 0;
        uint32_t next = 0;
        ASSERT_EQ(rtdbd_embed_catalog_scan(env.rt, off, page, 1024, &n, &next),
                  RTDBD_EMBED_RESULT_OK);
        for (size_t k = 0; k < n; ++k) {
            ASSERT_LT(seen, kN);
            EXPECT_EQ(page[k].point_id, seen);
            EXPECT_EQ(page[k].type, defs[seen].type);
            EXPECT_STREQ(page[k].name, defs[seen].name);
            seen++;
        }
        if (next == RTDBD_EMBED_CURSOR_END) break;
        off = next;
    }
    ASSERT_EQ(seen, kN);

    /* 全量校验无差异 */
    size_t ndiff = 123u;
    ASSERT_EQ(rtdbd_embed_catalog_validate(env.rt, defs.data(), defs.size(),
                                           nullptr, 0, &ndiff),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(ndiff, 0u);

    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);
    /* 宿主串行批量写满 262144 点，同时验证全局 sink 无按点槽位上限 */
    const uint32_t kBatch = RTDBD_BATCH_MAX;
    std::vector<rtdbd_embed_write_req_t> batch(kBatch);
    std::vector<rtdbd_embed_write_resp_t> resp(kBatch);
    for (uint32_t base = 0; base < kN; base += kBatch) {
        uint32_t n = 0;
        for (uint32_t j = 0; j < kBatch && base + j < kN; ++j) {
            uint32_t id = base + j;
            uint8_t type = (uint8_t)(id % 7u);
            rtdbd_embed_write_req_t w = make_wreq(id, type, 0, 1000u + id, uid);
            switch (type) {
                case RTDBD_TYPE_BOOL:   w.value_bits = 1u; break;
                case RTDBD_TYPE_INT32: {
                    int32_t v = (int32_t)id; memcpy(&w.value_bits, &v, sizeof(v)); break;
                }
                case RTDBD_TYPE_DOUBLE: {
                    double v = (double)id + 0.5; memcpy(&w.value_bits, &v, sizeof(v)); break;
                }
                case RTDBD_TYPE_STRING: {
                    snprintf(w.value_str, sizeof(w.value_str), "s%u", id); break;
                }
                case RTDBD_TYPE_INT64: {
                    int64_t v = (int64_t)id * 1000LL;
                    memcpy(&w.value_bits, &v, sizeof(v)); break;
                }
                case RTDBD_TYPE_UINT32: w.value_bits = id; break;
                case RTDBD_TYPE_FLOAT: {
                    float v = (float)id; memcpy(&w.value_bits, &v, sizeof(v)); break;
                }
                default: break;
            }
            batch[n++] = w;
        }
        ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, batch.data(), n, resp.data()),
                  RTDBD_EMBED_RESULT_OK);
        for (uint32_t j = 0; j < n; ++j) {
            ASSERT_EQ(resp[j].status, RTDBD_EMBED_RESULT_OK)
                << "id=" << (base + j);
        }
    }
    EXPECT_EQ(change_count, (uint64_t)kN);
    rtdbd_get_resp_t rd;
    memset(&rd, 0, sizeof(rd));
    ASSERT_EQ(rtdbd_embed_read(env.rt, 3u, &rd), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(rd.type, (uint8_t)RTDBD_TYPE_STRING);
    EXPECT_STREQ(rd.value_str, "s3");

    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_destroy(env.rt);
    env.rt = nullptr;
    unlink(pol_path.c_str());
}

TEST(EmbedRuntime, DispatchWriteExCarriesBaseQualityAndRejectsBadCode)
{
    EmbedEnv env("bq");
    env.cfg.config_path = nullptr;
    const uint32_t uid = (uint32_t)getuid();
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t d = make_def("bq_p0", 0, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    rtdbd_embed_write_req_ex_t w;
    memset(&w, 0, sizeof(w));
    w.base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(1.25), 1234u, uid);
    w.base_quality = INDURTDB_QUALITY_UNCERTAIN; /* 4 */
    rtdbd_embed_write_resp_t r;
    memset(&r, 0, sizeof(r));
    ASSERT_EQ(rtdbd_embed_dispatch_write_ex(env.rt, &w, 1, &r), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(r.status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(r.quality), INDURTDB_QUALITY_UNCERTAIN);
    rtdbd_get_resp_t g;
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &g), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.quality), INDURTDB_QUALITY_UNCERTAIN);

    w.base_quality = 11; /* 非法基础码 */
    rtdbd_embed_write_resp_t r2;
    memset(&r2, 0, sizeof(r2));
    ASSERT_EQ(rtdbd_embed_dispatch_write_ex(env.rt, &w, 1, &r2), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(r2.status, RTDBD_EMBED_RESULT_INVALID_ARG);

    /* 旧入口保持 GOOD */
    rtdbd_embed_write_req_t old = w.base;
    rtdbd_embed_write_resp_t r3;
    memset(&r3, 0, sizeof(r3));
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &old, 1, &r3), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(r3.quality), INDURTDB_QUALITY_GOOD);
}

TEST(EmbedRuntime, SetMetaAndLocalInitWriteDoNotEmitChangeOrNormalizeTs)
{
    EmbedEnv env("meta");
    env.cfg.config_path = nullptr;
    env.cfg.normalize_source_ts_ns = true;
    const uint32_t uid = (uint32_t)getuid();
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t d = make_def("meta_p0", 0, RTDBD_TYPE_DOUBLE, 3);
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, &d, 1), RTDBD_EMBED_RESULT_OK);

    rtdbd_meta_payload_t m;
    memset(&m, 0, sizeof(m));
    m.eur_min = 0.0; m.eur_max = 100.0; m.flags = INDURTDB_META_FLAG_EUR;
    ASSERT_EQ(rtdbd_embed_set_meta(env.rt, 0, &m), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    rtdbd_meta_payload_t got;
    memset(&got, 0, sizeof(got));
    ASSERT_EQ(rtdbd_embed_get_meta(env.rt, 0, &got), RTDBD_EMBED_RESULT_OK);
    EXPECT_DOUBLE_EQ(got.eur_max, 100.0);

    rtdbd_embed_write_req_ex_t w;
    memset(&w, 0, sizeof(w));
    w.base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(150.0), 0u, uid);
    w.base_quality = INDURTDB_QUALITY_BAD;
    rtdbd_embed_write_resp_t r;
    memset(&r, 0, sizeof(r));
    ASSERT_EQ(rtdbd_embed_local_init_write(env.rt, &w, 1, &r), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(r.status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(r.effective_source_ts_ns, 0u); /* 不做 0 时间戳归一化 */
    EXPECT_EQ(changes.events.size(), 0u);    /* 不触发 change sink */
    rtdbd_get_resp_t g;
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &g), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(g.source_ts_ns, 0u);

    /* 正常 dispatch 写仍可用，且量程位与基础质量合成 */
    w.base_quality = INDURTDB_QUALITY_BAD;
    rtdbd_embed_write_resp_t r2;
    ASSERT_EQ(rtdbd_embed_dispatch_write_ex(env.rt, &w, 1, &r2), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(r2.status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(r2.quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(INDURTDB_QUALITY_LIMIT(r2.quality), INDURTDB_LIMIT_HIGH);
    EXPECT_EQ(changes.events.size(), 1u);

    /* 非法 meta flags 拒绝 */
    rtdbd_meta_payload_t bad = m;
    bad.flags = (1u << 20);
    EXPECT_EQ(rtdbd_embed_set_meta(env.rt, 0, &bad), RTDBD_EMBED_RESULT_INVALID_ARG);
}

TEST(EmbedRuntime, CatalogAppendWhileRunningAndRejectsGaps)
{
    EmbedEnv env("app");
    env.cfg.config_path = nullptr;
    const uint32_t uid = (uint32_t)getuid();
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t init[2] = {
        make_def("app_p0", 0, RTDBD_TYPE_INT32, 3),
        make_def("app_p1", 1, RTDBD_TYPE_INT32, 3),
    };
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, init, 2), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    rtdbd_embed_point_def_t add[2] = {
        make_def("app_p2", 2, RTDBD_TYPE_INT32, 3),
        make_def("app_p3", 3, RTDBD_TYPE_INT32, 3),
    };
    ASSERT_EQ(rtdbd_embed_catalog_append(env.rt, add, 2), RTDBD_EMBED_RESULT_OK);
    rtdbd_embed_write_req_t w = make_wreq(3, RTDBD_TYPE_INT32, 0, 77u, uid);
    int32_t v = 42; memcpy(&w.value_bits, &v, sizeof(v));
    rtdbd_embed_write_resp_t r;
    ASSERT_EQ(rtdbd_embed_dispatch_write(env.rt, &w, 1, &r), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(r.status, RTDBD_EMBED_RESULT_OK);

    /* 空洞 ID（应 4）与非连续批拒收且零副作用 */
    rtdbd_embed_point_def_t bad_gap = make_def("app_p9", 9, RTDBD_TYPE_INT32, 3);
    EXPECT_EQ(rtdbd_embed_catalog_append(env.rt, &bad_gap, 1), RTDBD_EMBED_RESULT_INVALID_ARG);
    rtdbd_embed_point_def_t dup = make_def("app_p2", 4, RTDBD_TYPE_INT32, 3);
    EXPECT_EQ(rtdbd_embed_catalog_append(env.rt, &dup, 1), RTDBD_EMBED_RESULT_DUPLICATE);
    rtdbd_get_resp_t g;
    EXPECT_EQ(rtdbd_embed_read(env.rt, 4, &g), RTDBD_EMBED_RESULT_NOT_FOUND);

    /* 追加后完整目录 validate 无差异 */
    rtdbd_embed_point_def_t all[5];
    all[0] = init[0]; all[1] = init[1]; all[2] = add[0]; all[3] = add[1]; all[4] = make_def("app_p4", 4, RTDBD_TYPE_INT32, 3);
    ASSERT_EQ(rtdbd_embed_catalog_append(env.rt, &all[4], 1), RTDBD_EMBED_RESULT_OK);
    size_t diffn = 0;
    EXPECT_EQ(rtdbd_embed_catalog_validate(env.rt, all, 5, nullptr, 0, &diffn),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(diffn, 0u);
}

TEST(EmbedRuntime, DispatchWriteExInvalidItemDoesNotPolluteOthers)
{
    EmbedEnv env("bqx");
    env.cfg.config_path = nullptr;
    const uint32_t uid = (uint32_t)getuid();
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t defs[3] = {
        make_def("bqx_p0", 0, RTDBD_TYPE_DOUBLE, 3),
        make_def("bqx_p1", 1, RTDBD_TYPE_DOUBLE, 3),
        make_def("bqx_p2", 2, RTDBD_TYPE_DOUBLE, 3),
    };
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, defs, 3), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    rtdbd_embed_write_req_ex_t w[3];
    memset(w, 0, sizeof(w));
    w[0].base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(1.0), 100u, uid);
    w[0].base_quality = INDURTDB_QUALITY_BAD;
    w[1].base = make_wreq(1, RTDBD_TYPE_DOUBLE, double_bits(2.0), 200u, uid);
    w[1].base_quality = 12; /* 非法基础码 */
    w[2].base = make_wreq(2, RTDBD_TYPE_DOUBLE, double_bits(3.0), 300u, uid);
    w[2].base_quality = INDURTDB_QUALITY_GOOD;
    rtdbd_embed_write_resp_t out[3];
    memset(out, 0, sizeof(out));
    ASSERT_EQ(rtdbd_embed_dispatch_write_ex(env.rt, w, 3, out), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(out[0].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(out[1].status, RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(out[2].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(out[0].quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(out[2].quality), INDURTDB_QUALITY_GOOD);
    rtdbd_get_resp_t g;
    double v = 0.0;
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &g), RTDBD_EMBED_RESULT_OK);
    memcpy(&v, &g.value_bits, sizeof(v));
    EXPECT_DOUBLE_EQ(v, 1.0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.quality), INDURTDB_QUALITY_BAD);
    ASSERT_EQ(rtdbd_embed_read(env.rt, 1, &g), RTDBD_EMBED_RESULT_OK);
    memcpy(&v, &g.value_bits, sizeof(v));
    EXPECT_DOUBLE_EQ(v, 0.0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.quality), INDURTDB_QUALITY_GOOD);
    ASSERT_EQ(rtdbd_embed_read(env.rt, 2, &g), RTDBD_EMBED_RESULT_OK);
    memcpy(&v, &g.value_bits, sizeof(v));
    EXPECT_DOUBLE_EQ(v, 3.0);

    /* 非零 reserved 同样逐项拒绝且不写 */
    memset(w, 0, sizeof(w));
    w[0].base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(9.0), 400u, uid);
    w[0].reserved[0] = 1u;
    memset(out, 0, sizeof(out));
    ASSERT_EQ(rtdbd_embed_dispatch_write_ex(env.rt, w, 1, out), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(out[0].status, RTDBD_EMBED_RESULT_INVALID_ARG);
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &g), RTDBD_EMBED_RESULT_OK);
    memcpy(&v, &g.value_bits, sizeof(v));
    EXPECT_DOUBLE_EQ(v, 1.0);
}

TEST(EmbedRuntime, LocalInitWriteRejectsInvalidItemsWithNoSideEffects)
{
    EmbedEnv env("li_bad");
    env.cfg.config_path = nullptr;
    const uint32_t uid = (uint32_t)getuid();
    ChangeCapture changes;
    env.cfg.change_fn = on_change;
    env.cfg.change_ctx = &changes;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t defs[3] = {
        make_def("li_d0", 0, RTDBD_TYPE_DOUBLE, 3),
        make_def("li_ro", 1, RTDBD_TYPE_DOUBLE, 1),
        make_def("li_str", 2, RTDBD_TYPE_STRING, 3),
    };
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, defs, 3), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    rtdbd_embed_write_req_ex_t reqs[6];
    memset(reqs, 0, sizeof(reqs));
    reqs[0].base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(5.0), 0u, uid);
    reqs[0].base_quality = INDURTDB_QUALITY_NOT_INITIALIZED;
    reqs[1].base = make_wreq(1, RTDBD_TYPE_DOUBLE, double_bits(6.0), 0u, uid);
    reqs[2].base = make_wreq(0, RTDBD_TYPE_INT32, 1u, 0u, uid);
    reqs[3].base = make_wreq(2, RTDBD_TYPE_STRING, 0u, 0u, uid);
    memset(reqs[3].base.value_str, 'a', RTDBD_EMBED_VALUE_STR_MAX);
    reqs[4].base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(7.0), 0u, uid);
    reqs[4].base_quality = 11;
    reqs[5].base = make_wreq(0, RTDBD_TYPE_DOUBLE, double_bits(8.0), 0u, uid);
    reqs[5].reserved[0] = 1;
    rtdbd_embed_write_resp_t out[6];
    memset(out, 0, sizeof(out));
    ASSERT_EQ(rtdbd_embed_local_init_write(env.rt, reqs, 6, out), RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(out[0].status, RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(out[0].effective_source_ts_ns, 0u);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(out[0].quality), INDURTDB_QUALITY_NOT_INITIALIZED);
    EXPECT_EQ(out[1].status, RTDBD_EMBED_RESULT_READ_ONLY);
    EXPECT_EQ(out[2].status, RTDBD_EMBED_RESULT_TYPE_MISMATCH);
    EXPECT_EQ(out[3].status, RTDBD_EMBED_RESULT_STRING_TOO_LONG);
    EXPECT_EQ(out[4].status, RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(out[5].status, RTDBD_EMBED_RESULT_INVALID_ARG);
    EXPECT_EQ(changes.events.size(), 0u);
    rtdbd_get_resp_t g;
    double v = 0.0;
    ASSERT_EQ(rtdbd_embed_read(env.rt, 0, &g), RTDBD_EMBED_RESULT_OK);
    memcpy(&v, &g.value_bits, sizeof(v));
    EXPECT_DOUBLE_EQ(v, 5.0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.quality), INDURTDB_QUALITY_NOT_INITIALIZED);
    ASSERT_EQ(rtdbd_embed_read(env.rt, 1, &g), RTDBD_EMBED_RESULT_OK);
    memcpy(&v, &g.value_bits, sizeof(v));
    EXPECT_DOUBLE_EQ(v, 0.0);
    ASSERT_EQ(rtdbd_embed_read(env.rt, 2, &g), RTDBD_EMBED_RESULT_OK);
    EXPECT_STREQ(g.value_str, "");
}

TEST(EmbedRuntime, CatalogAppendReturnsFullWhenCapacityExhaustedAndStoppedIsState)
{
    EmbedEnv env("appfull");
    env.cfg.config_path = nullptr;
    env.cfg.max_points = 4;
    ASSERT_EQ(rtdbd_embed_prepare(&env.cfg, &env.rt), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t init[3] = {
        make_def("full_p0", 0, RTDBD_TYPE_INT32, 3),
        make_def("full_p1", 1, RTDBD_TYPE_INT32, 3),
        make_def("full_p2", 2, RTDBD_TYPE_INT32, 3),
    };
    ASSERT_EQ(rtdbd_embed_catalog_register(env.rt, init, 3), RTDBD_EMBED_RESULT_OK);
    ASSERT_EQ(rtdbd_embed_start_prepared(env.rt), RTDBD_EMBED_OK);

    rtdbd_embed_point_def_t over[2] = {
        make_def("full_p3", 3, RTDBD_TYPE_INT32, 3),
        make_def("full_p4", 4, RTDBD_TYPE_INT32, 3),
    };
    EXPECT_EQ(rtdbd_embed_catalog_append(env.rt, over, 2), RTDBD_EMBED_RESULT_FULL);
    rtdbd_embed_point_def_t oob = make_def("full_oob", 10, RTDBD_TYPE_INT32, 3);
    EXPECT_EQ(rtdbd_embed_catalog_append(env.rt, &oob, 1), RTDBD_EMBED_RESULT_INVALID_ARG);
    rtdbd_get_resp_t g;
    EXPECT_EQ(rtdbd_embed_read(env.rt, 3, &g), RTDBD_EMBED_RESULT_NOT_FOUND);
    size_t diffn = 0;
    EXPECT_EQ(rtdbd_embed_catalog_validate(env.rt, init, 3, nullptr, 0, &diffn),
              RTDBD_EMBED_RESULT_OK);
    EXPECT_EQ(diffn, 0u);

    /* 停止态追加返回 STATE */
    ASSERT_EQ(rtdbd_embed_stop(env.rt, false), RTDBD_EMBED_OK);
    rtdbd_embed_point_def_t one = make_def("full_p3", 3, RTDBD_TYPE_INT32, 3);
    EXPECT_EQ(rtdbd_embed_catalog_append(env.rt, &one, 1), RTDBD_EMBED_RESULT_STATE);
}

}  // namespace
