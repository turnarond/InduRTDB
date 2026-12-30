# rtdbd_host 契约测试（纯 C++17，不依赖 VSOA）
find_package(GTest REQUIRED)

add_executable(test_host_point_model test_host_point_model.cpp)
target_link_libraries(test_host_point_model PRIVATE
    rtdbd_host
    GTest::gtest GTest::gtest_main)
set_target_properties(test_host_point_model PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME test_host_point_model COMMAND test_host_point_model)

add_executable(test_host_embedded_runtime test_host_embedded_runtime.cpp)
target_link_libraries(test_host_embedded_runtime PRIVATE
    rtdbd_host
    GTest::gtest GTest::gtest_main)
set_target_properties(test_host_embedded_runtime PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME test_host_embedded_runtime COMMAND test_host_embedded_runtime)

# 消费者链接检查：仅包含公共头，链接导出别名 InduRTDB::rtdbd_host
add_executable(test_host_consumer_link test_host_consumer_link.cpp)
target_link_libraries(test_host_consumer_link PRIVATE InduRTDB::rtdbd_host)
set_target_properties(test_host_consumer_link PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME test_host_consumer_link COMMAND test_host_consumer_link)

add_executable(test_host_fake_runtime test_host_fake_runtime.cpp)
target_link_libraries(test_host_fake_runtime PRIVATE
    rtdbd_host
    GTest::gtest GTest::gtest_main)
set_target_properties(test_host_fake_runtime PROPERTIES
    CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
add_test(NAME test_host_fake_runtime COMMAND test_host_fake_runtime)
