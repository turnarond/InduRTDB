/**
 * @file test_host_embedded_runtime.cpp
 * @brief EmbeddedRuntime 契约测试：生命周期、读写/质量/元数据/初值、运行期追加。
 */
#include <gtest/gtest.h>

#include <indurtdb/indurtdb.h>
#include <rtdbd/rtdbd_embed.h>

#include "rtdbd_host/embedded_runtime.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace rtdbd::host;

PointDef MakeDef(const std::string &name, uint32_t id, PointType type,
                 PointAccess access) {
    PointDef d;
    d.name = name;
    d.id = id;
    d.type = type;
    d.access = access;
    return d;
}

struct TempRuntimeEnv {
    std::string instance;
    std::string socket_path;
    std::string policy_path;

    explicit TempRuntimeEnv(const char *tag) {
        static std::atomic<unsigned> seq{0};
        char buf[160];
        snprintf(buf, sizeof(buf), "host_ut_%s_%d_%u", tag, static_cast<int>(getpid()),
                 ++seq);
        instance = buf;
        socket_path = "/tmp/" + instance + ".sock";
        policy_path = "/tmp/" + instance + "_policy.txt";
        FILE *f = fopen(policy_path.c_str(), "w");
        if (f) {
            fprintf(f, "%u:*:0:65535\n", static_cast<unsigned>(getuid()));
            fclose(f);
        }
        unlink(socket_path.c_str());
        shm_unlink(("/indurtdb_" + instance).c_str());
    }

    ~TempRuntimeEnv() {
        unlink(socket_path.c_str());
        unlink(policy_path.c_str());
        shm_unlink(("/indurtdb_" + instance).c_str());
    }

    RuntimeConfig config() const {
        RuntimeConfig cfg;
        cfg.instance_name = instance;
        cfg.socket_path = socket_path;
        cfg.policy_file = policy_path;
        cfg.config_file = "";
        cfg.normalize_source_ts_ns = true;
        cfg.write_uid = static_cast<uint32_t>(getuid());
        cfg.max_points = 64;
        return cfg;
    }
};

std::vector<PointDef> MakeDefaultDefs() {
    PointDef p0;
    p0.name = "p_double";
    p0.id = 0;
    p0.type = PointType::Double;
    p0.access = PointAccess::ReadWrite;
    p0.has_meta = true;
    p0.meta.eur_min = 0.0;
    p0.meta.eur_max = 100.0;
    p0.meta.flags = INDURTDB_META_FLAG_EUR;
    p0.has_initial = true;
    p0.initial_value = PointValue::MakeDouble(0.0);
    p0.initial_quality = INDURTDB_QUALITY_NOT_INITIALIZED;
    return {p0};
}

}  // namespace

TEST(HostEmbeddedRuntime, PrepareStartWriteQualityMetaInitialAndAppend)
{
    TempRuntimeEnv env("embed");
    const rtdbd::host::RuntimeConfig cfg = env.config();

    rtdbd::host::PointDef p0;
    p0.name = "p_double"; p0.id = 0;
    p0.type = rtdbd::host::PointType::Double;
    p0.access = rtdbd::host::PointAccess::ReadWrite;
    p0.has_meta = true;
    p0.meta.eur_min = 0.0; p0.meta.eur_max = 100.0;
    p0.meta.flags = INDURTDB_META_FLAG_EUR;
    p0.has_initial = true;
    p0.initial_value = rtdbd::host::PointValue::MakeDouble(0.0);
    p0.initial_quality = INDURTDB_QUALITY_NOT_INITIALIZED;
    rtdbd::host::PointDef p1 = MakeDef("p_str", 1,
        rtdbd::host::PointType::String, rtdbd::host::PointAccess::ReadWrite);

    rtdbd::host::EmbeddedRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.Prepare(cfg, {p0, p1}, &err)) << err;
    ASSERT_TRUE(rt.Start(&err)) << err;

    auto g0 = rt.Read({"p_double"});
    ASSERT_EQ(g0.results.size(), 1u);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g0.results[0].quality),
              INDURTDB_QUALITY_NOT_INITIALIZED);
    EXPECT_DOUBLE_EQ(g0.results[0].value.f64_value, 0.0);

    rtdbd::host::WriteItem w{"p_double",
        rtdbd::host::PointValue::MakeDouble(150.0), 0, INDURTDB_QUALITY_BAD};
    auto wr = rt.Write({w}, 1000);
    ASSERT_EQ(wr.results.size(), 1u);
    ASSERT_TRUE(wr.results[0].ok);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(wr.results[0].quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(INDURTDB_QUALITY_LIMIT(wr.results[0].quality), INDURTDB_LIMIT_HIGH);

    /* 运行期追加 p_extra 并 list 可见 */
    rtdbd::host::PointDef p2 = MakeDef("p_extra", 2,
        rtdbd::host::PointType::Int32, rtdbd::host::PointAccess::ReadWrite);
    ASSERT_TRUE(rt.AppendCatalog({p2}, &err)) << err;
    rtdbd::host::ListRequest req;
    req.prefix = "p_"; req.limit = 10; req.cursor = "";
    auto lr = rt.List(req);
    ASSERT_EQ(lr.points.size(), 3u);
    ASSERT_TRUE(rt.Stop(rtdbd::host::StopMode::kPreserve, &err)) << err;
}

