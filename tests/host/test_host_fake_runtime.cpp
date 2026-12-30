/**
 * @file test_host_fake_runtime.cpp
 * @brief FakeRuntime 契约测试：生命周期/就绪/读写/归一化/质量/变更/分页/追加。
 */
#include <gtest/gtest.h>

#include "rtdbd_host/fake_runtime.h"

#include <string>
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

struct Sink : ChangeSink {
    std::vector<ChangeEvent> events;
    void OnPointChanged(const ChangeEvent &e) override { events.push_back(e); }
};

}  // namespace

TEST(FakeRuntime, LifecycleReadinessAndDuplicatePrepare)
{
    FakeRuntime rt;
    EXPECT_FALSE(rt.IsReady());
    EXPECT_EQ(rt.Read({"p_a"}).request_code, kCodeStorageNotReady);
    EXPECT_EQ(rt.Write({{"p_a", PointValue::MakeInt32(1), 0, 0}}, 10).request_code,
              kCodeStorageNotReady);
    EXPECT_EQ(rt.WriteLocalInit({{"p_a", PointValue::MakeInt32(1), 0, 0}}).request_code,
              kCodeStorageNotReady);
    EXPECT_EQ(rt.List(ListRequest{}).request_code, kCodeStorageNotReady);

    RuntimeConfig cfg;
    cfg.max_points = 16;
    std::vector<PointDef> defs = {
        MakeDef("p_a", 0, PointType::Int32, PointAccess::ReadWrite)};
    std::string err;
    ASSERT_TRUE(rt.Prepare(cfg, defs, &err)) << err;
    EXPECT_TRUE(rt.IsPrepared());
    EXPECT_FALSE(rt.IsStarted());
    EXPECT_FALSE(rt.IsReady());
    /* prepared 未 Start：数据面整批 40901（含 WriteLocalInit） */
    EXPECT_EQ(rt.WriteLocalInit({{"p_a", PointValue::MakeInt32(1), 0, 0}}).request_code,
              kCodeStorageNotReady);
    EXPECT_EQ(rt.Read({"p_a"}).request_code, kCodeStorageNotReady);
    /* 已 Prepared 拒绝重复 Prepare（与 EmbeddedRuntime 一致） */
    EXPECT_FALSE(rt.Prepare(cfg, defs, &err));
    ASSERT_TRUE(rt.Start(&err)) << err;
    EXPECT_TRUE(rt.IsReady());
    auto li = rt.WriteLocalInit({{"p_a", PointValue::MakeInt32(2), 0, 0}});
    ASSERT_EQ(li.results.size(), 1u);
    EXPECT_TRUE(li.results[0].ok);
    ASSERT_TRUE(rt.Stop(StopMode::kPreserve, &err)) << err;
    EXPECT_EQ(rt.LastStopMode(), StopMode::kPreserve);
    EXPECT_TRUE(rt.HasStopRecord());
    auto log = rt.LifecycleLog();
    ASSERT_EQ(log.size(), 3u);
    EXPECT_EQ(log[0], "Prepare");
    EXPECT_EQ(log[1], "Start");
    EXPECT_EQ(log[2], "Stop");
    EXPECT_FALSE(rt.IsReady());
    EXPECT_EQ(rt.Read({"p_a"}).request_code, kCodeStorageNotReady);
}

