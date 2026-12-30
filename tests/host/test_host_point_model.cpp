/**
 * @file test_host_point_model.cpp
 * @brief rtdbd_host 点模型契约测试：类型数值锁定、值校验。
 */
#include <gtest/gtest.h>
#include "rtdbd_host/point_model.h"

using namespace rtdbd::host;

TEST(HostPointModel, TypesMatchIndurtdbNumericOrder)
{
    static_assert(static_cast<uint8_t>(PointType::Bool) == 0);
    static_assert(static_cast<uint8_t>(PointType::Int32) == 1);
    static_assert(static_cast<uint8_t>(PointType::Double) == 2);
    static_assert(static_cast<uint8_t>(PointType::String) == 3);
    static_assert(static_cast<uint8_t>(PointType::Int64) == 4);
    static_assert(static_cast<uint8_t>(PointType::UInt32) == 5);
    static_assert(static_cast<uint8_t>(PointType::Float) == 6);
    EXPECT_EQ(static_cast<uint8_t>(PointAccess::ReadOnly), 1u);
    EXPECT_EQ(static_cast<uint8_t>(PointAccess::ReadWrite), 3u);
}

TEST(HostPointModel, ValidatesStringLengthAndFloatFiniteness)
{
    std::string reason;
    EXPECT_TRUE(ValidatePointValue(PointValue::MakeString("abc"), &reason));
    EXPECT_FALSE(ValidatePointValue(PointValue::MakeString(std::string(32, 'a')), &reason));
    EXPECT_FALSE(ValidatePointValue(PointValue::MakeDouble(std::nan("")), &reason));
    EXPECT_FALSE(ValidatePointValue(PointValue::MakeFloat(std::numeric_limits<float>::infinity()), &reason));
}
