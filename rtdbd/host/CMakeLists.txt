# rtdbd_host —— 产品无关的共享宿主库（点模型 / Runtime 端口 / EmbeddedRuntime / FakeRuntime）
add_library(rtdbd_host STATIC
    src/fake_runtime.cpp
    src/embedded_runtime.cpp
)
add_library(InduRTDB::rtdbd_host ALIAS rtdbd_host)
target_include_directories(rtdbd_host PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(rtdbd_host PUBLIC rtdbd_embed)
set_target_properties(rtdbd_host PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rtdbd_host PRIVATE -Wall -Wextra -Werror)
endif()
