# rtdbd —— 写权威服务进程 + 可嵌入运行时（issue #42）
#
# 同一份运行时源编译为 rtdbd_embed 静态库（可被宿主进程内链接）；
# rtdbd 可执行仅保留 CLI 解析 / supervisor / 进程信号 / 退出码映射，链接该库。
# 仅顶层项目且 Linux/SylixOS 下构建；作为子项目引入时默认关闭。

cmake_minimum_required(VERSION 3.15)

set(RTDBD_EMBED_SRC
    src/rtdbd.c
    src/rtdbd_conf.c
    src/policy.c
    src/audit.c
    src/hB_audit_sid.c
    src/hB_audit_adapter.c
    src/logbuf.c
    src/subtab.c
    src/rtdbd_sink.c
    src/dispatch/rtdbd_dispatch.c
    src/cluster/rtdbd_peer_table.c
    src/cluster/rtdbd_peers_global.c
    src/cluster/rtdbd_defer_global.c
    src/cluster/rtdbd_peers_apply.c
    src/cluster/rtdbd_peers_file.c
    src/cluster/rtdbd_defer_actions.c
    src/cluster/rtdbd_sub_snapshot.c
    src/cluster/rtdbd_epoch.c
    src/cluster/rtdbd_digest.c
    src/cluster/rtdbd_sync_logic.c
    src/cluster/rtdbd_snapshot_apply.c
    src/cluster/rtdbd_select_source.c
    src/vsoa/vsoa_connector.c
    src/rtdbd_notify_latency.c
    src/session/rtdbd_session.c
    src/session/rtdbd_authz.c
    src/stats.c
)

add_library(rtdbd_embed STATIC ${RTDBD_EMBED_SRC})
add_library(InduRTDB::rtdbd_embed ALIAS rtdbd_embed)
target_include_directories(rtdbd_embed PUBLIC
    $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_include_directories(rtdbd_embed PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(rtdbd_embed PUBLIC indurtdb)
target_compile_definitions(rtdbd_embed PRIVATE
    _GNU_SOURCE
    # v3.7 B5：rtdbd 是 v1 全局 API 的消费方（整体按单例风格编写，数百处调用）。
    # v1 到 v4.0 前仍受支持且行为不变，机械改写为零行为收益却担全量 churn 风险，
    # 故标注为"刻意使用 v1"，统一迁移推迟到 v4.0 真正移除 v1 时。
    INDURTDB_NO_DEPRECATE_WARN)
set_target_properties(rtdbd_embed PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rtdbd_embed PRIVATE -Wall -Wextra -Werror)
endif()

# --- VSOA 双栈前端（v3.12 M1.3）---
# 仅在顶层显式开启且 SDK 探测通过时接入（探测在顶层 CMakeLists.txt 完成，
# 缺项/版本不符一律 FATAL_ERROR，绝不静默降级）。
if(INDURTDB_ENABLE_VSOA)
    target_sources(rtdbd_embed PRIVATE src/vsoa/vsoa_adapter.c)
    target_include_directories(rtdbd_embed PRIVATE
        ${VSOA_SDK_ROOT}/include
        ${VSOA_SDK_ROOT}/include/libvsoa)
    target_link_directories(rtdbd_embed PUBLIC ${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR})
    # 用明确文件名形式（-l:libX.so）避免 --as-needed 丢弃间接依赖库。
    target_link_libraries(rtdbd_embed PUBLIC
        "-l:libvsoa-server.so"
        "-l:libvsoa-client.so"
        "-l:libvsoa-parser.so"
        "-l:libvsoa-json.so")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # DT_RPATH（--disable-new-dtags）：libvsoa-server.so 依赖 parser/json，
        # DT_RUNPATH 不参与传递依赖查找。传播给嵌入消费者以定位 SDK 库。
        target_link_options(rtdbd_embed INTERFACE "LINKER:--disable-new-dtags")
        target_link_options(rtdbd_embed INTERFACE
            "LINKER:-rpath,${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR}")
    endif()
    target_compile_definitions(rtdbd_embed PRIVATE INDURTDB_ENABLE_VSOA=1)
endif()

# --- 独立可执行（薄 CLI 入口）---
add_executable(rtdbd src/rtdbd_main.c)
target_include_directories(rtdbd PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${PROJECT_SOURCE_DIR}/include)
target_link_libraries(rtdbd PRIVATE rtdbd_embed)
target_compile_definitions(rtdbd PRIVATE
    _GNU_SOURCE
    INDURTDB_NO_DEPRECATE_WARN)
if(INDURTDB_ENABLE_VSOA)
    target_compile_definitions(rtdbd PRIVATE INDURTDB_ENABLE_VSOA=1)
endif()
set_target_properties(rtdbd PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS ON)
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rtdbd PRIVATE -Wall -Wextra -Werror)
endif()

# 共享宿主库（产品无关，见 rtdbd/host）
add_subdirectory(host)

# v3.8 D4'：安装 rtdbd；issue #42 同时安装 rtdbd_embed 库与公共头
# （纳入 InduRTDBTargets 导出，find_package 消费方可链接 InduRTDB::rtdbd_embed）。
# v3.13：rtdbd_host 共享宿主库与 <rtdbd_host/*> 公共头纳入同一导出集
# （InduRTDB::rtdbd_host，PUBLIC 依赖 rtdbd_embed）。
if(INDURTDB_IS_TOP_LEVEL)
    include(GNUInstallDirs)
    install(TARGETS rtdbd RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(TARGETS rtdbd_embed EXPORT InduRTDBTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/rtdbd DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(TARGETS rtdbd_host EXPORT InduRTDBTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY host/include/rtdbd_host
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
endif()
