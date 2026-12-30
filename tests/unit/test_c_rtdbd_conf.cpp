// issue #42：rtdbd_conf `sync:` 段解析（支持子集 + 不支持键 fail-fast）。
#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

#include "rtdbd_conf.h"

namespace {

std::string write_cfg(const std::string& body, std::string* path_out)
{
    static int seq = 0;
    char path[128];
    snprintf(path, sizeof(path), "/tmp/conf_sync_%d_%d.yaml", (int)getpid(), ++seq);
    FILE* f = fopen(path, "w");
    if (f) {
        fwrite(body.data(), 1, body.size(), f);
        fclose(f);
    }
    *path_out = path;
    return body;
}

TEST(RtdbdConfSync, ParsesSupportedKeysAndStopsAtPoints)
{
    std::string path;
    write_cfg(
        "# header\n"
        "sync:\n"
        "  node_id: \"nodeA\"\n"
        "  self_addr: '192.168.10.20'\n"
        "  peers_file: /tmp/peers.txt\n"
        "  enabled: true\n"
        "points:\n"
        "  - id: 1\n"
        "    name: \"p\"\n"
        "    type: int32\n",
        &path);

    rtdbd_conf_t c;
    uint32_t line = 99;
    ASSERT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), 0);
    EXPECT_EQ(line, 0u);
    EXPECT_STREQ(c.sync_node_id, "nodeA");
    EXPECT_STREQ(c.sync_self_addr, "192.168.10.20");
    EXPECT_STREQ(c.sync_peers_file, "/tmp/peers.txt");
    EXPECT_EQ(c.sync_enabled, (uint8_t)RTDBD_CONF_SYNC_ENABLED_TRUE);
    unlink(path.c_str());
}

TEST(RtdbdConfSync, RejectsUnsupportedKeyWithLineNumber)
{
    std::string path;
    write_cfg(
        "sync:\n"
        "  node_id: n1\n"
        "  service_ids: \"1,2\"\n"
        "points:\n",
        &path);

    rtdbd_conf_t c;
    uint32_t line = 0;
    EXPECT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), -1);
    EXPECT_EQ(line, 3u);
    unlink(path.c_str());
}

TEST(RtdbdConfSync, RejectsUnsupportedListenKeyWithLineNumber)
{
    std::string path;
    write_cfg(
        "sync:\n"
        "  listen: 0.0.0.0\n",
        &path);

    rtdbd_conf_t c;
    uint32_t line = 0;
    EXPECT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), -1);
    EXPECT_EQ(line, 2u);
    unlink(path.c_str());
}

TEST(RtdbdConfSync, RejectsInvalidEnabledAndEmptyString)
{
    std::string path;
    write_cfg("sync:\n  enabled: maybe\n", &path);
    rtdbd_conf_t c;
    uint32_t line = 0;
    EXPECT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), -1);
    EXPECT_EQ(line, 2u);
    unlink(path.c_str());

    write_cfg("sync:\n  node_id: \"\"\n", &path);
    line = 0;
    EXPECT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), -1);
    EXPECT_EQ(line, 2u);
    unlink(path.c_str());
}

TEST(RtdbdConfSync, RejectsInlineMapAndNonKeyLine)
{
    std::string path;
    write_cfg("sync: {node_id: a}\n", &path);
    rtdbd_conf_t c;
    uint32_t line = 0;
    EXPECT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), -1);
    EXPECT_EQ(line, 1u);
    unlink(path.c_str());

    write_cfg("sync:\n  - not-a-key\n", &path);
    line = 0;
    EXPECT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), -1);
    EXPECT_EQ(line, 2u);
    unlink(path.c_str());
}

TEST(RtdbdConfSync, EnabledFalseAndFollowingRtdbdSection)
{
    std::string path;
    write_cfg(
        "sync:\n"
        "  node_id: nodeB\n"
        "  enabled: false\n"
        "rtdbd:\n"
        "  max_clients: 8\n",
        &path);
    rtdbd_conf_t c;
    uint32_t line = 0;
    ASSERT_EQ(rtdbd_conf_load(&c, path.c_str(), &line), 0);
    EXPECT_STREQ(c.sync_node_id, "nodeB");
    EXPECT_EQ(c.sync_enabled, (uint8_t)RTDBD_CONF_SYNC_ENABLED_FALSE);
    EXPECT_EQ(c.max_clients, 8u);
    unlink(path.c_str());
}

}  // namespace
