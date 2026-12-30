// issue #42：运行日志外部 sink（实例 sink + 进程级全局 sink）。
#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include "logbuf.h"
}

namespace {

struct Captured {
    uint8_t level = 0;
    std::string msg;
};

void capture_sink(void* ctx, uint8_t level, const char* msg)
{
    auto* out = static_cast<std::vector<Captured>*>(ctx);
    out->push_back(Captured{level, msg ? msg : ""});
}

void global_capture_sink(void* ctx, uint8_t level, const char* msg)
{
    capture_sink(ctx, level, msg);
}

TEST(LogbufSink, InstanceSinkReceivesFormattedEntryAndRingKeepsIt)
{
    irt_logbuf_t lb;
    irt_logbuf_init(&lb);
    std::vector<Captured> got;
    irt_logbuf_set_sink(&lb, capture_sink, &got);

    irt_logbuf_emit(&lb, RTDBD_LOG_INFO, "hello %d", 42);

    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].level, RTDBD_LOG_INFO);
    EXPECT_EQ(got[0].msg, "hello 42");

    rtdbd_log_entry_t out[1];
    ASSERT_EQ(irt_logbuf_dump(&lb, out, 1), 1u);
    EXPECT_STREQ(out[0].msg, "hello 42");
}

TEST(LogbufSink, DumpBytesAcceptsUnalignedOutput)
{
    irt_logbuf_t lb;
    irt_logbuf_init(&lb);
    irt_logbuf_emit(&lb, RTDBD_LOG_INFO, "alpha");
    irt_logbuf_emit(&lb, RTDBD_LOG_WARN, "beta");

    uint8_t raw[1 + 2 * sizeof(rtdbd_log_entry_t)];
    memset(raw, 0, sizeof(raw));
    ASSERT_EQ(irt_logbuf_dump_bytes(&lb, raw + 1, sizeof(raw) - 1, 2), 2u);
    rtdbd_log_entry_t e0, e1;
    memcpy(&e0, raw + 1, sizeof(e0));
    memcpy(&e1, raw + 1 + sizeof(e0), sizeof(e1));
    EXPECT_STREQ(e0.msg, "alpha");
    EXPECT_STREQ(e1.msg, "beta");
}

TEST(LogbufSink, GlobalSinkReceivesModuleDiagnosticsUntilCleared)
{
    std::vector<Captured> got;
    irt_logbuf_set_global_sink(global_capture_sink, &got);

    irt_logbuf_emit_global(RTDBD_LOG_ERROR, "connector %s:%u", "10.0.0.1", 2u);

    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].level, RTDBD_LOG_ERROR);
    EXPECT_EQ(got[0].msg, "connector 10.0.0.1:2");

    irt_logbuf_set_global_sink(nullptr, nullptr);
}

}  // namespace
