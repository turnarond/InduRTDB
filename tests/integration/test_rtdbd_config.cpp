/**
 * @file test_rtdbd_config.cpp
 * @brief rtdbd 配置校验 + fail-fast 集成测试（B3，v3.7 主题B）
 *
 * 覆盖 B3 验收用例：
 *   - ValidConfigStarts           合法配置（含点位语义）正常启动
 *   - MissingConfigExits2         配置文件不存在 → 退出码 2
 *   - BadEurRangeExits2           EUR 上下限颠倒 → 退出码 2
 *   - UnknownFlagsExits2          meta flags 含未知位 → 退出码 2
 *   - PercentDeadbandNoEurExits2 百分比死区但未启用量程 → 退出码 2
 *   - PolicyMalformedExits2      非法 policy 行 → 退出码 2（v3.9 T3，不静默跳过）
 *   - BadInstanceExits1           非法 --instance 字符 → 退出码 1
 *   - ZeroMaxPointsExits1         --max-points 0 → 退出码 1
 *   - OversizeMaxSubsExits2      --max-subs 超上限 → 退出码 2（配置错误）
 *
 * 注：非法点位语义经 YAML 可选字段（eur_min/eur_max/deadband/flags）表达，
 *     由 indurtdb_load_config 写入元数据区，再由启动校验拦下。
 */
#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

#include <signal.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <indurtdb/indurtdb.h>
#include <rtdbd/protocol.h>

#ifndef RTDBD_BIN
#define RTDBD_BIN ""
#endif

namespace {

std::string make_tmp_file(const std::string& name, const std::string& content)
{
    std::string path = "/tmp/" + name;
    FILE* f = fopen(path.c_str(), "w");
    if (f) {
        fwrite(content.data(), 1, content.size(), f);
        fclose(f);
    }
    return path;
}

/* 运行 rtdbd 到退出，返回退出码；同时捕获 stderr。
 * 带超时保护：超时则 kill 并返回 -2（避免 CI 挂死）。 */
int run_rtdbd(const std::vector<std::string>& args, std::string* err_out)
{
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;

    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[1]);
        std::vector<char*> argv;
        argv.push_back(const_cast<char*>(RTDBD_BIN));
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(RTDBD_BIN, argv.data());
        _exit(127);
    }

    close(pipefd[1]);
    std::string err;
    char buf[4096];

    /* 置非阻塞，避免子进程写满管道而阻塞；配合 WNOHANG 轮询实现超时保护。 */
    int fl = fcntl(pipefd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pipefd[0], F_SETFL, fl | O_NONBLOCK);

    for (int i = 0; i < 250; ++i) {   /* 250 × 20ms = 5s 上限 */
        ssize_t n;
        while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) err.append(buf, (size_t)n);

        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) err.append(buf, (size_t)n);
            close(pipefd[0]);
            if (err_out) *err_out = err;
            return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        }
        usleep(20000);
    }

    kill(pid, SIGKILL);
    int st = 0;
    waitpid(pid, &st, 0);
    close(pipefd[0]);
    if (err_out) *err_out = err;
    return -2;   /* 超时 */
}

int connect_to(const std::string& sock)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sock.c_str(), sizeof(addr.sun_path) - 1);
    for (int i = 0; i < 200; ++i) {
        if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) return fd;
        usleep(10000);
    }
    close(fd);
    return -1;
}

/* 清理某实例的共享内存段。
 * B3 起 fail-fast 退出刻意**保留**段（不销毁数据），故测试须自行收尾，
 * 否则 /dev/shm 会随用例累积占用。
 * 注意：段若已存在，initialize 会 attach 成**非 owner**，此时 shutdown 不 unlink；
 * 故先 attach（解除原 owner 的遗留映射），再由 shm_unlink 直接删除段文件。 */
void drop_segment(const char* instance)
{
    if (indurtdb_initialize(instance, 64, 128) == 0) {
        char name[128];
        snprintf(name, sizeof(name), "/indurtdb_%s", instance);
        indurtdb_detach();          /* 解除映射且不 unlink */
        shm_unlink(name);           /* 显式删除段文件 */
    }
}