struct CaptureSink : rtdbd::host::ChangeSink {
    std::vector<rtdbd::host::ChangeEvent> events;
    void OnPointChanged(const rtdbd::host::ChangeEvent& e) override {
        events.push_back(e);
    }
};

TEST(HostEmbeddedRuntime, ChangeSinkSuppressAndPreserveRestartKeepsValues)
{
    TempRuntimeEnv env("host_ut_chg");
    auto defs = MakeDefaultDefs();
    rtdbd::host::EmbeddedRuntime rt;
    std::string err;
    CaptureSink sink;
    ASSERT_TRUE(rt.Prepare(env.config(), defs, &err)) << err;
    rt.SetChangeSink(&sink);
    ASSERT_TRUE(rt.Start(&err)) << err;
    EXPECT_EQ(sink.events.size(), 0u); /* 本地初始化初值不发变更通知 */

    rtdbd::host::WriteItem w{"p_double",
        rtdbd::host::PointValue::MakeDouble(150.0), 0, INDURTDB_QUALITY_BAD};
    ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
    ASSERT_EQ(sink.events.size(), 1u);
    EXPECT_EQ(sink.events[0].origin, rtdbd::host::ChangeOrigin::kDispatch);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(sink.events[0].quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(INDURTDB_QUALITY_LIMIT(sink.events[0].quality), INDURTDB_LIMIT_HIGH);

    /* 同值同质量重复写：抑制通知 */
    ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
    EXPECT_EQ(sink.events.size(), 1u);

    /* 质量变化：触发通知 */
    w.base_quality = INDURTDB_QUALITY_GOOD;
    ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
    ASSERT_EQ(sink.events.size(), 2u);

    /* SetChangeSink(nullptr) 后不再通知 */
    rt.SetChangeSink(nullptr);
    w.base_quality = INDURTDB_QUALITY_BAD;
    ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
    EXPECT_EQ(sink.events.size(), 2u);

    ASSERT_TRUE(rt.Stop(rtdbd::host::StopMode::kPreserve, &err)) << err;

    /* 同 catalog 保段重启：值保留 150.0/BAD，不被 initial(0/NotInitialized) 覆盖 */
    rtdbd::host::EmbeddedRuntime rt2;
    ASSERT_TRUE(rt2.Prepare(env.config(), defs, &err)) << err;
    ASSERT_TRUE(rt2.Start(&err)) << err;
    auto g = rt2.Read({"p_double"});
    ASSERT_EQ(g.results.size(), 1u);
    ASSERT_TRUE(g.results[0].ok);
    EXPECT_DOUBLE_EQ(g.results[0].value.f64_value, 150.0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.results[0].quality), INDURTDB_QUALITY_BAD);
    ASSERT_TRUE(rt2.Stop(rtdbd::host::StopMode::kDestroy, &err)) << err;
}

struct ReentrantSink : rtdbd::host::ChangeSink {
    rtdbd::host::Runtime* runtime = nullptr;
    std::atomic<bool> done{false};
    int read_code = 0;
    void OnPointChanged(const rtdbd::host::ChangeEvent&) override {
        auto r = runtime->Read({"p_double"});
        read_code = r.request_code;
        done.store(true);
    }
};

