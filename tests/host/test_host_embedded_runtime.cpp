/**
 * @file test_host_embedded_runtime.cpp
 * @brief EmbeddedRuntime 契约测试：生命周期、读写/质量/元数据/初值、运行期追加。
 */
#include <gtest/gtest.h>

#include <indurtdb/indurtdb.h>

#include "rtdbd_host/embedded_runtime.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/mman.h>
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