bool raw_exchange(int fd, uint16_t op, const void* payload, uint32_t plen,
                  rtdbd_resp_hdr_t* resp, std::vector<uint8_t>* body)
{
    rtdbd_req_hdr_t req;
    memset(&req, 0, sizeof(req));
    req.magic       = RTDBD_MAGIC;
    req.version     = RTDBD_PROTO_VERSION;
    req.opcode      = op;
    req.payload_len = plen;
    if (send(fd, &req, sizeof(req), 0) != (ssize_t)sizeof(req)) return false;
    if (plen && send(fd, payload, plen, 0) != (ssize_t)plen) return false;
    if (recv(fd, resp, sizeof(*resp), 0) != (ssize_t)sizeof(*resp)) return false;
    body->resize(resp->payload_len);
    size_t got = 0;
    while (got < resp->payload_len) {
        ssize_t n = recv(fd, body->data() + got, resp->payload_len - got, 0);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

/* 构造 SET_SUBS 请求：count + ids[1..count]（点位不存在时用于探测上限）。 */
bool set_subs_exchange(int fd, uint32_t count, rtdbd_resp_hdr_t* resp,
                       std::vector<uint8_t>* body)
{
    std::vector<uint8_t> payload(4u + count * 4u);
    memcpy(payload.data(), &count, sizeof(count));
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t id = i + 1u;
        memcpy(payload.data() + 4u + i * 4u, &id, sizeof(id));
    }
    return raw_exchange(fd, RTDBD_OP_SET_SUBS, payload.data(),
                        (uint32_t)payload.size(), resp, body);
}

pid_t spawn_rtdbd(const std::vector<std::string>& args)
{
    pid_t pid = fork();
    if (pid != 0) return pid;

    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(RTDBD_BIN));
    for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);
    execv(RTDBD_BIN, argv.data());
    _exit(127);
}

bool wait_for_rtdbd(pid_t pid, const std::string& sock)
{
    for (int i = 0; i < 300; ++i) {
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) return false;
        struct stat sb;
        if (stat(sock.c_str(), &sb) == 0) return true;
        usleep(10000);
    }
    return false;
}

void stop_rtdbd(pid_t pid, const std::string& sock)
{
    if (pid > 0) {
        kill(pid, SIGTERM);
        int st = 0;
        for (int i = 0; i < 500; ++i) {
            if (waitpid(pid, &st, WNOHANG) == pid) { pid = -1; break; }
            usleep(10000);
        }
        if (pid > 0) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
        }
    }
    unlink(sock.c_str());
}

const char* kValidConfig =
    "points:\n"
    "  - id: 10\n"
    "    name: \"Cfg_Valid\"\n"
    "    type: int32\n"
    "    access: 3\n"
    "    eur_min: 0\n"
    "    eur_max: 100\n"
    "    deadband: 1\n"
    "    flags: 3\n";

/* v3.11：容量配置块在所有点位键之前；CapsFromYaml 用于验证段内键被读取。 */
const char* kCapsConfig =
    "rtdbd:\n"
    "  max_clients: 8\n"
    "  initial_clients: 4\n"
    "  max_subs_per_conn: 4\n"
    "  initial_subs_per_conn: 4\n"
    "  max_batch: 16\n"
    "points:\n"
    "  - id: 10\n"
    "    name: \"Cfg_Caps\"\n"
    "    type: int32\n"
    "    access: 3\n";

const char* kBadEurConfig =
    "points:\n"
    "  - id: 10\n"
    "    name: \"Cfg_BadEur\"\n"
    "    type: int32\n"
    "    access: 3\n"
    "    eur_min: 100\n"
    "    eur_max: 0\n"
    "    flags: 1\n";

const char* kBadFlagsConfig =
    "points:\n"
    "  - id: 10\n"
    "    name: \"Cfg_BadFlags\"\n"
    "    type: int32\n"
    "    access: 3\n"
    "    flags: 128\n";

const char* kBadPctConfig =
    "points:\n"
    "  - id: 10\n"
    "    name: \"Cfg_BadPct\"\n"
    "    type: int32\n"
    "    access: 3\n"
    "    deadband: 10\n"
    "    flags: 6\n";

} // namespace