TEST(HostEmbeddedRuntime, CallbackReentrancyIsRejectedWithoutDeadlock)
{
    TempRuntimeEnv env("host_ut_re");
    auto defs = MakeDefaultDefs();
    rtdbd::host::EmbeddedRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.Prepare(env.config(), defs, &err)) << err;
    ReentrantSink sink;
    sink.runtime = &rt;
    rt.SetChangeSink(&sink);
    ASSERT_TRUE(rt.Start(&err)) << err;
    rtdbd::host::WriteItem w{"p_double",
        rtdbd::host::PointValue::MakeDouble(1.0), 0, INDURTDB_QUALITY_GOOD};
    ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!sink.done.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(sink.done.load());
    EXPECT_NE(sink.read_code, 0); /* 回调内重入被拒绝（对应 datahub 50001 语义） */
    ASSERT_TRUE(rt.Stop(rtdbd::host::StopMode::kDestroy, &err)) << err;
}

TEST(HostEmbeddedRuntime, PrepareRejectsInvalidMetaWithoutTouchingSegment)
{
    TempRuntimeEnv env("meta_bad");
    const RuntimeConfig cfg = env.config();
    auto defs = MakeDefaultDefs();
    {
        EmbeddedRuntime rt;
        std::string err;
        ASSERT_TRUE(rt.Prepare(cfg, defs, &err)) << err;
        ASSERT_TRUE(rt.Start(&err)) << err;
        WriteItem w{"p_double", PointValue::MakeDouble(150.0), 0,
                    INDURTDB_QUALITY_BAD};
        ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
        ASSERT_TRUE(rt.Stop(StopMode::kPreserve, &err)) << err;
    }
    /* 非法元数据（EUR min>=max）必须在注册前拒绝，不得污染旧段 */
    auto bad = defs;
    PointDef pbad = MakeDef("p_bad", 1, PointType::Double, PointAccess::ReadWrite);
    pbad.has_meta = true;
    pbad.meta.flags = INDURTDB_META_FLAG_EUR;
    pbad.meta.eur_min = 10.0;
    pbad.meta.eur_max = 10.0;
    bad.push_back(pbad);
    {
        EmbeddedRuntime rt;
        std::string err;
        EXPECT_FALSE(rt.Prepare(cfg, bad, &err));
        EXPECT_NE(err.find("p_bad"), std::string::npos);
    }
    /* 旧段未变：原目录仍可 Prepare，旧值保留 */
    {
        EmbeddedRuntime rt;
        std::string err;
        ASSERT_TRUE(rt.Prepare(cfg, defs, &err)) << err;
        ASSERT_TRUE(rt.Start(&err)) << err;
        auto g = rt.Read({"p_double"});
        ASSERT_EQ(g.results.size(), 1u);
        ASSERT_TRUE(g.results[0].ok);
        EXPECT_DOUBLE_EQ(g.results[0].value.f64_value, 150.0);
        EXPECT_EQ(INDURTDB_QUALITY_BASE(g.results[0].quality),
                  INDURTDB_QUALITY_BAD);
        ASSERT_TRUE(rt.Stop(StopMode::kDestroy, &err)) << err;
    }
}

TEST(HostEmbeddedRuntime, MetaTimeoutRoundTripAndValidation)
{
    TempRuntimeEnv env("meta_to");
    auto defs = MakeDefaultDefs();
    defs[0].meta.flags = INDURTDB_META_FLAG_EUR | INDURTDB_META_FLAG_TIMEOUT;
    defs[0].meta.timeout_ms = 5000;
    {
        EmbeddedRuntime rt;
        std::string err;
        ASSERT_TRUE(rt.Prepare(env.config(), defs, &err)) << err;
        ASSERT_TRUE(rt.Start(&err)) << err;
        WriteItem w{"p_double", PointValue::MakeDouble(150.0), 0,
                    INDURTDB_QUALITY_BAD};
        auto wr = rt.Write({w}, 1000);
        ASSERT_EQ(wr.results.size(), 1u);
        ASSERT_TRUE(wr.results[0].ok);
        EXPECT_EQ(INDURTDB_QUALITY_BASE(wr.results[0].quality),
                  INDURTDB_QUALITY_BAD);
        EXPECT_EQ(INDURTDB_QUALITY_LIMIT(wr.results[0].quality),
                  INDURTDB_LIMIT_HIGH);
        ASSERT_TRUE(rt.Stop(StopMode::kDestroy, &err)) << err;
    }
    /* TIMEOUT 置位但 timeout_ms==0 → 预检拒绝 */
    defs[0].meta.timeout_ms = 0;
    {
        EmbeddedRuntime rt;
        std::string err;
        EXPECT_FALSE(rt.Prepare(env.config(), defs, &err));
        EXPECT_NE(err.find("timeout"), std::string::npos);
    }
}

