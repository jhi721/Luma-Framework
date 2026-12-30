#include <array>
#include <fstream>
#include <optional>
#include <string>

#include "Luma.hpp"
#include "RayReconstructionTest.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Log/LogFile.hpp"
#include "Settings/SettingsRegistry.hpp"

// A Luma for RayReconstructionTest.cpp: gives its frames to super resolution, with what a game's module gives for Ray Reconstruction
using namespace Luma;
namespace Database = Resources::Database;
namespace SR = Effects::SR;

namespace {
VkDevice device = VK_NULL_HANDLE;
// Of no shader: super resolution is only there for a module with draw events, and this one's draw is the app's call
std::array<uint32_t, 1> no_shader = {1};

Database::Vulkan::Image Describe(const Test::Image& image)
{
   return {.image = image.image,
      .format = image.format,
      .extent = {image.width, image.height, 1},
      .range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      .usage = image.usage,
      .layout = image.layout};
}
} // namespace

// From the next present on. `preset`: the setting's index.
extern "C" __declspec(dllexport) void LumaRrTestSet(bool ray_reconstruction, int preset)
{
   Settings::Set(SR::Keys::SR_PROVIDER, int32_t(SR::Provider::Dlss));
   Settings::Set(SR::Keys::SR_RAY_RECONSTRUCTION, ray_reconstruction);
   Settings::Set(SR::Keys::SR_RAY_RECONSTRUCTION_PRESET, int32_t(preset));
}

// Whether super resolution drew
extern "C" __declspec(dllexport) bool LumaRrTestDraw(VkCommandBuffer commands, const Test::Frame& frame)
{
   DeviceData* const data = Devices::Find(device);
   if (!data)
      return false;
   // The app's wall is 5 units in front of the camera: row vectors, a depth from 0 to 1
   constexpr float NEAR_Z = 0.1f, FAR_Z = 1000.f, RANGE = FAR_Z / (FAR_Z - NEAR_Z);
   const Camera camera = {.jitter_pixels = {frame.jitter[0], frame.jitter[1]},
      .mvs_scale = {1.f, 1.f},
      .vert_fov = 1.f,
      .near_plane = NEAR_Z,
      .far_plane = FAR_Z,
      .camera_cut = frame.reset,
      .has_matrices = frame.lack != Test::Lack::Matrices,
      .view_to_clip = {1.f, 0.f, 0.f, 0.f, 0.f, float(Test::RENDER_WIDTH) / float(Test::RENDER_HEIGHT), 0.f, 0.f, 0.f, 0.f, RANGE, 1.f, 0.f, 0.f, -NEAR_Z * RANGE, 0.f}};
   constexpr Math::uint2 RENDER = {Test::RENDER_WIDTH, Test::RENDER_HEIGHT};
   data->SetRenderRange(frame.lack == Test::Lack::FixedResolution ? std::optional(RenderSizeRange{RENDER, {Test::OUTPUT_WIDTH, Test::OUTPUT_HEIGHT}}) : std::nullopt);
   data->SetRenderResolution(RENDER, &camera);
   Database::TagResource(commands, Database::Sr::COLOR, Describe(frame.color));
   Database::TagResource(commands, Database::Scene::DEPTH, Describe(frame.depth));
   Database::TagResource(commands, Database::Scene::MOTION_VECTORS, Describe(frame.motion));
   Database::TagResource(commands, Database::Sr::OUTPUT, Describe(frame.output));
   if (SR::IsRayReconstructionActive())
   {
      constexpr std::array ENTRIES = {Database::Sr::DIFFUSE_ALBEDO, Database::Sr::SPECULAR_ALBEDO, Database::Sr::NORMALS_ROUGHNESS, Database::Sr::SPECULAR_HIT_DISTANCE,
         Database::Sr::COLOR_BEFORE_TRANSPARENCY, Database::Sr::DEPTH_OF_FIELD};
      static_assert(ENTRIES.size() == Test::GUIDES);
      for (size_t i = 0; i < ENTRIES.size(); i++)
      {
         if (size_t(frame.lack) != i)
            Database::TagResource(commands, ENTRIES[i], Describe(frame.guides[i]));
      }
   }
   return SR::Draw(commands, {.output_size = Math::uint2{Test::OUTPUT_WIDTH, Test::OUTPUT_HEIGHT}});
}

extern "C" __declspec(dllexport) void LumaRrTestGetState(Test::State& state)
{
   static std::string obstacle;
   const SR::RuntimeInfo info = SR::GetRuntimeInfo();
   obstacle = SR::GetRayReconstructionObstacle(info);
   state = {.dlss = info.active_provider == SR::Type::Dlss,
      .active = SR::IsRayReconstructionActive(),
      .ran = SR::RunsRayReconstruction(info),
      .preset = info.settings.ray_reconstruction_preset,
      .phases = device ? SR::GetJitterPhases(device) : 0,
      .obstacle = obstacle.c_str()};
   std::ifstream log(Log::GetPath());
   for (std::string line; std::getline(log, line);)
   {
      for (const bool ray_reconstruction : {false, true})
      {
         const std::string name = ray_reconstruction ? "SR: Vulkan DLSS Ray Reconstruction " : "SR: Vulkan DLSS ";
         state.made[ray_reconstruction] += line.contains(name + "makes ");
         state.released[ray_reconstruction] += line.contains(name + "released");
      }
   }
}

void Luma::Game::Init()
{
   SetInfo(Info{.name = "Vulkan DLSS test", .version = "1.0", .description = "The module of Luma's Ray Reconstruction test.", .state = DevelopmentState::Finished});
   SetOptions(Options{
      .resource_pool = {.idle_evict_frames = Test::IDLE_FRAMES},
      .sr = {.enable = true, .hdr = true, .luma_taa = false, .ray_reconstruction = true},
      .notifications = {.silent_asserts = true},
      .supported_apis = {Api::Vulkan},
   });
   SetEvents(Events{.on_init_device = [](DeviceData& data) { device = std::get<VkDevice>(data.device); }});
   SetEvents(Vulkan::Events{.on_shader_draw = {{no_shader, [](const Vulkan::Call&) { return DrawResult::None; }}}});
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