/* 1. 合法配置（含点位语义）正常启动，不进 fail-fast */
TEST(RtdbdConfig, ValidConfigStarts)
{
    std::string sock = "/tmp/indurtdb_cfg_valid.sock";
    std::string cfg  = make_tmp_file("cfg_valid.yaml", kValidConfig);
    unlink(sock.c_str());
    shm_unlink("/indurtdb_cfg_valid");

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        execl(RTDBD_BIN, "rtdbd",
              "--socket", sock.c_str(),
              "--instance", "cfg_valid",
              "--config", cfg.c_str(),
              "--max-points", "64",
              "--max-subs", "4",
              (char*)NULL);
        _exit(127);
    }

    bool started = false;
    for (int i = 0; i < 300; ++i) {
        struct stat st;
        if (stat(sock.c_str(), &st) == 0) { started = true; break; }
        usleep(10000);
    }
    EXPECT_TRUE(started) << "valid config should start rtdbd";

    kill(pid, SIGTERM);
    int status = 0, reaped = 0;
    for (int i = 0; i < 500; ++i) {          /* 最多 5s，勿阻塞 CI */
        if (waitpid(pid, &status, WNOHANG) == pid) { reaped = 1; break; }
        usleep(10000);
    }
    if (!reaped) { kill(pid, SIGKILL); waitpid(pid, &status, 0); }
    unlink(sock.c_str());
}

/* 2. 配置文件不存在 → 退出码 2 */
TEST(RtdbdConfig, MissingConfigExits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_missing.sock",
        "--instance", "cfg_missing",
        "--config", "/tmp/indurtdb_cfg_does_not_exist.yaml",
        "--max-points", "64",
        "--max-subs", "4"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("invalid config"), std::string::npos) << err;
    drop_segment("cfg_missing");
}

/* 3. EUR 上下限颠倒 → 退出码 2，打印点位与原因 */
TEST(RtdbdConfig, BadEurRangeExits2)
{
    std::string cfg = make_tmp_file("cfg_badeur.yaml", kBadEurConfig);
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_badeur.sock",
        "--instance", "cfg_badeur",
        "--config", cfg.c_str(),
        "--max-points", "64",
        "--max-subs", "4"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("point 10"), std::string::npos) << err;
    EXPECT_NE(err.find("eur_min"), std::string::npos) << err;
    drop_segment("cfg_badeur");
}

/* 4. meta flags 含未知位 → 退出码 2 */
TEST(RtdbdConfig, UnknownFlagsExits2)
{
    std::string err;
    std::string cfg = make_tmp_file("cfg_badflags.yaml", kBadFlagsConfig);
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_badflags.sock",
        "--instance", "cfg_badflags",
        "--config", cfg.c_str(),
        "--max-points", "64",
        "--max-subs", "4"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("flags"), std::string::npos) << err;
    drop_segment("cfg_badflags");
}

/* 6. 百分比死区但量程跨度无效 → 仍正常启动（仅告警），不进 fail-fast。
 *    回归护栏：曾一度把「百分比死区必须同时置 EUR 位」做成致命校验，
 *    结果拒绝了合法配置（主题A 的 NotifyDeadbandPercent 用例因此失败）。
 *    两者正交，故只告警。
 *    进程会常驻，故自行 fork + 探测 sock 出现后 SIGTERM 收尾。 */
