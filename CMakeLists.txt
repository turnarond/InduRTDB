# InduRTDB - Industrial Real-Time Database (pure C core)
cmake_minimum_required(VERSION 3.15)
project(InduRTDB VERSION 3.12.1 LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)              # gnu11

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type (Debug/Release)" FORCE)
endif()

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wall -Wextra -Werror")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -ffunction-sections -fdata-sections")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -D_GNU_SOURCE -DINDURTDB_OS_LINUX")
    set(IRT_OSAL_SRC src/osal/posix/irt_osal_posix.c)
elseif(CMAKE_SYSTEM_NAME STREQUAL "SylixOS")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -DINDURTDB_OS_SYLIXOS")
    set(IRT_OSAL_SRC src/osal/sylixos/irt_osal_sylixos.c)
else()
    message(FATAL_ERROR "Unsupported platform: ${CMAKE_SYSTEM_NAME}")
endif()

set(IRT_CORE_SRC
    src/core/irt_shm.c
    src/core/irt_point_manager.c
    src/core/irt_semantics.c
    src/core/irt_subscription.c
    src/core/irt_config.c
    src/core/irt_index.c
    src/core/irt_delta.c
    src/api/indurtdb.c
    ${IRT_OSAL_SRC}
)

# --- 顶层检测 (子项目隔离) ---
if(CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
    set(INDURTDB_IS_TOP_LEVEL TRUE)
else()
    set(INDURTDB_IS_TOP_LEVEL FALSE)
endif()
if(INDURTDB_IS_TOP_LEVEL)
    set(_indurtdb_default ON)
else()
    set(_indurtdb_default OFF)
endif()
option(INDURTDB_BUILD_TESTS    "Build InduRTDB tests"    ${_indurtdb_default})
option(INDURTDB_BUILD_EXAMPLES "Build InduRTDB examples" ${_indurtdb_default})

# --- 覆盖率插桩（T8） ---
# 开启后库以 --coverage 构建，配合 `coverage` 目标生成报告（需 gcovr/lcov）。
option(INDURTDB_ENABLE_COVERAGE "Build with --coverage instrumentation" OFF)
if(INDURTDB_ENABLE_COVERAGE)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} --coverage -O0 -g")
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} --coverage")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} --coverage")
endif()

# --- VSOA 双栈前端（v3.12 M1.3，doc 13 §95「VSOA 接入形态 = ③ 双栈过渡」）---
# 默认 OFF：干净树无需外部 SDK 即可构建（§95 硬要求）。
# 开启时必须给出 VSOA_SDK_ROOT（libvsoa 树根），并在配置期做**硬探测**：
# 头/库缺失或版本不符一律 FATAL_ERROR，绝不静默降级为「以为接了 VSOA 实际没接」。
option(INDURTDB_ENABLE_VSOA "Build rtdbd with VSOA dual-stack frontend" OFF)
# h-C 设备侧代理（新组件）：需 VSOA ON；Linux 默认 ON 供 e2e，SylixOS 显式 ON。
option(INDURTDB_BUILD_AGENT "Build rtdbd-device-agent (h-C device-side proxy)" ${INDURTDB_ENABLE_VSOA})
set(VSOA_SDK_ROOT "" CACHE PATH "libvsoa SDK root (contains include/libvsoa and lib/<os>/<arch>)")
# v3.12 G2：平台化默认库子目录（Linux 零回归；SylixOS 默认 aarch64 交叉库）
if(CMAKE_SYSTEM_NAME STREQUAL "SylixOS")
    set(_vsoa_default_subdir "lib/sylixos/aarch64")
else()
    set(_vsoa_default_subdir "lib/linux/x86_64")
