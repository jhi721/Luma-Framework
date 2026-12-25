#pragma once

#include <cstdint>
#include <mutex>

namespace Luma {
namespace Effects {
namespace SR {
// Luma's users of NGX on D3D11 and on D3D12. Each has one NGX for the process, which any shutdown ends for all its devices, the game's too: the last
// user shuts it down, and only when the game doesn't use it. Vulkan's are in Vulkan::NgxSession.
namespace NgxUsers {
struct Users
{
   std::mutex mutex; // Also held while NGX starts and shuts down
   uint32_t count = 0;
};

inline Users d3d11;
inline Users d3d12;
} // namespace NgxUsers
} // namespace SR
} // namespace Effects
} // namespace Luma