TEST(RtdbdConfig, PercentWithoutRangeStillStarts)
{
    std::string cfg  = make_tmp_file("cfg_pctwarn.yaml", kBadPctConfig);
    std::string sock = "/tmp/indurtdb_cfg_pctwarn.sock";
    unlink(sock.c_str());
    shm_unlink("/indurtdb_cfg_pctwarn");

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        execl(RTDBD_BIN, "rtdbd",
              "--socket", sock.c_str(),
              "--instance", "cfg_pctwarn",
              "--config", cfg.c_str(),
              "--max-points", "64",
              "--max-subs", "4",
              (char*)NULL);
        _exit(127);
    }

    bool started = false;
    for (int i = 0; i < 300; ++i) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) {
            /* 提前退出 = 被 fail-fast 拒绝，本用例失败 */
            int code = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            EXPECT_NE(code, 2) << "must not fail-fast on percent-without-range";
            ADD_FAILURE() << "rtdbd exited early with code " << code;
            unlink(sock.c_str());
            return;
        }
        struct stat sb;
        if (stat(sock.c_str(), &sb) == 0) { started = true; break; }
        usleep(10000);
    }
    EXPECT_TRUE(started) << "percent-without-range config should still start rtdbd";

    kill(pid, SIGTERM);
    int st = 0;
    for (int i = 0; i < 500; ++i) {
        if (waitpid(pid, &st, WNOHANG) == pid) { pid = -1; break; }
        usleep(10000);
    }
    if (pid > 0) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
    unlink(sock.c_str());
}

/* 7. 运行期 SET_META 写入非法 meta → 被拒（BAD_REQUEST），不落盘。
 *    护栏：若写路径不校验，非法 meta 会留存在段里，导致下次启动 fail-fast。 */
TEST(RtdbdConfig, SetMetaRejectsInvalid)
{
    std::string sock = "/tmp/indurtdb_cfg_setmeta.sock";
    std::string cfg  = make_tmp_file("cfg_setmeta.yaml", kValidConfig);
    unlink(sock.c_str());
    shm_unlink("/indurtdb_cfg_setmeta");

    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        execl(RTDBD_BIN, "rtdbd",
              "--socket", sock.c_str(),
              "--instance", "cfg_setmeta",
              "--config", cfg.c_str(),
              "--max-points", "64",
              "--max-subs", "4",
              (char*)NULL);
        _exit(127);
    }

    int fd = -1;
    for (int i = 0; i < 300; ++i) {
        fd = connect_to(sock);
        if (fd >= 0) break;
        usleep(10000);
    }
    ASSERT_GE(fd, 0);

    char pol[128];
    snprintf(pol, sizeof(pol), "%lu:*:0:63\n", (unsigned long)getuid());
    std::string pol_path = make_tmp_file("cfg_setmeta_pol.txt", pol);

    /* 重启一次让新实例加载 policy（策略在启动时读取） */
    kill(pid, SIGTERM);
    { int st=0; for (int i=0;i<500;++i){ if (waitpid(pid,&st,WNOHANG)==pid){pid=-1;break;} usleep(10000);} }
    if (pid > 0) { kill(pid, SIGKILL); int st=0; waitpid(pid,&st,0); }
    unlink(sock.c_str());

    pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        execl(RTDBD_BIN, "rtdbd",
              "--socket", sock.c_str(),
              "--instance", "cfg_setmeta",
              "--policy", pol_path.c_str(),
              "--config", cfg.c_str(),
              "--max-points", "64",
              "--max-subs", "4",
              (char*)NULL);
        _exit(127);
    }
    for (int i = 0; i < 300; ++i) { if (connect_to(sock) >= 0) break; usleep(10000); }
    fd = connect_to(sock);
    ASSERT_GE(fd, 0);

    /* 非法 meta：EUR 开启但上下限颠倒 */
    rtdbd_set_meta_req_t s;
    memset(&s, 0, sizeof(s));
    s.point_id = 10;
    s.meta.flags   = 1;      /* INDURTDB_META_FLAG_EUR */
    s.meta.eur_min = 100.0;
    s.meta.eur_max = 0.0;

    rtdbd_resp_hdr_t resp;
    std::vector<uint8_t> body;
    ASSERT_TRUE(raw_exchange(fd, RTDBD_OP_SET_META, &s, sizeof(s), &resp, &body));
    EXPECT_EQ(resp.status, RTDBD_ST_BAD_REQUEST)
        << "SET_META with invalid meta must be rejected at write time";

    close(fd);
    kill(pid, SIGTERM);
    { int st=0; for (int i=0;i<500;++i){ if (waitpid(pid,&st,WNOHANG)==pid){pid=-1;break;} usleep(10000);} }
    if (pid > 0) { kill(pid, SIGKILL); int st=0; waitpid(pid,&st,0); }
    unlink(sock.c_str());
}

