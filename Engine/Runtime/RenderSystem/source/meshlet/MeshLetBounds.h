#pragma once

#include "meshlet/MeshLetCommon.h"
#include <cmath>
#include <limits>

NS_RENDERSYSTEM_BEGIN

namespace meshlet_detail
{
// 按实际存储的 float 球心计算。远离原点时，球心舍入造成的偏移可能大于半径的一次舍入。
inline double DistanceSquared(const float* a, const float* b)
{
    const double x = double(a[0]) - b[0], y = double(a[1]) - b[1], z = double(a[2]) - b[2];
    return x * x + y * y + z * z;
}

inline float EnclosingRadius(double r)
{
    const float rounded = static_cast<float>(r);
    return rounded < r ? std::nextafter(rounded, std::numeric_limits<float>::infinity()) : rounded;
}
} // namespace meshlet_detail

NS_RENDERSYSTEM_END