endif()
set(VSOA_LIB_SUBDIR "${_vsoa_default_subdir}" CACHE STRING "VSOA library subdir under VSOA_SDK_ROOT")
if(INDURTDB_ENABLE_VSOA AND (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "SylixOS"))
    if(NOT VSOA_SDK_ROOT)
        message(FATAL_ERROR
            "INDURTDB_ENABLE_VSOA=ON 需要 -DVSOA_SDK_ROOT=<libvsoa 树根>；"
            "干净树默认构建请保持 INDURTDB_ENABLE_VSOA=OFF（doc 13 §95）。")
    endif()
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        # 透传平台库子目录；SylixOS 追加符号级探测 + 交叉 nm（从 CMAKE_NM 派生，不硬编码）
        set(_vsoa_probe_args --root ${VSOA_SDK_ROOT} --lib-subdir ${VSOA_LIB_SUBDIR} --json)
        if(CMAKE_SYSTEM_NAME STREQUAL "SylixOS")
            if(NOT CMAKE_NM)
                message(FATAL_ERROR "SylixOS VSOA 符号探测需要 CMAKE_NM（交叉工具链 nm）。")
            endif()
            list(APPEND _vsoa_probe_args --check-symbols --nm ${CMAKE_NM})
        endif()
        execute_process(
            COMMAND ${Python3_EXECUTABLE}
                    ${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_vsoa_sdk.py ${_vsoa_probe_args}
            OUTPUT_VARIABLE _vsoa_probe
            ERROR_VARIABLE _vsoa_probe_err
            RESULT_VARIABLE _vsoa_probe_rc
            OUTPUT_STRIP_TRAILING_WHITESPACE)
        if(NOT _vsoa_probe_rc EQUAL 0)
            message(FATAL_ERROR
                "VSOA SDK 探测失败（不得静默降级）：\n${_vsoa_probe}\n${_vsoa_probe_err}")
        endif()
        message(STATUS "VSOA SDK 探测通过：${VSOA_SDK_ROOT} (${VSOA_LIB_SUBDIR})")
    else()
        message(FATAL_ERROR
            "INDURTDB_ENABLE_VSOA=ON 需要 Python3 解释器运行 scripts/check_vsoa_sdk.py 硬探测。")
    endif()
endif()

include(GNUInstallDirs)

add_library(indurtdb STATIC ${IRT_CORE_SRC})
add_library(InduRTDB::indurtdb ALIAS indurtdb)
target_include_directories(indurtdb PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(indurtdb PUBLIC rt pthread)
endif()

# --- rtdbd 写权威服务进程（v3.3 读写分离） ---
# Linux 默认构建；SylixOS 须显式 -DINDURTDB_BUILD_RTDBD=ON（G2，q-B UDS 写裁撤分支）；
# 作为子项目引入时默认关闭，不污染消费方构建。
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "SylixOS")
    if(INDURTDB_IS_TOP_LEVEL AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(_rtdbd_default ON)
    else()
        set(_rtdbd_default OFF)
    endif()
    option(INDURTDB_BUILD_RTDBD "Build rtdbd write-authority daemon" ${_rtdbd_default})
    if(INDURTDB_BUILD_RTDBD)
        add_subdirectory(rtdbd)
    endif()
endif()

# --- indurtdb-client（rtdbd 的 RPC 客户端，含本地写队列） ---
# 同样仅 Linux；作为子项目引入时默认关闭。
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(INDURTDB_IS_TOP_LEVEL)
        set(_client_default ON)
    else()
        set(_client_default OFF)
    endif()
    option(INDURTDB_BUILD_CLIENT "Build indurtdb-client (RPC client with write queue)" ${_client_default})
    if(INDURTDB_BUILD_CLIENT)
        add_subdirectory(client)
    endif()
endif()

# --- 诊断工具 C harness（T8：供 irt-diag 的 smoke/leak 驱动） ---
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(INDURTDB_IS_TOP_LEVEL)
        set(_diag_default ON)
    else()
        set(_diag_default OFF)
    endif()
    option(INDURTDB_BUILD_DIAG "Build irt_diag harness (diagnostics tooling)" ${_diag_default})
    if(INDURTDB_BUILD_DIAG)
        add_subdirectory(tools/irt_diag)
    endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if(INDURTDB_BUILD_TESTS)
        enable_testing()
        add_subdirectory(tests)
    endif()
    if(INDURTDB_BUILD_EXAMPLES)
        add_subdirectory(examples)
    endif()
endif()

# --- SylixOS 单台功能测试 harness（仅顶层 + SylixOS，非 ctest 交付） ---
# G0/G1: sylixos_smoke（核心库）；G2: sylixos_vsoa_e2e（VSOA 写入+定向 NOTIFY）。
if(CMAKE_SYSTEM_NAME STREQUAL "SylixOS" AND INDURTDB_IS_TOP_LEVEL)
    add_executable(sylixos_smoke tests/sylixos/sylixos_smoke.c)
    target_link_libraries(sylixos_smoke PRIVATE indurtdb)
    # 现场长稳：SylixOS 无 fork，使用单进程多线程 soak。
    add_executable(sylixos_soak tests/sylixos/sylixos_soak.c)
    target_link_libraries(sylixos_soak PRIVATE indurtdb)
endif()
# G2 VSOA e2e harness：仅 VSOA ON 构建，链 VSOA client API（e2e client 端）
if(CMAKE_SYSTEM_NAME STREQUAL "SylixOS" AND INDURTDB_IS_TOP_LEVEL AND INDURTDB_ENABLE_VSOA)
    add_executable(sylixos_vsoa_e2e tests/sylixos/sylixos_vsoa_e2e.c)
    target_include_directories(sylixos_vsoa_e2e PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/include
        ${VSOA_SDK_ROOT}/include ${VSOA_SDK_ROOT}/include/libvsoa)
    target_link_directories(sylixos_vsoa_e2e PRIVATE ${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR})
    target_link_libraries(sylixos_vsoa_e2e PRIVATE indurtdb
        "-l:libvsoa-client.so" "-l:libvsoa-server.so"
        "-l:libvsoa-parser.so" "-l:libvsoa-json.so")
    # S5：现场取证程序（双角色 client，复用 s5_capture 纯函数 TU）。
    add_executable(s5_forensics tests/sylixos/s5_forensics.c tests/sylixos/s5_capture.c
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/src/cluster/rtdbd_digest.c)
    target_include_directories(s5_forensics PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/include
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/src
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/sylixos
        ${VSOA_SDK_ROOT}/include ${VSOA_SDK_ROOT}/include/libvsoa)
    target_link_directories(s5_forensics PRIVATE ${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR})
    target_link_libraries(s5_forensics PRIVATE indurtdb
        "-l:libvsoa-client.so" "-l:libvsoa-server.so"
        "-l:libvsoa-parser.so" "-l:libvsoa-json.so")
    # P6/P9：UDS CAPS + SNAPSHOT_DONE 现场触发 probe（纯 rtdbd 协议，不依赖 VSOA）。
    add_executable(s5_uds_probe tests/sylixos/s5_uds_probe.c)
    target_include_directories(s5_uds_probe PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/include)
    target_link_libraries(s5_uds_probe PRIVATE indurtdb)
endif()

# --- h-C 设备侧代理（新组件，Linux + SylixOS 双构建，需 VSOA ON）---
if(INDURTDB_BUILD_AGENT AND INDURTDB_ENABLE_VSOA AND INDURTDB_IS_TOP_LEVEL)
    add_executable(rtdbd-device-agent
        rtdbd/src/agent/rtdbd_agent_main.c
        rtdbd/src/agent/rtdbd_device_agent.c
        rtdbd/src/agent/rtdbd_agent_rbe.c
        rtdbd/src/dispatch/rtdbd_dispatch.c
        rtdbd/src/policy.c
        rtdbd/src/rtdbd_conf.c
        rtdbd/src/stats.c
        rtdbd/src/subtab.c
        rtdbd/src/logbuf.c
        rtdbd/src/cluster/rtdbd_epoch.c
        rtdbd/src/rtdbd_sink.c
)
    target_include_directories(rtdbd-device-agent PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/include
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/src
        ${VSOA_SDK_ROOT}/include ${VSOA_SDK_ROOT}/include/libvsoa)
    target_link_directories(rtdbd-device-agent PRIVATE ${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR})
    target_link_libraries(rtdbd-device-agent PRIVATE indurtdb
        "-l:libvsoa-client.so" "-l:libvsoa-server.so"
        "-l:libvsoa-parser.so" "-l:libvsoa-json.so")
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "SylixOS")
        target_link_options(rtdbd-device-agent PRIVATE "LINKER:--disable-new-dtags")
        set_target_properties(rtdbd-device-agent PROPERTIES
            BUILD_RPATH "${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR}")
    endif()
endif()

# --- PC 侧多 PLC 状态探针（VSOA 客户端，连接 rtdbd-device-agent）---
if(INDURTDB_ENABLE_VSOA AND INDURTDB_IS_TOP_LEVEL)
    add_executable(rtdb_fleet_probe tools/rtdb-monitor/fleet_probe.c)
    target_include_directories(rtdb_fleet_probe PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/include
        ${CMAKE_CURRENT_SOURCE_DIR}/rtdbd/src
        ${VSOA_SDK_ROOT}/include ${VSOA_SDK_ROOT}/include/libvsoa)
    target_link_directories(rtdb_fleet_probe PRIVATE ${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR})
    target_link_libraries(rtdb_fleet_probe PRIVATE
        "-l:libvsoa-client.so" "-l:libvsoa-parser.so" "-l:libvsoa-json.so")
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "SylixOS")
        target_link_options(rtdb_fleet_probe PRIVATE "LINKER:--disable-new-dtags")
        set_target_properties(rtdb_fleet_probe PROPERTIES
            BUILD_RPATH "${VSOA_SDK_ROOT}/${VSOA_LIB_SUBDIR}")
    endif()