TEST(HostEmbeddedRuntime, ReadOnlyPointWithInitialIsRejectedBeforeMutation)
{
    TempRuntimeEnv env("ro_init");
    const RuntimeConfig cfg = env.config();
    PointDef ro = MakeDef("p_ro", 0, PointType::Int32, PointAccess::ReadOnly);
    ro.has_initial = true;
    ro.initial_value = PointValue::MakeInt32(0);
    {
        EmbeddedRuntime rt;
        std::string err;
        EXPECT_FALSE(rt.Prepare(cfg, {ro}, &err));
        EXPECT_NE(err.find("p_ro"), std::string::npos);
    }
    auto defs = MakeDefaultDefs();
    EmbeddedRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.Prepare(cfg, defs, &err)) << err;
    ASSERT_TRUE(rt.Start(&err)) << err;
    PointDef ro2 = MakeDef("p_ro2", 1, PointType::Int32, PointAccess::ReadOnly);
    ro2.has_initial = true;
    ro2.initial_value = PointValue::MakeInt32(0);
    EXPECT_FALSE(rt.AppendCatalog({ro2}, &err));
    EXPECT_NE(err.find("p_ro2"), std::string::npos);
    /* 运行期追加非法元数据同样在追加前拒绝（目录不变） */
    PointDef bad_meta =
        MakeDef("p_bad_meta", 1, PointType::Double, PointAccess::ReadWrite);
    bad_meta.has_meta = true;
    bad_meta.meta.flags = INDURTDB_META_FLAG_EUR;
    bad_meta.meta.eur_min = 5.0;
    bad_meta.meta.eur_max = 1.0;
    EXPECT_FALSE(rt.AppendCatalog({bad_meta}, &err));
    EXPECT_NE(err.find("p_bad_meta"), std::string::npos);
    ListRequest req;
    req.prefix = "p_";
    req.limit = 10;
    req.cursor = "";
    auto lr = rt.List(req);
    ASSERT_EQ(lr.points.size(), 1u);
    ASSERT_TRUE(rt.Stop(StopMode::kDestroy, &err)) << err;
}

TEST(HostEmbeddedRuntime, PrepareAllowsLargePureAdditionBeyond4096)
{
    TempRuntimeEnv env("big_add");
    RuntimeConfig cfg = env.config();
    cfg.max_points = 5000;
    auto base = MakeDefaultDefs();
    {
        EmbeddedRuntime rt;
        std::string err;
        ASSERT_TRUE(rt.Prepare(cfg, base, &err)) << err;
        ASSERT_TRUE(rt.Start(&err)) << err;
        WriteItem w{"p_double", PointValue::MakeDouble(42.0), 0,
                    INDURTDB_QUALITY_GOOD};
        ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
        ASSERT_TRUE(rt.Stop(StopMode::kPreserve, &err)) << err;
    }
    auto many = base;
    for (uint32_t i = 1; i <= 4100; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "p_many_%u", i);
        many.push_back(MakeDef(name, i, PointType::Int32, PointAccess::ReadWrite));
    }
    EmbeddedRuntime rt2;
    std::string err;
    ASSERT_TRUE(rt2.Prepare(cfg, many, &err)) << err;
    ASSERT_TRUE(rt2.Start(&err)) << err;
    auto g = rt2.Read({"p_double", "p_many_4100"});
    ASSERT_EQ(g.results.size(), 2u);
    ASSERT_TRUE(g.results[0].ok);
    EXPECT_DOUBLE_EQ(g.results[0].value.f64_value, 42.0);
    ASSERT_TRUE(g.results[1].ok);
    ASSERT_TRUE(rt2.Stop(StopMode::kDestroy, &err)) << err;
}