TEST(FakeRuntime, WriteNormalizationQualityChangeSuppressionAndLocalInit)
{
    RuntimeConfig cfg;
    cfg.max_points = 16;
    PointDef pd = MakeDef("p_double", 0, PointType::Double, PointAccess::ReadWrite);
    pd.has_meta = true;
    pd.meta.eur_min = 0.0;
    pd.meta.eur_max = 100.0;
    pd.meta.flags = INDURTDB_META_FLAG_EUR;
    PointDef pro = MakeDef("p_ro", 1, PointType::Double, PointAccess::ReadOnly);
    PointDef ps = MakeDef("p_str", 2, PointType::String, PointAccess::ReadWrite);
    FakeRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.Prepare(cfg, {pd, pro, ps}, &err)) << err;
    ASSERT_TRUE(rt.Start(&err)) << err;
    Sink sink;
    rt.SetChangeSink(&sink);

    auto w1 = rt.Write({{"p_double", PointValue::MakeDouble(150.0), 0,
                         INDURTDB_QUALITY_BAD}}, 100);
    ASSERT_EQ(w1.results.size(), 1u);
    ASSERT_TRUE(w1.results[0].ok);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(w1.results[0].quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(INDURTDB_QUALITY_LIMIT(w1.results[0].quality), INDURTDB_LIMIT_HIGH);
    EXPECT_GT(w1.results[0].source_ts_ns, 0);
    ASSERT_EQ(sink.events.size(), 1u);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(sink.events[0].quality), INDURTDB_QUALITY_BAD);
    EXPECT_EQ(INDURTDB_QUALITY_LIMIT(sink.events[0].quality), INDURTDB_LIMIT_HIGH);

    /* 同值同质量重复写：抑制通知 */
    ASSERT_TRUE(rt.Write({{"p_double", PointValue::MakeDouble(150.0), 0,
                           INDURTDB_QUALITY_BAD}}, 100).results[0].ok);
    EXPECT_EQ(sink.events.size(), 1u);

    /* 失败写不通知 */
    EXPECT_EQ(rt.Write({{"p_ro", PointValue::MakeDouble(1.0), 0, 0}}, 100)
                  .results[0].code, kCodeBadRequest);
    EXPECT_EQ(rt.Write({{"p_str", PointValue::MakeString(std::string(32, 'a')), 0, 0}},
                       100).results[0].code, kCodeBadRequest);
    EXPECT_EQ(rt.Write({{"p_double", PointValue::MakeDouble(1.0), 0, 11}}, 100)
                  .results[0].code, kCodeBadRequest);
    EXPECT_EQ(sink.events.size(), 1u);

    /* 0 时间戳同批归一化 */
    auto w2 = rt.Write(
        {{"p_double", PointValue::MakeDouble(1.0), 0, 0},
         {"p_str", PointValue::MakeString("x"), 0, 0}},
        100);
    ASSERT_EQ(w2.results.size(), 2u);
    ASSERT_TRUE(w2.results[0].ok);
    ASSERT_TRUE(w2.results[1].ok);
    EXPECT_GT(w2.results[0].source_ts_ns, 0);
    EXPECT_EQ(w2.results[0].source_ts_ns, w2.results[1].source_ts_ns);
    EXPECT_EQ(sink.events.size(), 3u);

    /* 本地初始化写：不归一化、不通知、量程位恒 0 */
    const size_t before = sink.events.size();
    auto li = rt.WriteLocalInit({{"p_double", PointValue::MakeDouble(200.0), 0,
                                  INDURTDB_QUALITY_NOT_INITIALIZED}});
    ASSERT_EQ(li.results.size(), 1u);
    ASSERT_TRUE(li.results[0].ok);
    EXPECT_EQ(li.results[0].source_ts_ns, 0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(li.results[0].quality),
              INDURTDB_QUALITY_NOT_INITIALIZED);
    EXPECT_EQ(INDURTDB_QUALITY_LIMIT(li.results[0].quality), INDURTDB_LIMIT_NONE);
    EXPECT_EQ(sink.events.size(), before);
    auto g = rt.Read({"p_double"});
    ASSERT_EQ(g.results.size(), 1u);
    ASSERT_TRUE(g.results[0].ok);
    EXPECT_DOUBLE_EQ(g.results[0].value.f64_value, 200.0);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.results[0].quality),
              INDURTDB_QUALITY_NOT_INITIALIZED);

    /* List 分页：limit 2 + cursor 严格大于 */
    ListRequest req;
    req.prefix = "p_";
    req.limit = 2;
    req.cursor = "";
    auto lr = rt.List(req);
    ASSERT_EQ(lr.points.size(), 2u);
    EXPECT_EQ(lr.points[0].name, "p_double");
    EXPECT_EQ(lr.points[1].name, "p_ro");
    EXPECT_EQ(lr.next_cursor, "p_ro");
    req.cursor = "p_ro";
    auto lr2 = rt.List(req);
    ASSERT_EQ(lr2.points.size(), 1u);
    EXPECT_EQ(lr2.points[0].name, "p_str");
    EXPECT_TRUE(lr2.next_cursor.empty());
}

TEST(FakeRuntime, StopClearsSinkAndAppendCatalogAppliesInitial)
{
    RuntimeConfig cfg;
    cfg.max_points = 16;
    PointDef p0 = MakeDef("p0", 0, PointType::Int32, PointAccess::ReadWrite);
    Sink sink;
    FakeRuntime rt;
    std::string err;
    ASSERT_TRUE(rt.Prepare(cfg, {p0}, &err)) << err;
    ASSERT_TRUE(rt.Start(&err)) << err;
    rt.SetChangeSink(&sink);

    PointDef p1 = MakeDef("p1", 1, PointType::Int32, PointAccess::ReadWrite);
    p1.has_initial = true;
    p1.initial_value = PointValue::MakeInt32(7);
    p1.initial_quality = INDURTDB_QUALITY_NOT_INITIALIZED;
    ASSERT_TRUE(rt.AppendCatalog({p1}, &err)) << err;
    auto g = rt.Read({"p1"});
    ASSERT_EQ(g.results.size(), 1u);
    ASSERT_TRUE(g.results[0].ok);
    EXPECT_EQ(g.results[0].value.i32_value, 7);
    EXPECT_EQ(INDURTDB_QUALITY_BASE(g.results[0].quality),
              INDURTDB_QUALITY_NOT_INITIALIZED);
    EXPECT_EQ(sink.events.size(), 0u); /* 初值应用不通知 */

    /* 追加重复名 / 空洞 ID 拒收 */
    PointDef p2 = MakeDef("p2", 3, PointType::Int32, PointAccess::ReadWrite);
    EXPECT_FALSE(rt.AppendCatalog({p2}, &err));
    EXPECT_FALSE(rt.AppendCatalog({p1}, &err));

    ASSERT_TRUE(rt.Stop(StopMode::kDestroy, &err)) << err;
    /* Stop 清空 sink：同实例重启后旧 sink 不再收到通知 */
    ASSERT_TRUE(rt.Prepare(cfg, {p0}, &err)) << err;
    ASSERT_TRUE(rt.Start(&err)) << err;
    ASSERT_TRUE(rt.Write({{"p0", PointValue::MakeInt32(9), 0, 0}}, 100).results[0].ok);
    EXPECT_EQ(sink.events.size(), 0u);
}
