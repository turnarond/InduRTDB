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

#include <cerrno>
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

}  // namespace
