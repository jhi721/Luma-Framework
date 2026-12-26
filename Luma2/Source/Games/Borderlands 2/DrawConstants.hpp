#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectors.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"

// The camera and the object's matrix among a vertex shader's constants, by the registers of the game's own shaders (NOTES.md): the view projection at
// c0-c3, the camera's position at c4, PreViewTranslation at c5, LocalToWorld at c6-c9, or after the bones at c231-c234. All are matrices for row vectors.
namespace DrawConstants {
using Register = std::array<float, 4>;
using Luma::Effects::MotionVectors::Vulkan::DrawConstants;
using Luma::Shaders::DxvkBindings::Layout;

inline constexpr uint32_t REGISTER_COUNT = 256;
inline constexpr uint32_t PRE_VIEW_TRANSLATION = 5;
inline constexpr uint32_t LOCAL_TO_WORLD = 6;
inline constexpr uint32_t SKINNED_LOCAL_TO_WORLD = 231;

inline bool IsTransform(std::span<const Register, 4> rows)
{
   return rows[0][3] == 0.f && rows[1][3] == 0.f && rows[2][3] == 0.f && rows[3][3] == 1.f;
}

// For column vectors
inline Luma::Effects::MotionVectors::ObjectTransform ToTransform(std::span<const Register, 4> rows)
{
   Luma::Effects::MotionVectors::ObjectTransform transform;
   for (size_t row = 0; row < 3; row++)
   {
      for (size_t column = 0; column < 4; column++)
         transform[row * 4 + column] = rows[column][row];
   }
   return transform;
}

inline std::array<float, 16> ToMatrix(std::span<const Register, 4> rows)
{
   std::array<float, 16> matrix;
   for (size_t i = 0; i < matrix.size(); i++)
      matrix[i] = rows[i / 4][i % 4];
   return matrix;
}

// DXVK gives no register numbers on AMD, only their order: what the shader reads of c4 and c5 shows in where the object's matrix is
template <typename Read>
DrawConstants FindUnnamed(uint32_t count, const Read& read)
{
   DrawConstants found;
   std::array<uint32_t, REGISTER_COUNT> registers;
   std::array<Register, REGISTER_COUNT> values;
   for (uint32_t i = 0; i < count; i++)
      registers[i] = i;
   if (count < 4 || count > REGISTER_COUNT || !read(std::span<const uint32_t>(registers).first(count), std::span(values).first(count)))
      return found;
   const auto rows = [&](size_t first) { return std::span<const Register, 4>(values.data() + first, 4); };
   found.camera = ToMatrix(rows(0));
   for (size_t before : {0, 1, 2})
   {
      const size_t first = 4 + before;
      if (first + 4 > count || !IsTransform(rows(first)))
         continue;
      found.transform = ToTransform(rows(first));
      // The camera's position is in the translated world too: about zero
      const Register& last = values[first - 1];
      if (before == 2 || (before == 1 && std::max({std::abs(last[0]), std::abs(last[1]), std::abs(last[2])}) > 1.f))
         found.pre_view_translation = {last[0], last[1], last[2]};
      break;
   }
   return found;
}

// `read(registers, values)`: the call's own values of the registers, all of them or false
template <typename Read>
DrawConstants Find(const Layout& layout, const Read& read)
{
   DrawConstants found;
   if (!layout.constants_error.empty())
      return found;
   // The shaders that index the bones have all of the registers: whether they read c5 isn't known, and what is there can be another shader's
   const auto is_whole = [](const Layout::Constants& range) { return range.count >= SKINNED_LOCAL_TO_WORLD + 4; };
   const bool whole = (layout.unnamed_constants && is_whole(*layout.unnamed_constants)) || std::ranges::any_of(layout.constants, is_whole);
   if (layout.unnamed_constants && !whole)
      return FindUnnamed(layout.unnamed_constants->count, read);
   const auto has = [&](uint32_t first, uint32_t count) {
      for (uint32_t i = first; i < first + count; i++)
      {
         if (!whole && std::ranges::none_of(layout.constants, [&](const Layout::Constants& range) { return i >= range.first && i - range.first < range.count; }))
            return false;
      }
      return true;
   };

   std::array<uint32_t, 9> registers;
   std::array<Register, 9> values;
   size_t count = 0;
   const auto add = [&](uint32_t first, uint32_t size) {
      for (uint32_t i = 0; i < size; i++)
         registers[count++] = first + i;
      return count - size;
   };
   const bool has_camera = has(0, 4), has_translation = !whole && has(PRE_VIEW_TRANSLATION, 1), has_transform = has(LOCAL_TO_WORLD, 4);
   const size_t camera = has_camera ? add(0, 4) : 0;
   const size_t translation = has_translation ? add(PRE_VIEW_TRANSLATION, 1) : 0;
   const size_t transform = has_transform ? add(LOCAL_TO_WORLD, 4) : 0;
   if (count == 0 || !read(std::span<const uint32_t>(registers).first(count), std::span(values).first(count)))
      return found;
   const auto rows = [&](size_t first) { return std::span<const Register, 4>(values.data() + first, 4); };
   if (has_camera)
      found.camera = ToMatrix(rows(camera));
   if (has_translation)
      found.pre_view_translation = {values[translation][0], values[translation][1], values[translation][2]};
   if (has_transform && IsTransform(rows(transform)))
   {
      found.transform = ToTransform(rows(transform));
   }
   // Second, as a static mesh leaves the last skinned one's there. By itself, as the memory between the two is slow to read.
   else if (has(SKINNED_LOCAL_TO_WORLD, 4))
   {
      constexpr std::array<uint32_t, 4> SKINNED = {SKINNED_LOCAL_TO_WORLD, SKINNED_LOCAL_TO_WORLD + 1, SKINNED_LOCAL_TO_WORLD + 2, SKINNED_LOCAL_TO_WORLD + 3};
      std::array<Register, 4> skinned;
      if (read(std::span<const uint32_t>(SKINNED), std::span(skinned)) && IsTransform(skinned))
         found.transform = ToTransform(skinned);
   }
   return found;
}
} // namespace DrawConstants
