/**
 * @file test_hc_agent_cli.cpp
 * @brief h-C 设备侧代理 CLI 凭据注入黑盒测试（ON-only，跑真实代理二进制）。
 *
 * 覆盖：
 *   1) --token-ro-file/--token-admin-file 从文件注入预共享 token，代理起得来、
 *      外部 client 经口令准入后只读 URL 可往返；
 *   2) 代理进程的命令行不含 token 值（/proc/<pid>/cmdline 断言）——凭据不进 argv；
 *   3) 文件内容真实参与 hello 鉴权：文件里放错 token → 代理起不来（退出码 3）；
 *   4) 缺 token 源、token 文件读不出、argv 与文件并存 → 一律 fail-closed（退出码 2）。
 */
#include <gtest/gtest.h>

#include <vsoa_client.h>

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <rtdbd/protocol.h>  /* POD + RTDBD_PARTITION_ALL */
}

#ifndef AGENT_BIN
#define AGENT_BIN "../build/rtdbd-device-agent"
#endif
#ifndef RTDBD_BIN
#define RTDBD_BIN "../build/rtdbd/rtdbd"
#endif

namespace {

static bool write_text(const std::string &path, const std::string &text)
{
    FILE *f = fopen(path.c_str(), "w");
    if (!f) return false;
    fputs(text.c_str(), f);
    fclose(f);
    return true;
}

static std::string read_text(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return std::string();
    char buf[4096] = {0};
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    return std::string(buf, n);
}

static bool read_port(const std::string &path, uint16_t &out)
{
    FILE *f = fopen(path.c_str(), "r");
    if (!f) return false;
    unsigned v = 0;
    int rc = fscanf(f, "%u", &v);
    fclose(f);
    if (rc != 1 || v == 0u || v > 65535u) return false;
    out = (uint16_t)v;
    return true;
}

/* 启动代理二进制：argv 只传文件路径，token 值不出现在命令行。 */
static pid_t spawn_agent(const std::vector<std::string> &args,
                          const std::string &err_path)
{
    std::vector<char *> argv;
    argv.push_back(const_cast<char *>(AGENT_BIN));
    for (const auto &a : args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid != 0) return pid;
    int fd = open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        (void)dup2(fd, STDERR_FILENO);
        (void)dup2(fd, STDOUT_FILENO);
        close(fd);
    }
    execv(AGENT_BIN, argv.data());
    _exit(127);
}

static int wait_exit(pid_t pid)
{
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    if (WIFEXITED(st)) return WEXITSTATUS(st);
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return -1;
}

struct RpcR {
    bool done = false;
    uint8_t status = 0;
    size_t len = 0;
};

static void on_rpc(void *arg, vsoa_client_t *, vsoa_header_t *h, vsoa_payload_t *)
{
    RpcR *r = (RpcR *)arg;
    r->done = true;
    if (h) r->status = h->status;
}

class HcAgentCliTest : public ::testing::Test {
protected:
    std::string dir;
    pid_t rtdbd_pid = -1;
    uint16_t up_port = 0;

    std::string p(const std::string &name) const { return dir + "/" + name; }

    void SetUp() override
    {
        char tmpl[] = "/tmp/hc_agent_cli_XXXXXX";
        char *d = mkdtemp(tmpl);
        ASSERT_NE(d, nullptr);
        dir = d;

        ASSERT_TRUE(write_text(p("cfg.yaml"), "points: []\n"));
        ASSERT_TRUE(write_text(p("policy.txt"), "0:*:0:999\n"));
        /* rtdbd 侧预置：token 名 + service_id 必须与代理 hello 逐字一致。 */
        ASSERT_TRUE(write_text(p("tokens.txt"),
                               "tok-agent-ro 0 0 agent-ro plc\n"
                               "tok-agent-admin 0 0 agent-admin sync_admin\n"));

        rtdbd_pid = fork();
        ASSERT_GE(rtdbd_pid, 0);
        if (rtdbd_pid == 0) {
            execl(RTDBD_BIN, "rtdbd", "--socket", p("rtdbd.sock").c_str(),
                  "--instance", "hc_agent_cli", "--config", p("cfg.yaml").c_str(),
                  "--policy", p("policy.txt").c_str(),
                  "--max-points", "64", "--max-subs", "4",
                  "--vsoa-port", "0", "--vsoa-port-file", p("vsoa.port").c_str(),
                  /* peer server 用临时端口：避免与并行跑的其它 VSOA 用例抢 18998。 */
                  "--vsoa-peer-port", "0",
                  "--vsoa-token-file", p("tokens.txt").c_str(), (char *)NULL);
            _exit(127);
        }
        for (int i = 0; i < 400 && up_port == 0; ++i) {
            read_port(p("vsoa.port"), up_port);
            if (up_port == 0) usleep(10000);
        }
        ASSERT_NE(up_port, 0u) << "rtdbd VSOA not ready";
    }

