/**
 * @file test_host_consumer_link.cpp
 * @brief 消费者链接检查：仅包含 <rtdbd_host/embedded_runtime.h> 并构造/析构
 *        rtdbd::host::EmbeddedRuntime，链接 InduRTDB::rtdbd_host。
 */
#include <rtdbd_host/embedded_runtime.h>

int main() {
    rtdbd::host::EmbeddedRuntime rt;
    return rt.IsReady() ? 1 : 0;
}