/* 8. 配置校验失败退出（exit 2）后，共享内存段仍存在（不得被 unlink 销毁）。
 *    护栏：曾用 indurtdb_shutdown() 退出，owner 语义会 shm_unlink 整个段，
 *    把「配置写错」变成「数据销毁」。 */
TEST(RtdbdConfig, Exit2PreservesSegment)
{
    std::string cfg  = make_tmp_file("cfg_preserve.yaml", kBadEurConfig);
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_preserve.sock",
        "--instance", "cfg_preserve",
        "--config", cfg.c_str(),
        "--max-points", "64",
        "--max-subs", "4"
    }, &err);
    ASSERT_EQ(code, 2) << err;

    /* 段应仍在：attach 后能读到 magic */
    EXPECT_EQ(indurtdb_initialize("cfg_preserve", 64, 128), 0)
        << "segment must survive a fail-fast exit";
    EXPECT_EQ(indurtdb_self_check(), INDURTDB_HEALTH_OK);
    indurtdb_detach();
    drop_segment("cfg_preserve");   /* 本用例验证段存活，验完自行清理 */
}

/* 9. 非法 policy 行 → fail-fast 退出码 2（v3.9 T3）。
 *    护栏一：旧实现对格式不符的行静默 continue —— 坏策略等同「拒绝所有写」
 *            却启动成功，运维无从察觉。
 *    护栏二：policy 加载失败曾以退出码 1 退出，而 supervisor/systemd 只对
 *            致命码 2/4 停止 respawn → 坏策略会触发无限重启循环。 */
TEST(RtdbdConfig, PolicyMalformedExits2)
{
    /* 3 段是 v3.9 之前的旧格式，现已非合法输入（须写 uid:partition|*:min:max） */
    std::string pol = make_tmp_file("cfg_badpolicy.txt", "1000:0:999\n");
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_badpolicy.sock",
        "--instance", "cfg_badpolicy",
        "--policy", pol.c_str(),
        "--max-points", "64",
        "--max-subs", "4"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("invalid policy"), std::string::npos) << err;
    EXPECT_NE(err.find("line 1"), std::string::npos) << err;
    drop_segment("cfg_badpolicy");
}

/* 10. 非法 --instance 字符 → 退出码 1 */
TEST(RtdbdConfig, BadInstanceExits1)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_badinst.sock",
        "--instance", "bad/instance",
        "--max-points", "64",
        "--max-subs", "4"
    }, &err);
    EXPECT_EQ(code, 1) << err;
    EXPECT_NE(err.find("invalid --instance"), std::string::npos) << err;
}

/* 7. --max-points 0 → 退出码 1 */
TEST(RtdbdConfig, ZeroMaxPointsExits1)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_zeropt.sock",
        "--instance", "cfg_zeropt",
        "--max-points", "0",
        "--max-subs", "4"
    }, &err);
    EXPECT_EQ(code, 1) << err;
    EXPECT_NE(err.find("invalid --max-points"), std::string::npos) << err;
}

/* 8. --max-subs 超上限 → 退出码 2（配置错误，supervisor 不 respawn） */
TEST(RtdbdConfig, OversizeMaxSubsExits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_bigsub.sock",
        "--instance", "cfg_bigsub",
        "--max-points", "64",
        "--max-subs", "10001"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("invalid --max-subs"), std::string::npos) << err;
}

