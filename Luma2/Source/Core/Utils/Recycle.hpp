#pragma once

#include <utility>

namespace Luma {
namespace Utils {
// The container empty, with the memory it had: for the one that takes its place
template <typename Container>
Container Recycle(Container& container)
{
   container.clear();
   return std::move(container);
}
} // namespace Utils
} // namespace Luma