TEST(HostEmbeddedRuntime, PrepareMismatchFailsClosedAndMissingAppliesInitialOnlyToNewPoints)
{
    TempRuntimeEnv env("reconcile");
    auto base = MakeDefaultDefs();
    const RuntimeConfig cfg = env.config();
    {
        EmbeddedRuntime rt;
        std::string err;
        ASSERT_TRUE(rt.Prepare(cfg, base, &err)) << err;
        ASSERT_TRUE(rt.Start(&err)) << err;
        WriteItem w{"p_double", PointValue::MakeDouble(12.5), 0,
                    INDURTDB_QUALITY_GOOD};
        ASSERT_TRUE(rt.Write({w}, 1000).results[0].ok);
        ASSERT_TRUE(rt.Stop(StopMode::kPreserve, &err)) << err;
    }
    /* EXTRA：期望目录缺 p_double → fail-closed */
    {
        EmbeddedRuntime rt;
        std::string err;
        EXPECT_FALSE(rt.Prepare(cfg, {}, &err));
    }
    /* MISMATCH：同 ID 改类型 → fail-closed */
    {
        PointDef changed = base[0];
        changed.type = PointType::Int32;
        changed.initial_value = PointValue::MakeInt32(0);
        EmbeddedRuntime rt;
        std::string err;
        EXPECT_FALSE(rt.Prepare(cfg, {changed}, &err));
    }
    /* MISSING 增量补注册：旧点 p_double 保旧值；新点 p_new 应用初值 */
    auto next = base;
    PointDef pnew = MakeDef("p_new", 1, PointType::Int32, PointAccess::ReadWrite);
    pnew.has_initial = true;
    pnew.initial_value = PointValue::MakeInt32(77);
    pnew.initial_quality = INDURTDB_QUALITY_NOT_INITIALIZED;
    next.push_back(pnew);
    {
        EmbeddedRuntime rt;
        std::string err;
        ASSERT_TRUE(rt.Prepare(cfg, next, &err)) << err;
        ASSERT_TRUE(rt.Start(&err)) << err;
        auto g = rt.Read({"p_double", "p_new"});
        ASSERT_EQ(g.results.size(), 2u);
        ASSERT_TRUE(g.results[0].ok);
        EXPECT_DOUBLE_EQ(g.results[0].value.f64_value, 12.5);
        ASSERT_TRUE(g.results[1].ok);
        EXPECT_EQ(g.results[1].value.i32_value, 77);
        EXPECT_EQ(INDURTDB_QUALITY_BASE(g.results[1].quality),
                  INDURTDB_QUALITY_NOT_INITIALIZED);
        ASSERT_TRUE(rt.Stop(StopMode::kDestroy, &err)) << err;
    }
}

