#pragma once

#include <cstdint>

namespace Luma {
namespace Math {

struct int2
{
   int32_t x = 0;
   int32_t y = 0;

   friend constexpr bool operator==(const int2&, const int2&) = default;
};

struct uint2
{
   uint32_t x = 0;
   uint32_t y = 0;

   friend constexpr bool operator==(const uint2&, const uint2&) = default;
};

struct uint4
{
   uint32_t x = 0;
   uint32_t y = 0;
   uint32_t z = 0;
   uint32_t w = 0;

   friend constexpr bool operator==(const uint4&, const uint4&) = default;
};

struct float2
{
   float x = 0.f;
   float y = 0.f;

   friend constexpr bool operator==(const float2&, const float2&) = default;
};

struct float3
{
   float x = 0.f;
   float y = 0.f;
   float z = 0.f;

   friend constexpr bool operator==(const float3&, const float3&) = default;
};

struct float4
{
   float x = 0.f;
   float y = 0.f;
   float z = 0.f;
   float w = 0.f;

   friend constexpr bool operator==(const float4&, const float4&) = default;
};

// Of a 4x4, row or column major. Negative for a mirrored view (a planar reflection's).
template <typename T>
double GetDeterminant(const T* m)
{
   const auto minor = [&](int a, int b, int row) { return double(m[row * 4 + a]) * double(m[(row + 1) * 4 + b]) - double(m[row * 4 + b]) * double(m[(row + 1) * 4 + a]); };
   return minor(0, 1, 0) * minor(2, 3, 2) - minor(0, 2, 0) * minor(1, 3, 2) + minor(0, 3, 0) * minor(1, 2, 2) + minor(1, 2, 0) * minor(0, 3, 2) - minor(1, 3, 0) * minor(0, 2, 2) + minor(2, 3, 0) * minor(0, 1, 2);
}

uint2 FindClosestIntegerResolutionForAspectRatio(double width, double height, double aspect_ratio);
} // namespace Math

using Math::uint2;
} // namespace Luma