/* v3.11 Phase 5：YAML 容量键生效（通过 SET_SUBS 上限观测 max_subs）。 */
TEST(RtdbdConfig, CapsFromYaml)
{
    std::string sock = "/tmp/indurtdb_cfg_caps.sock";
    std::string cfg  = make_tmp_file("cfg_caps.yaml", kCapsConfig);
    unlink(sock.c_str());
    shm_unlink("/indurtdb_cfg_caps");

    pid_t pid = spawn_rtdbd({
        "--socket", sock,
        "--instance", "cfg_caps",
        "--config", cfg,
        "--max-points", "64"
    });
    ASSERT_GT(pid, 0);
    if (!wait_for_rtdbd(pid, sock)) {
        stop_rtdbd(pid, sock);
        FAIL() << "rtdbd did not start with caps config";
    }

    int fd = connect_to(sock);
    if (fd < 0) { stop_rtdbd(pid, sock); FAIL() << "connect failed"; }

    rtdbd_resp_hdr_t resp;
    std::vector<uint8_t> body;
    ASSERT_TRUE(set_subs_exchange(fd, 5, &resp, &body));
    EXPECT_EQ(resp.status, RTDBD_ST_BAD_REQUEST)
        << "YAML max_subs_per_conn=4 must reject 5 subscriptions";

    close(fd);
    stop_rtdbd(pid, sock);
    drop_segment("cfg_caps");
}

/* v3.11 Phase 5：CLI 覆盖 YAML（4 -> 5）后，5 个订阅通过上限检查。 */
TEST(RtdbdConfig, CliOverridesYaml)
{
    std::string sock = "/tmp/indurtdb_cfg_override.sock";
    std::string cfg  = make_tmp_file("cfg_override.yaml", kCapsConfig);
    unlink(sock.c_str());
    shm_unlink("/indurtdb_cfg_override");

    pid_t pid = spawn_rtdbd({
        "--socket", sock,
        "--instance", "cfg_override",
        "--config", cfg,
        "--max-points", "64",
        "--max-subs", "5"
    });
    ASSERT_GT(pid, 0);
    if (!wait_for_rtdbd(pid, sock)) {
        stop_rtdbd(pid, sock);
        FAIL() << "rtdbd did not start with CLI override";
    }

    int fd = connect_to(sock);
    if (fd < 0) { stop_rtdbd(pid, sock); FAIL() << "connect failed"; }

    rtdbd_resp_hdr_t resp;
    std::vector<uint8_t> body;
    ASSERT_TRUE(set_subs_exchange(fd, 5, &resp, &body));
    EXPECT_EQ(resp.status, RTDBD_ST_NOT_FOUND)
        << "CLI --max-subs 5 must override YAML max_subs_per_conn=4";

    close(fd);
    stop_rtdbd(pid, sock);
    drop_segment("cfg_override");
}

/* v3.11 Phase 5：旧的 --max-subs 4 仍有效；未显式给 initial_subs 时自动收敛。 */
TEST(RtdbdConfig, LegacyMaxSubsStillWorks)
{
    std::string sock = "/tmp/indurtdb_cfg_legacy.sock";
    unlink(sock.c_str());
    shm_unlink("/indurtdb_cfg_legacy");

    pid_t pid = spawn_rtdbd({
        "--socket", sock,
        "--instance", "cfg_legacy",
        "--max-points", "64",
        "--max-subs", "4"
    });
    ASSERT_GT(pid, 0);
    if (!wait_for_rtdbd(pid, sock)) {
        stop_rtdbd(pid, sock);
        FAIL() << "legacy --max-subs 4 must still start";
    }

    int fd = connect_to(sock);
    if (fd < 0) { stop_rtdbd(pid, sock); FAIL() << "connect failed"; }

    rtdbd_resp_hdr_t resp;
    std::vector<uint8_t> body;
    ASSERT_TRUE(set_subs_exchange(fd, 5, &resp, &body));
    EXPECT_EQ(resp.status, RTDBD_ST_BAD_REQUEST);
    ASSERT_TRUE(set_subs_exchange(fd, 4, &resp, &body));
    EXPECT_EQ(resp.status, RTDBD_ST_NOT_FOUND)
        << "count=4 must pass the limit and reach point validation";

    close(fd);
    stop_rtdbd(pid, sock);
    drop_segment("cfg_legacy");
}

TEST(RtdbdConfig, InitialClientsGtMaxExits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_initcli.sock",
        "--instance", "cfg_initcli",
        "--max-points", "64",
        "--max-clients", "4",
        "--initial-clients", "5"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("initial_clients"), std::string::npos) << err;
}

TEST(RtdbdConfig, InitialSubsGtMaxExits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_initsub.sock",
        "--instance", "cfg_initsub",
        "--max-points", "64",
        "--max-subs", "4",
        "--initial-subs", "5"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("initial_subs_per_conn"), std::string::npos) << err;
}