    void TearDown() override
    {
        if (rtdbd_pid > 0) {
            kill(rtdbd_pid, SIGTERM);
            int st = 0;
            waitpid(rtdbd_pid, &st, 0);
            rtdbd_pid = -1;
        }
        /* 清理：逐个 unlink 已知文件再 rmdir（不调 shell，避免 system() 告警与注入面）。 */
        static const char *kFiles[] = {
            "cfg.yaml", "policy.txt", "tokens.txt", "vsoa.port", "agent.port",
            "agent.log", "agent_passwd", "tok_ro", "tok_admin", "rtdbd.sock",
        };
        for (const char *f : kFiles) (void)unlink(p(f).c_str());
        (void)rmdir(dir.c_str());
    }

    /* 代理默认参数（凭据一律走文件）。 */
    std::vector<std::string> agent_args(const std::string &ro_file,
                                         const std::string &admin_file) const
    {
        std::vector<std::string> a = {
            "--agent-bind", "127.0.0.1",
            "--agent-port", "0",
            "--agent-port-file", p("agent.port"),
            "--agent-passwd-file", p("agent_passwd"),
            "--upstream-host", "127.0.0.1",
            "--upstream-port", std::to_string(up_port),
        };
        if (!ro_file.empty()) { a.push_back("--token-ro-file"); a.push_back(p(ro_file)); }
        if (!admin_file.empty()) { a.push_back("--token-admin-file"); a.push_back(p(admin_file)); }
        return a;
    }
};

