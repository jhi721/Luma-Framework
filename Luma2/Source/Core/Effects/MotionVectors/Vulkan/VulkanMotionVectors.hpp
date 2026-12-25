#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "Common/Math.hpp"
#include "Effects/MotionVectors/MotionVectorObjects.hpp"
#include "Effects/MotionVectors/MotionVectors.hpp"
#include "Game/Game.hpp"
#include "Resources/Resources.hpp"

// Motion vectors for a Vulkan game that renders none, from its own draws (ShaderMotionVectorsSpirv.hpp). Once a pass of the scene ended, its draws run
// again into Luma's target, on the depth they left (EQUAL): the game's pass, its formats and its pixel shaders stay as they are, and only what is seen
// writes. Last frame's buffers are copies the GPU makes then, so it doesn't matter how the game writes them or whether it writes over them. A game:
//   Init: AddEvents(CONFIG)
//   on_present: EndFrame(state, whether an upscaler or TAA runs)
//   on_draw_or_dispatch, at the first pass after the scene: EndScene. Its result has what the upscaler and the game's fill
//   (Includes/Effects/MotionVectorFill.hlsl, with MOTION_VECTOR_NDC_Y_DOWN) need.
// A frame is what is recorded between two EndScene, not two presents: a game (or DXVK) may present on another thread.
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Vulkan {
struct State;

// Where the game's vertex shaders read something
struct ConstantsSource
{
   enum class Kind : uint8_t
   {
      None,
      PushConstants,
      Buffer, // Uniform or storage, in memory the CPU has mapped: else a draw has no such constants
   };

   Kind kind = Kind::None;
   uint32_t set = 0;
   uint32_t binding = 0;
   uint32_t offset = 0;
   uint32_t instance_stride = 0; // Times the draw's first instance: a buffer with an element per object
};

struct PassTarget
{
   VkImage image = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED; // The game's, before Luma's upgrades
   Math::uint2 size;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};

// A pass that begins
struct PassTargets
{
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   std::span<const PassTarget> colors; // Without an image: unused
   PassTarget depth;
};

enum class ScenePass : uint8_t
{
   None, // Not of the scene
   Jittered, // Its depth tested draws get the scene's jitter
   MotionVectors, // And motion vectors
};

struct DrawInfo
{
   uint32_t vertex_shader_hash = 0;
   uint32_t pixel_shader_hash = 0;
   uint32_t vertex_or_index_count = 0;
   uint32_t instance_count = 0;
   uint32_t first_instance = 0;
   std::span<const std::byte> push_constants;
};

// What a game declares, fixed for the process: it must outlive Luma (a static constexpr). Null functions are absent features.
struct Config
{
   // Asked for each pass with a depth target as it begins, on the thread that records it. The first one accepted after EndScene opens the next frame,
   // and the scene has its size.
   ScenePass (*accept_scene)(const PassTargets& targets) = nullptr;
   // The jitter of the frame that opens, in pixels, +y down. It goes through the viewport: neither the game's matrices nor the vectors have it.
   Math::float2 (*get_jitter)(const DeviceData& device_data, Math::uint2 scene_size) = nullptr;

   // The frame's view projection, 4x4 floats: the first draw's that has it. SetFrameCamera is for the games whose draws don't.
   ConstantsSource frame_camera;
   bool camera_row_vectors = false; // The transpose, as GLSL's matrices are in memory: a column after the other
   bool (*accept_frame_camera)(const std::array<float, 16>& matrix) = nullptr;

   // An object's transform, the tie-break between the draws sharing a draw key: a 3x4, or with `tie_break_row_vectors` a 4x4 (GLSL's mat4 too). Without
   // one they are matched in the order they are drawn in.
   ConstantsSource tie_break;
   bool tie_break_row_vectors = false;
   bool (*find_transform)(const DrawInfo& draw, ObjectTransform* transform) = nullptr; // Asked before `tie_break`, which decides when it's false

   // The fill can run this frame (its depth and shader exist): the target is cleared to its marker, else to zero motion
   bool (*can_fill)(const DeviceData& device_data) = nullptr;
   // The vertices from buffers that the CPU or a compute shader writes are kept too
   bool previous_vertices = false;
   // Every draw streams its vertices into shared buffers, at other offsets each frame: the draw key leaves them out
   bool streamed_vertices = false;
   // A draw without a last frame and with another camera than the frame's writes no motion vectors. Else it writes zero motion.
   bool frame_camera_only = false;
};

// What the scene's passes made, for the ones after it
struct Scene
{
   Resources::Database::Vulkan::Texture texture; // R16G16_SFLOAT, UV space, previous minus current: "mv_motion_vectors"
   Math::uint2 size;
   Math::float2 jitter; // Pixels, +y down
   Math::float2 jitter_ndc; // Of Vulkan's NDC, y down
   Matrix44D reprojection; // This frame's clip space to last frame's (column vectors), identity without both cameras
   bool has_marker = false; // The texels no draw wrote have the fill's marker, else zero motion
};

// ---- Init ----

// False, changing nothing, for a config it can't run or a second call. A game that never calls it hooks and allocates nothing.
bool AddEvents(const Config& config);

// Null for a device without the module. Any thread, valid while the device lives.
State* GetState(VkDevice device);

// ---- Any thread ----

// From on_present: whether the next scenes get motion vectors and jitter (never while Luma is off)
void EndFrame(State& state, bool active);
bool IsActive(const State& state);
// At the first pass after the scene. None when it has no motion vectors.
std::optional<Scene> EndScene(State& state);
// The frame's camera (as `Config::frame_camera`), before the scene's first pass with motion vectors ends
void SetFrameCamera(State& state, const std::array<float, 16>& view_projection);
// Forgets what the frame drew so far, for a later view of the same frame (a scene capture before the main one), of any size. Last frame's objects stay.
void RestartView(State& state);
// Everything the motion vectors hold but the pipelines (an upscaler that is off)
void ReleaseSceneResources(State& state);
Stats GetLastStats(State& state);

#if DEVELOPMENT
// ---- Development ----

struct PatchRecord
{
   uint32_t hash = 0;
   bool patched = false;
   std::string patch;
   std::string refusal; // Why it isn't
};

// What gets no motion vectors as a whole
struct RefusalRecord
{
   std::string reason;
   uint32_t count = 0; // Passes, or pipelines
};

// A device's module as the dev tools show it
struct Snapshot
{
   bool active = false;
   uint32_t frame = 0;
   std::vector<PatchRecord> shaders; // The vertex shaders patched or refused so far
   std::vector<RefusalRecord> refusals;
   Resources::Database::Vulkan::Image texture;
   uint64_t history_bytes = 0; // Copied in the last frame
   Stats last_stats;
};

// Any thread, presenting or not. Empty for a game without the module.
std::vector<Snapshot> GetSnapshots();
#endif
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