TEST(HostEmbeddedRuntime, ReadinessCursorLocalInitAndCapabilities)
{
    TempRuntimeEnv env("contract");
    std::vector<PointDef> defs = {
        MakeDef("p_a", 0, PointType::Int32, PointAccess::ReadWrite),
        MakeDef("p_b", 1, PointType::Int32, PointAccess::ReadWrite),
        MakeDef("p_c", 2, PointType::Int32, PointAccess::ReadWrite),
    };
    EmbeddedRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.Prepare(env.config(), defs, &err)) << err;
    EXPECT_FALSE(rt.IsReady());
    auto r0 = rt.Read({"p_a"});
    EXPECT_EQ(r0.request_code, kCodeStorageNotReady);
    EXPECT_TRUE(r0.results.empty());
    auto w0 = rt.Write({WriteItem{"p_a", PointValue::MakeInt32(1), 0, 0}}, 100);
    EXPECT_EQ(w0.request_code, kCodeStorageNotReady);
    EXPECT_TRUE(w0.results.empty());
    auto l0 = rt.WriteLocalInit({WriteItem{"p_a", PointValue::MakeInt32(1), 0, 0}});
    EXPECT_EQ(l0.request_code, kCodeStorageNotReady);
    auto list0 = rt.List(ListRequest{});
    EXPECT_EQ(list0.request_code, kCodeStorageNotReady);

    const uint64_t bits = rtdbd_embed_capabilities(nullptr);
    const RuntimeCapabilities caps = rt.Capabilities();
    EXPECT_TRUE(caps.embed_api);
    EXPECT_TRUE(caps.lifecycle_api);
    EXPECT_TRUE(caps.no_process_signals);
    EXPECT_EQ(caps.uds_v3, (bits & RTDBD_EMBED_CAP_UDS) != 0u);
    EXPECT_EQ(caps.admin_vsoa_18999, (bits & RTDBD_EMBED_CAP_VSOA_ADMIN) != 0u);
    EXPECT_EQ(caps.sync_peer_18998, (bits & RTDBD_EMBED_CAP_VSOA_PEER) != 0u);
    EXPECT_EQ(caps.dispatch_authority,
              (bits & RTDBD_EMBED_CAP_DISPATCH_WRITE) != 0u);
    EXPECT_EQ(caps.entry_zero_normalize,
              (bits & RTDBD_EMBED_CAP_NORMALIZE_TS) != 0u);
    EXPECT_EQ(caps.change_sink, (bits & RTDBD_EMBED_CAP_CHANGE_SOURCE) != 0u);
    EXPECT_TRUE(caps.owner_preserve_protocol);

    ASSERT_TRUE(rt.Start(&err)) << err;
    CaptureSink sink;
    rt.SetChangeSink(&sink);
    ListRequest req;
    req.prefix = "p_";
    req.limit = 2;
    req.cursor = "";
    auto lr = rt.List(req);
    ASSERT_EQ(lr.points.size(), 2u);
    EXPECT_EQ(lr.points[0].name, "p_a");
    EXPECT_EQ(lr.points[1].name, "p_b");
    EXPECT_EQ(lr.next_cursor, "p_b");
    req.cursor = "p_b";
    auto lr2 = rt.List(req);
    ASSERT_EQ(lr2.points.size(), 1u);
    EXPECT_EQ(lr2.points[0].name, "p_c");
    EXPECT_TRUE(lr2.next_cursor.empty());

    /* 本地初始化写：不归一化 0 时间戳、不触发变更通知 */
    auto li = rt.WriteLocalInit(
        {WriteItem{"p_a", PointValue::MakeInt32(5), 0, INDURTDB_QUALITY_NOT_INITIALIZED}});
    ASSERT_EQ(li.results.size(), 1u);
    ASSERT_TRUE(li.results[0].ok);
    EXPECT_EQ(li.results[0].source_ts_ns, 0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(li.results[0].quality),
              INDURTDB_QUALITY_NOT_INITIALIZED);
    EXPECT_EQ(sink.events.size(), 0u);
    auto ga = rt.Read({"p_a"});
    ASSERT_TRUE(ga.results[0].ok);
    EXPECT_EQ(ga.results[0].value.i32_value, 5);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(ga.results[0].quality),
              INDURTDB_QUALITY_NOT_INITIALIZED);

    /* dispatch 写：同批 0 时间戳共享归一化 */
    auto wr = rt.Write(
        {WriteItem{"p_b", PointValue::MakeInt32(1), 0, INDURTDB_QUALITY_GOOD},
         WriteItem{"p_c", PointValue::MakeInt32(2), 0, INDURTDB_QUALITY_GOOD}},
        1000);
    ASSERT_EQ(wr.results.size(), 2u);
    ASSERT_TRUE(wr.results[0].ok);
    ASSERT_TRUE(wr.results[1].ok);
    EXPECT_GT(wr.results[0].source_ts_ns, 0);
    EXPECT_EQ(wr.results[0].source_ts_ns, wr.results[1].source_ts_ns);
    EXPECT_EQ(sink.events.size(), 2u);

    /* 运行期追加带初值：运行中立即应用初值，且重复追加被拒 */
    PointDef pd = MakeDef("p_d", 3, PointType::Int32, PointAccess::ReadWrite);
    pd.has_initial = true;
    pd.initial_value = PointValue::MakeInt32(9);
    ASSERT_TRUE(rt.AppendCatalog({pd}, &err)) << err;
    auto gd = rt.Read({"p_d"});
    ASSERT_EQ(gd.results.size(), 1u);
    ASSERT_TRUE(gd.results[0].ok);
    EXPECT_EQ(gd.results[0].value.i32_value, 9);
    EXPECT_FALSE(rt.AppendCatalog({pd}, &err));
    ASSERT_TRUE(rt.Stop(StopMode::kDestroy, &err)) << err;
}
