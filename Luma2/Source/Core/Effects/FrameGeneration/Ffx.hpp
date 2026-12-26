#pragma once

#include <cstdint>

#include "Effects/FrameGeneration/FrameGenerationModule.hpp"

#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
#include <Windows.h>

#include <framegeneration/include/ffx_framegeneration.h>

namespace Luma {
namespace Effects {
namespace FG {
// AMD's frame generation whatever the graphics API: its library's functions, its versions, and what it's told of a frame
namespace Ffx {
struct Api
{
   PfnFfxCreateContext create = nullptr;
   PfnFfxDestroyContext destroy = nullptr;
   PfnFfxConfigure configure = nullptr;
   PfnFfxDispatch dispatch = nullptr;
   PfnFfxQuery query = nullptr;
};

// False, with none of them, when the library misses one
bool FindFunctions(Api& api, HMODULE library);

struct Versions
{
   uint64_t analytical = 0;
   uint64_t ml = 0;

   // 0 when there's none for this frame
   uint64_t Select(const FrameConstants& frame) const { return frame.has_camera_matrices && ml ? ml : analytical; }
};

// Those the device can run. `device` is the ID3D12Device or the VkDeviceContext.
Versions FindVersions(const Api& api, void* device);

// FfxApiCreateContextFramegenerationFlags
uint32_t GetContextFlags(const FrameConstants& frame, bool hdr);
// FfxApiDispatchFramegenerationFlags
uint32_t GetDebugFlags(DebugView view);
// All but the command list, the flags and the resources
ffxDispatchDescFrameGenerationPrepareV2 MakePrepare(const FrameConstants& frame, uint64_t frame_id, bool reset);

struct ContextRequest
{
   uint64_t version = 0; // Of Versions
   uint32_t flags = 0;
   Math::uint2 max_render_size = {};
   Math::uint2 display_size = {};
   uint32_t format = 0; // FfxApiSurfaceFormat
};

// The one that generates. `backend` is the graphics API's description of the device.
ffxReturnCode_t CreateContext(const Api& api, ffxContext& context, ffxCreateContextDescHeader& backend, const ContextRequest& request);
// The name of the version it runs, null when it doesn't tell
const char* FindVersionName(const Api& api, ffxContext& context);
} // namespace Ffx
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