/* 1+2：文件注入可用，且命令行不含 token 值。 */
TEST_F(HcAgentCliTest, TokenFileInjectionWorksAndKeepsTokenOutOfArgv)
{
    ASSERT_TRUE(write_text(p("agent_passwd"), "e2e-pass\n"));
    ASSERT_TRUE(write_text(p("tok_ro"), "tok-agent-ro\n"));
    ASSERT_TRUE(write_text(p("tok_admin"), "tok-agent-admin\n"));

    pid_t apid = spawn_agent(agent_args("tok_ro", "tok_admin"), p("agent.log"));
    ASSERT_GT(apid, 0);

    uint16_t agent_port = 0;
    for (int i = 0; i < 400 && agent_port == 0; ++i) {
        read_port(p("agent.port"), agent_port);
        if (agent_port == 0) usleep(10000);
    }
    ASSERT_NE(agent_port, 0u) << "agent did not start: " << read_text(p("agent.log"));

    /* 命令行不得出现 token 值（ps 可见即泄漏）。 */
    std::string cmdline = read_text("/proc/" + std::to_string(apid) + "/cmdline");
    EXPECT_EQ(cmdline.find("tok-agent-ro"), std::string::npos)
        << "token leaked into argv: " << cmdline;
    EXPECT_EQ(cmdline.find("tok-agent-admin"), std::string::npos)
        << "token leaked into argv: " << cmdline;

    /* 外部 client：口令准入 + 只读 URL 往返。 */
    vsoa_client_t *c = vsoa_client_create(nullptr, nullptr);
    ASSERT_NE(c, nullptr);
    struct sockaddr_in a; memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET; a.sin_port = htons(agent_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timespec ts; ts.tv_sec = 3; ts.tv_nsec = 0;
    char info[256] = {0};
    ASSERT_TRUE(vsoa_client_connect(c, (struct sockaddr *)&a, sizeof(a),
                                    &ts, "e2e-pass", info, sizeof(info))) << info;

    rtdbd_list_req_t req{}; req.partition = RTDBD_PARTITION_ALL; req.max = 10;
    vsoa_url_t u; memset(&u, 0, sizeof(u));
    char us[] = "/indurtdb/v1/point/list"; u.url = us; u.url_len = strlen(us);
    vsoa_payload_t pl; memset(&pl, 0, sizeof(pl));
    pl.data = &req; pl.data_len = sizeof(req);
    RpcR r;
    ASSERT_TRUE(vsoa_client_call(c, VSOA_CLIENT_RPC_METHOD_GET, &u, &pl, on_rpc, &r, &ts));
    for (int i = 0; i < 400 && !r.done; ++i) {
        fd_set rf; FD_ZERO(&rf);
        vsoa_client_fds(c, &rf);
        struct timeval tv; tv.tv_sec = 0; tv.tv_usec = 10000;
        if (select(FD_SETSIZE, &rf, nullptr, nullptr, &tv) > 0)
            vsoa_client_input_fds(c, &rf);
    }
    ASSERT_TRUE(r.done) << "no reply from agent";
    EXPECT_EQ(r.status, 0x80);

    vsoa_client_close(c);
    kill(apid, SIGTERM);
    int st = 0; waitpid(apid, &st, 0);
}

/* 3：文件内容真实参与 hello 鉴权——错 token 必须起不来。 */
TEST_F(HcAgentCliTest, WrongTokenInFileFailsAgentStartup)
{
    ASSERT_TRUE(write_text(p("agent_passwd"), "e2e-pass\n"));
    ASSERT_TRUE(write_text(p("tok_ro"), "tok-bogus\n"));
    ASSERT_TRUE(write_text(p("tok_admin"), "tok-agent-admin\n"));

    pid_t apid = spawn_agent(agent_args("tok_ro", "tok_admin"), p("agent.log"));
    ASSERT_GT(apid, 0);
    int rc = wait_exit(apid);
    EXPECT_EQ(rc, 3) << "agent should fail on upstream hello with wrong token";
    EXPECT_NE(read_text(p("agent.log")).find("create failed"), std::string::npos);
}

/* 4a：缺 token 源 → fail-closed（退出码 2）。 */
TEST_F(HcAgentCliTest, MissingTokenSourceFailsClosed)
{
    ASSERT_TRUE(write_text(p("agent_passwd"), "e2e-pass\n"));
    pid_t apid = spawn_agent(agent_args("", ""), p("agent.log"));
    ASSERT_GT(apid, 0);
    EXPECT_EQ(wait_exit(apid), 2);
    EXPECT_NE(read_text(p("agent.log")).find("required"), std::string::npos);
}

/* 4b：token 文件读不出 → fail-closed（退出码 2），不得用空串顶替。 */
TEST_F(HcAgentCliTest, UnreadableTokenFileFailsClosed)
{
    ASSERT_TRUE(write_text(p("agent_passwd"), "e2e-pass\n"));
    ASSERT_TRUE(write_text(p("tok_ro"), "tok-agent-ro\n"));
    std::vector<std::string> args = agent_args("tok_ro", "tok_admin");
    args[args.size() - 1] = p("no_such_token_file");
    pid_t apid = spawn_agent(args, p("agent.log"));
    ASSERT_GT(apid, 0);
    EXPECT_EQ(wait_exit(apid), 2);
    EXPECT_NE(read_text(p("agent.log")).find("cannot read --token-admin-file"),
              std::string::npos);
}

/* 4c：argv 与文件并存 → 歧义，fail-closed（退出码 2）。 */
TEST_F(HcAgentCliTest, ArgvAndFileTokenAreMutuallyExclusive)
{
    ASSERT_TRUE(write_text(p("agent_passwd"), "e2e-pass\n"));
    ASSERT_TRUE(write_text(p("tok_ro"), "tok-agent-ro\n"));
    ASSERT_TRUE(write_text(p("tok_admin"), "tok-agent-admin\n"));
    std::vector<std::string> args = agent_args("tok_ro", "tok_admin");
    args.push_back("--token-ro");
    args.push_back("tok-agent-ro");
    pid_t apid = spawn_agent(args, p("agent.log"));
    ASSERT_GT(apid, 0);
    EXPECT_EQ(wait_exit(apid), 2);
    EXPECT_NE(read_text(p("agent.log")).find("mutually exclusive"), std::string::npos);
}

} // namespace