TEST(RtdbdConfig, MaxClientsOver128Exits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_maxcli.sock",
        "--instance", "cfg_maxcli",
        "--max-points", "64",
        "--max-clients", "129"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("max_clients"), std::string::npos) << err;
}

TEST(RtdbdConfig, MaxBatchOver1024Exits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_maxbatch.sock",
        "--instance", "cfg_maxbatch",
        "--max-points", "64",
        "--max-batch", "1025"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("max_batch"), std::string::npos) << err;
}

TEST(RtdbdConfig, ZeroMaxBatchExits2)
{
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_zerobatch.sock",
        "--instance", "cfg_zerobatch",
        "--max-points", "64",
        "--max-batch", "0"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("max_batch"), std::string::npos) << err;
}

TEST(RtdbdConfig, UnknownRtdbdKeyExits2)
{
    std::string cfg = make_tmp_file("cfg_unknown_key.yaml",
                                    "rtdbd:\n  bogus_key: 1\n");
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_unknown.sock",
        "--instance", "cfg_unknown",
        "--config", cfg,
        "--max-points", "64"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("invalid config"), std::string::npos) << err;
    EXPECT_NE(err.find("line 2"), std::string::npos) << err;
}

namespace {

/* 启动 CLI rtdbd、写入 source_ts_ns=0、GET 读回 source_ts_ns；失败返回 UINT64_MAX。 */
uint64_t cli_write_zero_ts_get(const char* instance, const char* policy_tag,
                               bool normalize)
{
    std::string sock = std::string("/tmp/indurtdb_") + instance + ".sock";
    std::string cfg = make_tmp_file(std::string(policy_tag) + ".yaml", kValidConfig);
    char pol[128];
    snprintf(pol, sizeof(pol), "%lu:*:0:63\n", (unsigned long)getuid());
    std::string pol_path = make_tmp_file(std::string(policy_tag) + "_pol.txt", pol);
    unlink(sock.c_str());
    shm_unlink((std::string("/indurtdb_") + instance).c_str());

    std::vector<std::string> args = {
        "--socket", sock, "--instance", instance, "--config", cfg,
        "--policy", pol_path, "--max-points", "64", "--max-subs", "4"
    };
    if (normalize) args.push_back("--normalize-source-ts");

    pid_t pid = spawn_rtdbd(args);
    if (pid <= 0) return UINT64_MAX;
    if (!wait_for_rtdbd(pid, sock)) {
        stop_rtdbd(pid, sock);
        return UINT64_MAX;
    }
    int fd = connect_to(sock);
    if (fd < 0) {
        stop_rtdbd(pid, sock);
        return UINT64_MAX;
    }

    rtdbd_write_req_t w;
    memset(&w, 0, sizeof(w));
    int32_t iv = 123;
    w.point_id = 10;
    w.type = RTDBD_TYPE_INT32;
    memcpy(&w.value_bits, &iv, sizeof(iv));
    w.source_ts_ns = 0;
    rtdbd_resp_hdr_t resp;
    std::vector<uint8_t> body;
    uint64_t got = UINT64_MAX;
    if (raw_exchange(fd, RTDBD_OP_WRITE, &w, sizeof(w), &resp, &body) &&
        resp.status == RTDBD_ST_OK) {
        rtdbd_get_req_t q;
        q.point_id = 10;
        if (raw_exchange(fd, RTDBD_OP_GET, &q, sizeof(q), &resp, &body) &&
            resp.status == RTDBD_ST_OK && body.size() == sizeof(rtdbd_get_resp_t)) {
            rtdbd_get_resp_t g;
            memcpy(&g, body.data(), sizeof(g));
            got = g.source_ts_ns;
        }
    }
    close(fd);
    stop_rtdbd(pid, sock);
    drop_segment(instance);
    unlink(cfg.c_str());
    unlink(pol_path.c_str());
    return got;
}

}  // namespace