endif()

# --- 覆盖率目标（T8）：仅当开启插桩且构建测试时可用 ---
if(INDURTDB_ENABLE_COVERAGE AND INDURTDB_BUILD_TESTS)
    find_program(GCOVR gcovr)
    add_custom_target(coverage
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Run tests under coverage instrumentation")
    if(GCOVR)
        add_custom_command(TARGET coverage POST_BUILD
            COMMAND ${GCOVR} -r ${CMAKE_SOURCE_DIR} -s
                    --xml -o ${CMAKE_BINARY_DIR}/coverage.xml
                    --html-details -o ${CMAKE_BINARY_DIR}/coverage.html
            WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
            COMMENT "Generate coverage report (coverage.xml / coverage.html)")
    endif()
endif()

# --- 安装与包导出 (仅顶层项目; 子项目不安装) ---
if(INDURTDB_IS_TOP_LEVEL)
    include(CMakePackageConfigHelpers)

    install(TARGETS indurtdb EXPORT InduRTDBTargets
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    # v3.8 D4'：irtcli 纳入同一 export set，使 find_package(InduRTDB) 的
    # 消费方能直接用 InduRTDB::irtcli。缺此步时库虽被拷走，CMake 侧却拿不到。
    if(TARGET irtcli)
        install(TARGETS irtcli EXPORT InduRTDBTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    endif()
    install(DIRECTORY include/indurtdb DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    if(TARGET irtcli)
        install(DIRECTORY client/include/irtcli DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    endif()

    install(EXPORT InduRTDBTargets
        FILE InduRTDBTargets.cmake
        NAMESPACE InduRTDB::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/InduRTDB)

    configure_package_config_file(
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/InduRTDBConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/InduRTDBConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/InduRTDB)
    write_basic_package_version_file(
        ${CMAKE_CURRENT_BINARY_DIR}/InduRTDBConfigVersion.cmake
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion)
    install(FILES
        ${CMAKE_CURRENT_BINARY_DIR}/InduRTDBConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/InduRTDBConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/InduRTDB)

    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cmake/indurtdb.pc.in
        ${CMAKE_CURRENT_BINARY_DIR}/indurtdb.pc @ONLY)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/indurtdb.pc
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
endif()
