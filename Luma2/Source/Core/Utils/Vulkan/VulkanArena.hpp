#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <type_traits>
#include <vector>

namespace Luma {
namespace Utils {
namespace Vulkan {
// Owns what a copied create info points to
class Arena
{
public:
   template <typename Value>
   Value* Copy(const Value* values, size_t count)
   {
      static_assert(std::is_trivially_copyable_v<Value>);
      if (!values || count == 0)
         return nullptr;
      // new[] of bytes is aligned for every Vulkan structure
      std::byte* bytes = blocks.emplace_back(std::make_unique<std::byte[]>(sizeof(Value) * count)).get();
      std::memcpy(bytes, values, sizeof(Value) * count);
      return reinterpret_cast<Value*>(bytes);
   }

private:
   std::vector<std::unique_ptr<std::byte[]>> blocks;
};
} // namespace Vulkan
} // namespace Utils
} // namespace Luma
