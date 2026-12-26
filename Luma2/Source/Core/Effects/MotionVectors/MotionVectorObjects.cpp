#include "Effects/MotionVectors/MotionVectorObjects.hpp"

#include <cstring>

namespace Luma {
namespace Effects {
namespace MotionVectors {
ObjectTransform ReadRowVectorTransform(const uint8_t* first_row)
{
   ObjectTransform transform;
   for (size_t row = 0; row < 4; row++)
   {
      std::memcpy(transform.data() + row * 3, first_row + row * 16, 3 * sizeof(float));
   }
   return transform;
}

float TransformDistance(const ObjectTransform& a, const ObjectTransform& b)
{
   float distance = 0.f;
   for (size_t i = 0; i < a.size(); i++)
   {
      distance += (a[i] - b[i]) * (a[i] - b[i]);
   }
   return distance;
}

uint64_t TransformHash(uint64_t key, const ObjectTransform& transform)
{
   constexpr uint32_t FNV_OFFSET = 2166136261u;
   constexpr uint32_t FNV_PRIME = 16777619u;
   static_assert(std::tuple_size_v<ObjectTransform> % 4 == 0);
   const auto bits = [&transform](size_t i) {
      uint32_t value;
      std::memcpy(&value, &transform[i], sizeof(value));
      return ((value << 1) == 0 ? 0u : value);
   };
   uint32_t lane_0 = FNV_OFFSET, lane_1 = FNV_OFFSET, lane_2 = FNV_OFFSET, lane_3 = FNV_OFFSET;
   for (size_t i = 0; i < transform.size(); i += 4)
   {
      lane_0 = (lane_0 ^ bits(i)) * FNV_PRIME;
      lane_1 = (lane_1 ^ bits(i + 1)) * FNV_PRIME;
      lane_2 = (lane_2 ^ bits(i + 2)) * FNV_PRIME;
      lane_3 = (lane_3 ^ bits(i + 3)) * FNV_PRIME;
   }
   uint32_t hash = FNV_OFFSET;
   for (const uint32_t lane : {lane_0, lane_1, lane_2, lane_3})
   {
      hash = (hash ^ lane) * FNV_PRIME;
   }
   return key ^ ((uint64_t(hash) << 32) | hash);
}

Matrix44D Matrix44D::GetTransposed() const
{
   Matrix44D result;
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
         result.m[row * 4 + column] = m[column * 4 + row];
   }
   return result;
}

Matrix44D Matrix44D::GetInverted() const
{
   // By the 2x2 minors of its upper and lower rows
   const std::array<double, 6> upper = {m[0] * m[5] - m[4] * m[1], m[0] * m[6] - m[4] * m[2], m[0] * m[7] - m[4] * m[3], m[1] * m[6] - m[5] * m[2], m[1] * m[7] - m[5] * m[3], m[2] * m[7] - m[6] * m[3]};
   const std::array<double, 6> lower = {m[8] * m[13] - m[12] * m[9], m[8] * m[14] - m[12] * m[10], m[8] * m[15] - m[12] * m[11], m[9] * m[14] - m[13] * m[10], m[9] * m[15] - m[13] * m[11], m[10] * m[15] - m[14] * m[11]};
   const double scale = 1.0 / (upper[0] * lower[5] - upper[1] * lower[4] + upper[2] * lower[3] + upper[3] * lower[2] - upper[4] * lower[1] + upper[5] * lower[0]);
   Matrix44D result;
   result.m = {
      m[5] * lower[5] - m[6] * lower[4] + m[7] * lower[3],
      -m[1] * lower[5] + m[2] * lower[4] - m[3] * lower[3],
      m[13] * upper[5] - m[14] * upper[4] + m[15] * upper[3],
      -m[9] * upper[5] + m[10] * upper[4] - m[11] * upper[3],
      -m[4] * lower[5] + m[6] * lower[2] - m[7] * lower[1],
      m[0] * lower[5] - m[2] * lower[2] + m[3] * lower[1],
      -m[12] * upper[5] + m[14] * upper[2] - m[15] * upper[1],
      m[8] * upper[5] - m[10] * upper[2] + m[11] * upper[1],
      m[4] * lower[4] - m[5] * lower[2] + m[7] * lower[0],
      -m[0] * lower[4] + m[1] * lower[2] - m[3] * lower[0],
      m[12] * upper[4] - m[13] * upper[2] + m[15] * upper[0],
      -m[8] * upper[4] + m[9] * upper[2] - m[11] * upper[0],
      -m[4] * lower[3] + m[5] * lower[1] - m[6] * lower[0],
      m[0] * lower[3] - m[1] * lower[1] + m[2] * lower[0],
      -m[12] * upper[3] + m[13] * upper[1] - m[14] * upper[0],
      m[8] * upper[3] - m[9] * upper[1] + m[10] * upper[0],
   };
   for (double& value : result.m)
      value *= scale;
   return result;
}

Matrix44D operator*(const Matrix44D& a, const Matrix44D& b)
{
   Matrix44D result;
   for (size_t row = 0; row < 4; row++)
   {
      for (size_t column = 0; column < 4; column++)
      {
         double sum = 0.0;
         for (size_t k = 0; k < 4; k++)
            sum += a.m[row * 4 + k] * b.m[k * 4 + column];
         result.m[row * 4 + column] = sum;
      }
   }
   return result;
}
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
