// issue #30 缺陷3：connector 断连判定与状态清理纯逻辑（OFF 构建可跑，无 SDK 依赖）。
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

#include "vsoa/vsoa_connector.h"

/* GREEN 阶段在 vsoa_connector.h 公开；RED 阶段本地声明，使"实现缺失"表现为链接失败。 */
extern "C" {
bool rtdbd_connector_disconnect_should_rebuild(bool input_ok, bool sdk_connected);
void rtdbd_connector_disconnect_reset(uint8_t *hello_ok,
                                      rtdbd_peer_digest_t *peer_state,
                                      uint64_t *last_sync_hello_ns);
}

TEST(ConnectorReconnect, BothDisconnectSignalsTriggerRebuild)
{
    // SDK 在 input_fds 中先置 connected=false 再返回 false：两端一致才重建。
    EXPECT_TRUE(rtdbd_connector_disconnect_should_rebuild(false, false));
}

TEST(ConnectorReconnect, SingleSignalDoesNotTriggerRebuild)
{
    // 瞬时读错误但 SDK 仍报已连接：不重建，避免抖动。
    EXPECT_FALSE(rtdbd_connector_disconnect_should_rebuild(false, true));
    // input 正常但 SDK 报断连：由 refresh_once 的 is_connect 检测，不在 input 路径重建。
    EXPECT_FALSE(rtdbd_connector_disconnect_should_rebuild(true, false));
}

TEST(ConnectorReconnect, HealthyLinkDoesNotTriggerRebuild)
{
    EXPECT_FALSE(rtdbd_connector_disconnect_should_rebuild(true, true));
}

/* 源码契约守卫：纯函数本身无法证明三个主循环钩子真的调用了它。
 * 删除任一调用点（例如注释掉 input/refresh/retry 中的清理）本用例必须变红。 */
static std::string function_body(const std::string &src, const std::string &signature)
{
    const size_t start = src.find(signature);
    if (start == std::string::npos) return {};
    const size_t open = src.find('{', start);
    if (open == std::string::npos) return {};
    int depth = 0;
    for (size_t i = open; i < src.size(); ++i) {
        if (src[i] == '{') ++depth;
        else if (src[i] == '}') {
            if (--depth == 0) return src.substr(open, i - open + 1u);
        }
    }
    return {};
}

TEST(ConnectorReconnect, WiringCallsDetectedInAllLoopHooks)
{
#ifndef RTDBD_CONNECTOR_SRC
    FAIL() << "RTDBD_CONNECTOR_SRC not defined: wiring guard disabled";
#endif
    std::ifstream f(RTDBD_CONNECTOR_SRC);
    ASSERT_TRUE(f.is_open()) << RTDBD_CONNECTOR_SRC;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string src = ss.str();

    const std::string input = function_body(src, "void rtdbd_connector_input(");
    ASSERT_FALSE(input.empty());
    EXPECT_NE(input.find("rtdbd_connector_disconnect_should_rebuild"), std::string::npos);
    EXPECT_NE(input.find("mark_disconnected"), std::string::npos);

    const std::string refresh = function_body(src, "void rtdbd_connector_refresh_once(");
    ASSERT_FALSE(refresh.empty());
    EXPECT_NE(refresh.find("vsoa_client_is_connect"), std::string::npos);
    EXPECT_NE(refresh.find("mark_disconnected"), std::string::npos);

    const std::string retry = function_body(src, "void rtdbd_connector_retry_once(");
    ASSERT_FALSE(retry.empty());
    EXPECT_NE(retry.find("vsoa_client_is_connect"), std::string::npos);
    EXPECT_NE(retry.find("mark_disconnected"), std::string::npos);
}

TEST(ConnectorReconnect, ResetClearsHelloDigestAndTimestamp)
{
    uint8_t hello = 1u;
    rtdbd_peer_digest_t st{};
    st.epoch = 42u;
    st.struct_hash = 7u;
    st.value_digest = 9u;
    st.n_points = 3u;
    std::strncpy(st.node_id, "node-b", sizeof(st.node_id) - 1u);
    st.valid = true;
    uint64_t last_hello = 123456u;

    rtdbd_connector_disconnect_reset(&hello, &st, &last_hello);

    EXPECT_EQ(hello, 0u);
    EXPECT_FALSE(st.valid);
    EXPECT_EQ(st.epoch, 0u);
    EXPECT_EQ(st.struct_hash, 0u);
    EXPECT_EQ(st.value_digest, 0u);
    EXPECT_EQ(st.n_points, 0u);
    EXPECT_EQ(st.node_id[0], '\0');
    EXPECT_EQ(last_hello, 0u);
}
