#pragma once

#include <cstdint>

struct ffxApiHeader;
struct FfxApiResource;

namespace Luma {
namespace Compatibility {
namespace FidelityFX {
// The two bundled FidelityFX kits ship different versions of the same API header. Keep their descriptors in separate translation units.
using DescriptorCall = uint32_t (*)(void**, const ffxApiHeader*);
bool IsFrameGenerationCreate(const ffxApiHeader& header);
uint32_t ConfigureFrameGeneration(void** context, const ffxApiHeader* desc, DescriptorCall configure, bool vulkan);
uint32_t DispatchFrameGeneration(void** context, const ffxApiHeader* desc, DescriptorCall dispatch, bool vulkan);
// Luma's mirror of a D3D12 resource, or the real format of an upgraded Vulkan image. `command_list` is null when the descriptor has none.
bool UseUpgrade(FfxApiResource& resource, void* command_list, bool vulkan);
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
