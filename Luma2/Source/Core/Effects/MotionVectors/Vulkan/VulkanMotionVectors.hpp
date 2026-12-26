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
// Textures a vertex shader reads are this frame's in both of its runs, as on all APIs: what moves in them alone (bones in a texture) has no motion.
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
   PassTarget depth; // Without an image: none (Config::masks_only)
};

enum class ScenePass : uint8_t
{
   None, // Not of the scene
   Jittered, // Its depth tested draws get the scene's jitter
   MotionVectors, // And motion vectors, and the masks. With Config::masks_only the masks alone.
   Unmasked, // Motion vectors, but no masks of its blended draws
};

struct DrawInfo
{
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   uint32_t vertex_shader_hash = 0;
   uint32_t pixel_shader_hash = 0;
   uint32_t vertex_or_index_count = 0;
   uint32_t instance_count = 0;
   uint32_t first_instance = 0;
   std::span<const std::byte> push_constants;
};

// What the module finds in the constants of a draw
struct DrawConstants
{
   std::optional<std::array<float, 16>> camera; // As `Config::frame_camera`
   std::optional<ObjectTransform> transform;
   // What the camera and the transform have in place of the camera's position (UE3's PreViewTranslation), another one each frame. The frame's is that of
   // the first draw with the frame's camera that has one.
   std::optional<std::array<float, 3>> pre_view_translation;
};

struct Scene;

// What a game declares, fixed for the process: it must outlive Luma (a static constexpr). Null functions are absent features.
struct Config
{
   // Asked for each pass with a depth target (all passes with `masks_only`) as it begins, on the thread that records it. The first one accepted after
   // EndScene opens the next frame, and the scene has its size.
   ScenePass (*accept_scene)(const PassTargets& targets) = nullptr;
   // The jitter of the frame that opens, in pixels, +y down. It goes through the viewport: neither the game's matrices nor the vectors have it.
   Math::float2 (*get_jitter)(const DeviceData& device_data, Math::uint2 scene_size) = nullptr;
   // False for the draws of another view into the scene's targets (a scene capture before the main one): no vectors, masks or camera from them
   bool (*accept_viewport)(const VkViewport& viewport, Math::uint2 scene_size) = nullptr;

   // The frame's view projection, 4x4 floats: the first draw's that has it. SetFrameCamera is for the games whose draws don't.
   ConstantsSource frame_camera;
   bool camera_row_vectors = false; // The transpose, as GLSL's matrices are in memory: a column after the other
   bool (*accept_frame_camera)(const std::array<float, 16>& matrix) = nullptr;

   // An object's transform, the tie-break between the draws sharing a draw key: a 3x4, or with `tie_break_row_vectors` a 4x4 (GLSL's mat4 too). Without
   // one they are matched in the order they are drawn in.
   ConstantsSource tie_break;
   bool tie_break_row_vectors = false;
   bool (*find_transform)(const DrawInfo& draw, ObjectTransform* transform) = nullptr; // Asked before `tie_break`, which decides when it's false

   // In place of the two sources, for constants that only the module can find: asked for each draw with motion vectors as the game records it, on that thread,
   // when Resources::CBufferReadback::Vulkan::ReadNow has what the draw reads
   DrawConstants (*find_constants)(const DrawInfo& draw) = nullptr;

