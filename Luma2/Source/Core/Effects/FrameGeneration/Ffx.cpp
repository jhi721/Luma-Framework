#include "Effects/FrameGeneration/Ffx.hpp"

#if defined(LUMA_USE_FSR_FG) && LUMA_USE_FSR_FG
#include <DirectXMath.h>
#include <algorithm>
#include <cfloat>
#include <cstring>
#include <string_view>
#include <vector>

namespace Luma {
namespace Effects {
namespace FG {
namespace Ffx {
namespace {
void SetCamera(ffxDispatchDescFrameGenerationPrepareV2& prepare, const FrameConstants& frame)
{
   DirectX::XMFLOAT4X4 world_to_view;
   std::memcpy(&world_to_view, frame.world_to_view, sizeof(world_to_view));
   const DirectX::XMMATRIX view = DirectX::XMMatrixInverse(nullptr, DirectX::XMLoadFloat4x4(&world_to_view));
   const auto store = [](float (&out)[3], DirectX::FXMVECTOR value) {
      DirectX::XMFLOAT3 components;
      DirectX::XMStoreFloat3(&components, value);
      out[0] = components.x;
      out[1] = components.y;
      out[2] = components.z;
   };
   store(prepare.cameraPosition, view.r[3]);
   store(prepare.cameraRight, DirectX::XMVector3Normalize(view.r[0]));
   store(prepare.cameraUp, DirectX::XMVector3Normalize(view.r[1]));
   store(prepare.cameraForward, DirectX::XMVector3Normalize(view.r[2]));
}
} // namespace

bool FindFunctions(Api& api, HMODULE library)
{
   const auto find = [library]<typename T>(T& target, const char* name) { target = reinterpret_cast<T>(GetProcAddress(library, name)); };
   find(api.create, "ffxCreateContext");
   find(api.destroy, "ffxDestroyContext");
   find(api.configure, "ffxConfigure");
   find(api.dispatch, "ffxDispatch");
   find(api.query, "ffxQuery");
   if (api.create && api.destroy && api.configure && api.dispatch && api.query)
      return true;
   api = {};
   return false;
}

Versions FindVersions(const Api& api, void* device)
{
   Versions versions;
   uint64_t count = 0;
   ffxQueryDescGetVersions query = {};
   query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
   query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
   query.device = device;
   query.outputCount = &count;
   if (api.query(nullptr, &query.header) != FFX_API_RETURN_OK || !count)
      return versions;
   std::vector<uint64_t> ids(count);
   std::vector<const char*> names(count);
   query.versionIds = ids.data();
   query.versionNames = names.data();
   if (api.query(nullptr, &query.header) != FFX_API_RETURN_OK)
      return versions;
   for (size_t i = 0; i < std::min<size_t>(count, names.size()); ++i)
   {
      const std::string_view name = names[i] ? names[i] : "";
      if (!versions.analytical && name.contains("3.1."))
         versions.analytical = ids[i];
      if (!versions.ml && name.contains("4.0."))
         versions.ml = ids[i];
   }
   return versions;
}

uint32_t GetContextFlags(const FrameConstants& frame, bool hdr)
{
   uint32_t flags = 0;
   if (frame.inverted_depth)
      flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
   if (frame.far_plane == FLT_MAX)
      flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INFINITE;
   if (frame.mvs_jittered)
      flags |= FFX_FRAMEGENERATION_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION;
   if (hdr)
      flags |= FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE;
   return flags;
}

uint32_t GetDebugFlags(DebugView view)
{
   switch (view)
   {
   case DebugView::Overlay: return FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_VIEW;
   case DebugView::TearLines: return FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_TEAR_LINES;
   case DebugView::ResetIndicators: return FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_RESET_INDICATORS;
   case DebugView::PacingLines: return FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES;
   default: return 0;
   }
}

ffxDispatchDescFrameGenerationPrepareV2 MakePrepare(const FrameConstants& frame, uint64_t frame_id, bool reset)
{
   ffxDispatchDescFrameGenerationPrepareV2 prepare = {};
   prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
   prepare.frameID = frame_id;
   prepare.renderSize = {frame.render_size.x, frame.render_size.y};
   prepare.jitterOffset = {frame.jitter_x, frame.jitter_y};
   prepare.motionVectorScale = {frame.mvs_scale.x, frame.mvs_scale.y};
   prepare.frameTimeDelta = std::max(0.1f, frame.time_delta * 1000.f);
   prepare.reset = frame.reset || reset;
   prepare.cameraNear = frame.near_plane;
   prepare.cameraFar = frame.far_plane;
   prepare.cameraFovAngleVertical = frame.vert_fov > 0.f ? frame.vert_fov : 1.0472f;
   prepare.viewSpaceToMetersFactor = 1.f;
   SetCamera(prepare, frame);
   return prepare;
}

ffxReturnCode_t CreateContext(const Api& api, ffxContext& context, ffxCreateContextDescHeader& backend, const ContextRequest& request)
{
   ffxOverrideVersion version_override = {};
   version_override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
   version_override.versionId = request.version;
   backend.pNext = &version_override.header;
   ffxCreateContextDescFrameGenerationVersion version = {};
   version.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION, &backend};
   version.version = FFX_FRAMEGENERATION_VERSION;
   ffxCreateContextDescFrameGeneration desc = {};
   desc.header = {FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION, &version.header};
   desc.flags = request.flags;
   desc.maxRenderSize = {request.max_render_size.x, request.max_render_size.y};
   desc.displaySize = {request.display_size.x, request.display_size.y};
   desc.backBufferFormat = request.format;
   return api.create(&context, &desc.header, nullptr);
}

const char* FindVersionName(const Api& api, ffxContext& context)
{
   ffxQueryGetProviderVersion provider = {};
   provider.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
   return api.query(&context, &provider.header) == FFX_API_RETURN_OK ? provider.versionName : nullptr;
}
} // namespace Ffx
} // namespace FG
} // namespace Effects
} // namespace Luma
#endif
