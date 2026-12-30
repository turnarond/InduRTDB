find_package(GTest REQUIRED)

# 每个 test_*.cpp 一个可执行文件
file(GLOB UNIT_TEST_SOURCES "test_c_*.cpp")
foreach(src ${UNIT_TEST_SOURCES})
    get_filename_component(name ${src} NAME_WE)
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE
        GTest::gtest GTest::gtest_main indurtdb)
    target_include_directories(${name} PRIVATE
        ${PROJECT_SOURCE_DIR}/include
        ${PROJECT_SOURCE_DIR}/src)
    # v3.7 B5：v1 全局 API 已标注 deprecated，但测试**刻意保留 v1 覆盖**——
    # v1 到 v4.0 前都是受支持的公共 API，测试正是它的回归网。故关闭弃用告警，
    # 而非把约 500 处调用机械改写成 v2（零行为收益却担全量 churn 风险）。
    target_compile_definitions(${name} PRIVATE INDURTDB_NO_DEPRECATE_WARN)
    set_target_properties(${name} PROPERTIES
        CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
    add_test(NAME ${name} COMMAND ${name})
endforeach()

# v3.9 T3：策略引擎单测直接编译 rtdbd/src/policy.c（纯叶子模块，仅依赖 libc）。
# 该模块不在 indurtdb 库内，故单独挂源文件与包含目录。
if(TARGET test_c_policy)
    target_sources(test_c_policy PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/policy.c)
    target_include_directories(test_c_policy PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# v3.12.1 issue #30 缺陷3：connector 断连判定纯逻辑（OFF 构建下无 SDK 依赖，可直接链接）。
if(TARGET test_c_connector_reconnect)
    target_sources(test_c_connector_reconnect PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/vsoa/vsoa_connector.c)
    target_include_directories(test_c_connector_reconnect PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src
        ${PROJECT_SOURCE_DIR}/rtdbd/include)
    # ON 构建下也只测 OFF 可见的纯逻辑：强制撤销该宏，避免把 libvsoa 链接依赖带进单测。
    target_compile_options(test_c_connector_reconnect PRIVATE -UINDURTDB_ENABLE_VSOA)
    target_compile_definitions(test_c_connector_reconnect PRIVATE
        RTDBD_CONNECTOR_SRC="${PROJECT_SOURCE_DIR}/rtdbd/src/vsoa/vsoa_connector.c")
endif()

# 版本一致性：期望值由 CMake project(VERSION) 注入，测试端不得硬编码，
# 否则每次发布都会漂移（v3.3.0 发布时实测踩到）。
if(TARGET test_c_version)
    target_compile_definitions(test_c_version PRIVATE
        INDURTDB_EXPECT_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
        INDURTDB_EXPECT_VERSION_MINOR=${PROJECT_VERSION_MINOR}
        INDURTDB_EXPECT_VERSION_PATCH=${PROJECT_VERSION_PATCH}
        INDURTDB_EXPECT_VERSION_STRING="${PROJECT_VERSION}")
endif()

# T5 迁移工具集成测试：告知测试脚本所在目录（驱动 Python 工具）
if(TARGET test_c_migration)
    target_compile_definitions(test_c_migration PRIVATE
        INDURTDB_TOOLS_DIR="${PROJECT_SOURCE_DIR}/tools")
endif()

# T8 B1 跨语言镜像一致性：Python 布局/协议复刻 vs C 头文件。
# 需要 rtdbd/include（protocol.h）与 tools 目录（import 真实 Python 模块）。
if(TARGET test_c_mirror)
    target_include_directories(test_c_mirror PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include)
    target_compile_definitions(test_c_mirror PRIVATE
        INDURTDB_TOOLS_DIR="${PROJECT_SOURCE_DIR}/tools")
endif()

# M1.1：传输无关会话 + 延迟动作队列单测。模块源文件在 GREEN 阶段接入
# （RED 阶段故意不接，使「实现缺失」表现为链接失败）。
if(TARGET test_c_session)
    target_sources(test_c_session PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/session/rtdbd_session.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/subtab.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/stats.c)
    target_include_directories(test_c_session PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src
        ${PROJECT_SOURCE_DIR}/rtdbd/src/session)
endif()

# S1：全局 epoch + digest 纯函数单测（GLOB 已生成 target，此处接实现源文件）。
if(TARGET test_c_epoch)
    target_sources(test_c_epoch PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_epoch.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/logbuf.c)
    target_include_directories(test_c_epoch PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()
if(TARGET test_c_digest)
    target_sources(test_c_digest PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_digest.c)
    target_include_directories(test_c_digest PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# S3：逻辑选源 + 有界去重候选（纯逻辑，无 SDK）。
if(TARGET test_c_select_source)
    target_sources(test_c_select_source PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_select_source.c)
    target_include_directories(test_c_select_source PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()
if(TARGET test_c_candidate_set)
    target_sources(test_c_candidate_set PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_select_source.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_candidate_set.c)
    target_include_directories(test_c_candidate_set PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# S5e：内部快照应用 + epoch 栅门单测（GLOB 已生成 target）。
if(TARGET test_c_snapshot_apply)
    target_sources(test_c_snapshot_apply PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_snapshot_apply.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_epoch.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_digest.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_sync_logic.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/rtdbd_sink.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/logbuf.c)
    target_include_directories(test_c_snapshot_apply PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
    target_compile_definitions(test_c_snapshot_apply PRIVATE S5E_APPLY_HOOK)
endif()

# S2b：跨机 connector / bind / POD 预算单测（GLOB 已生成 target）。
if(TARGET test_c_vsoa_connector)
    target_sources(test_c_vsoa_connector PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/vsoa/vsoa_connector.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/session/rtdbd_authz.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_peer_table.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_peers_global.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/stats.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_sync_logic.c)
    target_include_directories(test_c_vsoa_connector PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# P10/P11：候选合并 + 双源反恒真 + 文件证据格式单测（GLOB 已生成 target）。
if(TARGET test_c_p10p11_sync)
    target_sources(test_c_p10p11_sync PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_select_source.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_digest.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/vsoa/vsoa_connector.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/session/rtdbd_authz.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_peer_table.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_peers_global.c)
    target_include_directories(test_c_p10p11_sync PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# S2：同步 POD（纯头）+ cluster 纯逻辑单测（GLOB 已生成 target）。
if(TARGET test_c_sync_protocol)
    target_include_directories(test_c_sync_protocol PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()
if(TARGET test_c_sync_watermark)
    target_sources(test_c_sync_watermark PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_sync_logic.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_epoch.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/logbuf.c)
    target_include_directories(test_c_sync_watermark PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# issue #42：运行日志外部 sink（实例 sink + 进程级全局 sink）。
if(TARGET test_c_logbuf)
    target_sources(test_c_logbuf PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/logbuf.c)
    target_include_directories(test_c_logbuf PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# issue #42：`sync:` YAML 段解析（rtdbd_conf 纯叶子模块）。
if(TARGET test_c_rtdbd_conf)
    target_sources(test_c_rtdbd_conf PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/rtdbd_conf.c)
    target_include_directories(test_c_rtdbd_conf PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# issue #36：全量拉取会话 epoch 钉住（纯逻辑，page 0 定值、后续页回放）。
if(TARGET test_c_sync_pull_pin)
    target_sources(test_c_sync_pull_pin PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_sync_logic.c)
    target_include_directories(test_c_sync_pull_pin PRIVATE
        ${PROJECT_SOURCE_DIR}/include ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# S4：VSOA NOTIFY 延迟旁路环（纯逻辑，无 SDK）。
if(TARGET test_c_notify_latency)
    target_sources(test_c_notify_latency PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/rtdbd_notify_latency.c)
    target_include_directories(test_c_notify_latency PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src)
endif()

# S5：取证 JSON 纯函数（host 单测与板载程序共用同一 TU）。
if(TARGET test_c_s5_capture)
    target_sources(test_c_s5_capture PRIVATE
        ${PROJECT_SOURCE_DIR}/tests/sylixos/s5_capture.c)
    target_include_directories(test_c_s5_capture PRIVATE
        ${PROJECT_SOURCE_DIR}/tests/sylixos)
endif()

# M1：双前端等价协议层单测直接编译 rtdbd/src/dispatch/rtdbd_dispatch.c
# （纯叶子模块，仅依赖 libc + protocol.h，无 transport/VSOA 耦合）。
if(TARGET test_c_dispatch)
    target_sources(test_c_dispatch PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/src/dispatch/rtdbd_dispatch.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_epoch.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/policy.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/rtdbd_conf.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/stats.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/subtab.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/rtdbd_sink.c
        ${PROJECT_SOURCE_DIR}/rtdbd/src/logbuf.c)
    target_include_directories(test_c_dispatch PRIVATE
        ${PROJECT_SOURCE_DIR}/rtdbd/include
        ${PROJECT_SOURCE_DIR}/rtdbd/src
        ${PROJECT_SOURCE_DIR}/rtdbd/src/dispatch)
endif()

# T8 诊断工具集成测试：告知工具目录、harness 路径与源码根
if(TARGET test_c_diag)
    target_compile_definitions(test_c_diag PRIVATE
        INDURTDB_TOOLS_DIR="${PROJECT_SOURCE_DIR}/tools"
        INDURTDB_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
    if(TARGET irt_diag_harness)
        target_compile_definitions(test_c_diag PRIVATE
            INDURTDB_DIAG_HARNESS="$<TARGET_FILE:irt_diag_harness>")
    endif()
endif()

# ============================================================================
# v3.9 T4：API 计数门禁（CI 首步同款检查，纳入 ctest）。
# 头文件公开 API 计数与 docs/05-SDK手册/03-C-API参考手册.md 首段及
# scripts/check_api_count.py 的 EXPECTED_* 必须一致；改 API 时三处同 commit 更新。
# 未找到 Python 解释器时不注册为失败用例（禁用而非误报红），避免无 Python 环境
# 下 ctest 整体变红。
# ============================================================================
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME Gate.ApiCountMatches
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/scripts/check_api_count.py)
else()
    add_test(NAME Gate.ApiCountMatches
             COMMAND ${CMAKE_COMMAND} -E echo "Python3 not found: Gate.ApiCountMatches skipped")
    set_tests_properties(Gate.ApiCountMatches PROPERTIES DISABLED TRUE)
endif()