   // The upscaler reads the reactive masks (FSR, Luma TAA). The depth tested draws of a pass with motion vectors that are blended by SRC_ALPHA, whatever the
   // destination's factor, and have no motion vectors of their own run again after it, and a texel keeps the strongest mask. They pass the game's depth test,
   // but not its stencil test. Asked as the scene opens.
   bool (*reactive_mask_used)(const DeviceData& device_data) = nullptr;
   // The alpha blended draws (SRC_ALPHA / ONE_MINUS_SRC_ALPHA) of a pass with motion vectors have their own, blended by their alpha. Those with an excluded
   // pixel shader keep the ones of what's behind them. Unlike in D3D11, a blended draw that writes its depth hides the motion of what's behind it: that draw's second
   // run finds another depth than its own.
   bool (*is_excluded_pixel_shader)(uint32_t pixel_shader_hash) = nullptr;
   // Gives the texels no draw wrote yet their camera's motion, before the frame's first alpha blended motion vector draw, which would blend with the fill's
   // marker. It records Luma's own passes, once the game's has ended: Resources::Database::Vulkan::FindBoundDepth is still that one's. It may not call this
   // module.
   void (*fill_markers_before_blend)(VkCommandBuffer command_buffer, DeviceData& device_data, const Scene& scene) = nullptr;
   // The unmatched alpha blended draws write the reactive masks too (their own motion is unknown). Asked as the scene opens.
   bool (*mask_unmatched_blended)(const DeviceData& device_data) = nullptr;
   // The mask of the ONE / ONE draws without a stencil test (UE3 2009's BLEND_Additive translucents, not its stencil tested light passes)
   bool additive_one_mask = false;
   // The blended draws that write depth write no masks (engines drawing their opaque materials and additive light passes blended, with depth writes)
   bool unmasked_depth_writes = false;
   // Replaces the module's choice of the mask a draw without motion vectors writes, by its first target's blend: one of the Mask patches (or the game's), Count
   // for none
   PixelPatch (*get_mask_patch)(const VkPipelineColorBlendAttachmentState& blend, uint32_t pixel_shader_hash, bool writes_depth) = nullptr;
   // Refuse the pixel shaders that write the depth, for the motion vectors and for the masks
   bool targets_only = false;
   bool mask_targets_only = true;
   // The game's own patches (PixelPatch::Game0 on) of a pixel shader's SPIR-V, for the masks: x and y of location 0, the strongest one stays. Empty, with why in
   // `error`, when it can't. Any thread.
   std::vector<uint32_t> (*patch_pixel_shader)(PixelPatch patch, std::span<const uint32_t> code, std::string* error) = nullptr;
   // These pixel shaders are patched from their replacement file, not from the game's code. One that reads Luma's cbuffers or textures can't be.
   bool (*patches_replacement)(uint32_t pixel_shader_hash) = nullptr;
   // Only the masks of the blended draws, for a game with its own motion vectors: no motion vector target, jitter or vectors of the draws. The passes may have
   // no depth, and the draws no depth test. Reads `accept_scene`, `reactive_mask_used` (both required) and what is about the masks alone.
   bool masks_only = false;
   // The fill can run this frame (its depth and shader exist): the target is cleared to its marker, else to zero motion
   bool (*can_fill)(const DeviceData& device_data) = nullptr;
   // The vertices from buffers that the CPU or a compute shader writes are kept too
   bool previous_vertices = false;
   // Every draw streams its vertices into shared buffers, at other offsets each frame: the draw key leaves them out
   bool streamed_vertices = false;
   // A draw without a last frame and with another camera than the frame's writes no motion vectors. Else it writes zero motion.
   bool frame_camera_only = false;
   // In place of the exact comparison of a draw's camera with the frame's (a game whose draws of one view round differently)
   bool (*drawn_with_frame_camera)(const std::array<float, 16>& camera, const std::array<float, 16>& frame_camera) = nullptr;
};

// What the scene's passes made, for the ones after it
struct Scene
{
   Resources::Database::Vulkan::Texture texture; // R16G16_SFLOAT, UV space, previous minus current: "mv_motion_vectors". Null with Config::masks_only.
   Math::uint2 size;
   Math::float2 jitter; // Pixels, +y down
   Math::float2 jitter_ndc; // Of Vulkan's NDC, y down
   Matrix44D reprojection; // This frame's clip space to last frame's (column vectors), identity without both cameras
   std::optional<std::array<float, 16>> camera; // The frame's, as Config::frame_camera
   bool has_previous_camera = false; // Last frame's scene had one too
   bool has_marker = false; // The texels no draw wrote have the fill's marker, else zero motion
   Resources::Database::Vulkan::Texture device_depth; // With the marker, else null: R32_SFLOAT for the upscaler, which the game's fill writes ("mv_device_depth")
   // With Config::reactive_mask_used, else null: what the alpha blended draws wrote (R8G8_UNORM, x reactive, y transparency & composition: "mv_mask_draws"),
   // and the two R8_UNORM masks that the game's fill writes from it for the upscaler ("mv_reactive", "mv_transparency")
   Resources::Database::Vulkan::Texture mask_draws, reactive, transparency;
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
   ShaderStage stage = ShaderStage::Vertex;
   bool patched = false;
   std::string patch;
   std::string refusal; // Why it isn't
};

// What gets no motion vectors as a whole, or ones that lack something
struct RefusalRecord
{
   std::string reason;
   uint32_t count = 0; // Passes, pipelines or draws
};

struct TextureRecord
{
   std::string name;
   Resources::Database::Vulkan::Image image;
};

// A device's module as the dev tools show it
struct Snapshot
{
   bool masks_only = false;
   bool active = false;
   uint32_t frame = 0;
   std::vector<PatchRecord> shaders; // Patched or refused so far
   std::vector<RefusalRecord> refusals;
   std::vector<TextureRecord> textures; // Of the last scene that ended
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