/* issue #42：--normalize-source-ts 默认关闭，source_ts_ns=0 原样保留。 */
TEST(RtdbdConfig, CliNormalizeSourceTsDefaultOffKeepsZero)
{
    uint64_t ts = cli_write_zero_ts_get("cfg_norm_off", "cfg_norm_off", false);
    ASSERT_NE(ts, UINT64_MAX);
    EXPECT_EQ(ts, 0u);
}

/* issue #42：--normalize-source-ts 打开后，0 时间戳归一化为墙钟。 */
TEST(RtdbdConfig, CliNormalizeSourceTsWritesWallClock)
{
    uint64_t ts = cli_write_zero_ts_get("cfg_norm_on", "cfg_norm_on", true);
    ASSERT_NE(ts, UINT64_MAX);
    EXPECT_GT(ts, 1700000000000000000ull);
}

/* issue #42：sync: 段不支持键 fail-fast（退出码 2 + 行号）。 */
TEST(RtdbdConfig, SyncUnsupportedKeyExits2)
{
    std::string cfg = make_tmp_file("cfg_sync_bad.yaml",
                                    "sync:\n"
                                    "  node_id: n1\n"
                                    "  service_ids: \"1,2\"\n"
                                    "points:\n");
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_sync_bad.sock",
        "--instance", "cfg_sync_bad",
        "--config", cfg,
        "--max-points", "64"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("invalid config"), std::string::npos) << err;
    EXPECT_NE(err.find("line 3"), std::string::npos) << err;
}

#ifndef TEST_VSOA_BUILD
/* issue #42：OFF 构建下 sync.enabled=true 配置校验失败（退出码 2）。 */
TEST(RtdbdConfig, SyncEnabledTrueWithoutVsoaExits2)
{
    std::string cfg = make_tmp_file("cfg_sync_en.yaml",
                                    "sync:\n"
                                    "  enabled: true\n");
    std::string err;
    int code = run_rtdbd({
        "--socket", "/tmp/indurtdb_cfg_sync_en.sock",
        "--instance", "cfg_sync_en",
        "--config", cfg,
        "--max-points", "64"
    }, &err);
    EXPECT_EQ(code, 2) << err;
    EXPECT_NE(err.find("sync.enabled=true requires INDURTDB_ENABLE_VSOA=ON"),
              std::string::npos) << err;
}
#endif

/* issue #42 评审 P1-1：--supervise + 非法 --sync-self-addr 必须立即退出码 1，不无限 respawn。 */
TEST(RtdbdConfig, SupervisorInvalidSyncSelfAddrExits1)
{
    std::string err;
    int code = run_rtdbd({
        "--supervise",
        "--socket", "/tmp/indurtdb_cfg_sup_bad.sock",
        "--instance", "cfg_sup_bad",
        "--max-points", "64",
        "--sync-self-addr", "not-an-ip"
    }, &err);
    EXPECT_EQ(code, 1);
    if (code == 1) {
        EXPECT_NE(err.find("invalid --sync-self-addr"), std::string::npos) << err;
    }
}

/* issue #42 评审 P1-1 扩展：YAML sync.self_addr 非法在 supervisor 下应为配置错误(2)且停止 respawn。 */
TEST(RtdbdConfig, SupervisorInvalidSyncSelfAddrYamlExits2)
{
    std::string cfg = make_tmp_file("cfg_sup_badyaml.yaml",
                                    "sync:\n"
                                    "  self_addr: not-an-ip\n");
    std::string err;
    int code = run_rtdbd({
        "--supervise",
        "--socket", "/tmp/indurtdb_cfg_sup_badyaml.sock",
        "--instance", "cfg_sup_badyaml",
        "--config", cfg,
        "--max-points", "64"
    }, &err);
    EXPECT_EQ(code, 2);
    if (code == 2) {
        EXPECT_NE(err.find("invalid --sync-self-addr"), std::string::npos) << err;
    }
}

int main(int argc, char** argv)
{
    ::testing::InitGoogleTest(&argc, argv);
    if (std::string(RTDBD_BIN).empty()) {
        fprintf(stderr, "RTDBD_BIN not defined\n");
        return 1;
    }
    return RUN_ALL_TESTS();
}
