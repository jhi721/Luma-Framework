#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <string>
#include <vector>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Trace/RuntimeStatus.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
namespace Tools {
struct BackendReply
{
   std::string name;
   bool initialized = false;
   bool supported = false;
   bool auto_selectable = false;
   std::string provider_version;
   std::string refusal; // Why it can't run what the game draws now
   uint32_t retry_seconds = 0;
   bool prepared = true; // The 64 bit helper can draw with it at once, as for the game's last frame
   bool preparing = false; // It's making its pipelines now
};

struct FgStateReply
{
   bool ok = true;
   Trace::FgInfo frame_generation;
   std::vector<std::string> ignored_args;
};

struct SrStateReply
{
   bool ok = true;
   bool enabled = false;
   std::string user_type;
   std::string active_type;
   std::string refusal; // Why the user's choice (Auto's first one) doesn't run
   std::string next_try;
   bool drew_this_frame = false;
   uint32_t output_width = 0;
   uint32_t output_height = 0;
   uint32_t render_width = 0;
   uint32_t render_height = 0;
   bool dynamic_resolution = false;
   bool hdr = false;
   bool inverted_depth = false;
   float jitter_x = 0.f;
   float jitter_y = 0.f;
   float vert_fov = 0.f;
   float near_plane = 0.f;
   float far_plane = 0.f;
   bool reset = false;
   int jitter_phases = 0;
   bool ray_reconstruction = false; // The last draw was DLSS Ray Reconstruction's
   uint32_t ray_reconstruction_preset = 0; // NGX's value: 4 is D
   std::string ray_reconstruction_reason; // Why it doesn't run
   uint32_t ray_reconstruction_retry_seconds = 0;
   std::vector<BackendReply> backends;
   std::vector<std::string> ignored_args;
};

struct SrCaptureReply
{
   bool ok = true;
   std::string active_type;
   uint32_t render_width = 0;
   uint32_t render_height = 0;
   uint32_t output_width = 0;
   uint32_t output_height = 0;
   float jitter_x = 0.f;
   float jitter_y = 0.f;
   std::string note;
   std::vector<std::string> ignored_args;
};

namespace {
std::string ProviderName(Effects::SR::Provider type)
{
   switch (type)
   {
   case Effects::SR::Provider::None: return "Off";
   case Effects::SR::Provider::Auto: return "Auto";
   case Effects::SR::Provider::Dlss: return "DLSS";
   case Effects::SR::Provider::Fsr3: return "FSR 3";
   case Effects::SR::Provider::Fsr4: return "FSR 4";
   case Effects::SR::Provider::XeSS: return "XeSS";
   case Effects::SR::Provider::LumaTaa: return "Luma TAA";
   default: return "Unknown";
   }
}
} // namespace

std::string SrState(const Request& request)
{
   const Effects::SR::RuntimeInfo info = Effects::SR::GetRuntimeInfo();
   SrStateReply reply;
   reply.enabled = info.enabled;
   reply.user_type = ProviderName(info.provider);
   reply.active_type = std::string(Effects::SR::GetTypeName(info.active_provider));
   reply.refusal = Effects::SR::GetRefusal(info);
   reply.next_try = Effects::SR::GetRetry(info);
   reply.drew_this_frame = info.drew_this_frame;
   reply.output_width = info.settings.output_width;
   reply.output_height = info.settings.output_height;
   reply.render_width = info.last_draw.render_width ? info.last_draw.render_width : info.settings.render_width;
   reply.render_height = info.last_draw.render_height ? info.last_draw.render_height : info.settings.render_height;
   reply.dynamic_resolution = info.settings.dynamic_resolution;
   reply.hdr = info.settings.hdr;
   reply.inverted_depth = info.settings.inverted_depth;
   reply.jitter_x = info.last_draw.jitter_x;
   reply.jitter_y = info.last_draw.jitter_y;
   reply.vert_fov = info.last_draw.vert_fov;
   reply.near_plane = info.last_draw.near_plane;
   reply.far_plane = info.last_draw.far_plane;
   reply.reset = info.last_draw.reset;
   reply.jitter_phases = info.jitter_phases;
   reply.ray_reconstruction = Effects::SR::RunsRayReconstruction(info);
   if (reply.ray_reconstruction)
      reply.ray_reconstruction_preset = info.settings.ray_reconstruction_preset;
   else
      reply.ray_reconstruction_reason = Effects::SR::GetRayReconstructionObstacle(info);
   reply.ray_reconstruction_retry_seconds = info.ray_reconstruction.retry_seconds;
   for (size_t i = 0; i < Effects::SR::TYPE_COUNT; i++)
   {
      const Effects::SR::Capabilities& cap = info.backends[i];
      reply.backends.push_back({std::string(Effects::SR::GetTypeName(Effects::SR::Type(i))), cap.initialized, cap.supported, cap.auto_selectable,
         cap.provider_version, cap.refusal, cap.retry_seconds, cap.prepared, cap.preparing});
   }
   reply.ignored_args = GetIgnoredArgs(request, {});
   return Utils::Json::Write(reply);
}

std::string SrCapture(const Request& request)
{
   const Effects::SR::RuntimeInfo info = Effects::SR::GetRuntimeInfo();
   if (info.active_provider == Effects::SR::Type::None)
      return Error("SR is not active");
   SrCaptureReply reply;
   reply.active_type = std::string(Effects::SR::GetTypeName(info.active_provider));
   reply.render_width = info.last_draw.render_width ? info.last_draw.render_width : info.settings.render_width;
   reply.render_height = info.last_draw.render_height ? info.last_draw.render_height : info.settings.render_height;
   reply.output_width = info.settings.output_width;
   reply.output_height = info.settings.output_height;
   reply.jitter_x = info.last_draw.jitter_x;
   reply.jitter_y = info.last_draw.jitter_y;
   reply.note = "Use luma_read_resource on TAA draw slots (t1=depth, t2=color, rtv0=output) for pixel readback.";
   reply.ignored_args = GetIgnoredArgs(request, {"out_dir", "format", "buffers"});
   return Utils::Json::Write(reply);
}

std::string FgState(const Request& request)
{
   FgStateReply reply;
   reply.frame_generation = Trace::GetFrameGenerationInfo();
   reply.ignored_args = GetIgnoredArgs(request, {});
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
