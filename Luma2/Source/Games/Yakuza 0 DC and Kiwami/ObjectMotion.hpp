#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

#include <d3d12.h>
#include <wrl/client.h>

#include "Common/Math.hpp"
#include "Game/Game.hpp"

#include "Engine.hpp"

// The motion of what moves on its own: the depth prepass draws of the characters, the hair and the trees run the offline patched shaders of
// MotionVectorShaders.h, which keep every vertex's position in a cache, read last frame's from the other one and write the motion between
// them to a second render target. The rigid world's moved parts get last frame's world matrix instead. The camera's motion fills the rest.
namespace ObjectMotion {
using Microsoft::WRL::ComPtr;

inline constexpr DXGI_FORMAT FORMAT = DXGI_FORMAT_R16G16_FLOAT;
// The largest float16, what the target is cleared to (MOTION_VECTOR_MARKER in MotionVectorFill.hlsl)
inline constexpr float MARKER = 65504.f;

// The parameters the patched shaders read in their own register space
inline constexpr Luma::Resources::Bindings::GameRootParameter ROOT_PARAMETERS[] = {
   {.type = D3D12_ROOT_PARAMETER_TYPE_CBV, .shader_register = 9}, // CameraConstants
   {.type = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS, .shader_register = 8, .constant_count = 4}, // Run::draw_constants
   {.type = D3D12_ROOT_PARAMETER_TYPE_UAV, .shader_register = 0}, // The position cache this frame writes
   {.type = D3D12_ROOT_PARAMETER_TYPE_SRV, .shader_register = 0}, // The one last frame wrote
};

// Development knobs
inline int32_t Enabled = 1;
inline int32_t RigidEnabled = 1;
// Two draw runs whose bone 0 is at most this far apart (meters) are the same object in two frames
inline float MatchDistance = 0.5f;
// A previous position further than this (meters) from where a static vertex would be is a wrong match, so the camera motion stays
inline float MaxDistance = 1.f;
inline float RigidMatchDistance = 1.f;

enum class Count : uint8_t
{
   Patched,
   Matched,
   New,
   Overflow,
   TiebreakCollisions,
   RigidStatic,
   RigidMoving,
   RigidNew,
   RefusedBundle,
   RefusedNotIndexed,
   RefusedInstanced,
   RefusedBaseVertex,
   RefusedTargets,
   RefusedOtherDepth,
   RefusedNoTexture,
   RefusedNoRoot,
   RefusedNoVariant,
   RefusedNoMirror,
   RefusedNoVertexBuffer,
   RefusedNoBuffers,
   Total,
};

inline constexpr std::array<const char*, size_t(Count::Total)> COUNT_NAMES = {"mv.patched", "mv.matched", "mv.new", "mv.overflow", "mv.tiebreak_collisions",
   "mv.rigid_static", "mv.rigid_moving", "mv.rigid_new", "mv.refused.bundle", "mv.refused.not_indexed", "mv.refused.instanced", "mv.refused.base_vertex",
   "mv.refused.targets", "mv.refused.other_depth", "mv.refused.no_texture", "mv.refused.no_root", "mv.refused.no_variant", "mv.refused.no_mirror",
   "mv.refused.no_vertex_buffer", "mv.refused.no_buffers"};
#if DEVELOPMENT
inline std::array<std::atomic<uint32_t>, size_t(Count::Total)> counts = {}; // Being counted
inline std::array<uint32_t, size_t(Count::Total)> frame_counts = {}; // The last frame's
#endif

inline void AddCount([[maybe_unused]] Count count)
{
#if DEVELOPMENT
   counts[size_t(count)].fetch_add(1, std::memory_order_relaxed);
#endif
}

// 3x4, row-major, translations in floats 3, 7 and 11
using World = std::array<float, 12>;

// One of MotionVectorShaders.h's pairs, by both of its shaders, as neither tells a prepass draw alone
struct Pair
{
   std::span<const uint8_t> vertex_shader;
   std::span<const uint8_t> pixel_shader;
   bool rigid = false; // Gets last frame's world matrix, not a cache
   uint32_t cache_stride = 0; // Bytes a vertex: the trees' wind also moves w
};

const Pair* FindPair(uint32_t vertex_shader, uint32_t pixel_shader);
std::span<const uint32_t> GetPixelShaders(); // Of all pairs

// Game::D3D12::Events::on_set_vertex_buffers
void OnSetVertexBuffers(ID3D12GraphicsCommandList* command_list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views);

// The parts of one asset drawn in a row: a character, hair or tree mesh instance of a frame
struct Object
{
   D3D12_GPU_VIRTUAL_ADDRESS vertex_buffer = 0;
   uint32_t first_index = 0; // Of its first part
   std::array<float, 3> anchor = {};
   uint32_t write_base = 0; // Its slot in the cache this frame wrote
   uint32_t vertex_count = 0; // 0: no slot
   bool claimed = false;
   std::vector<uint32_t> parts; // The first indices of the parts it drew, rising: only their vertices are in its slot
};

// b9 of the patched vertex shaders: last frame's cb12 (31 rows), this frame's jitter and the squared distance gate, how far c_location
// moved, then last frame's world matrix (3 rows, only the rigid world's shaders read it)
inline constexpr size_t CAMERA_ROWS = 36;
using CameraConstants = std::array<float, CAMERA_ROWS * 4>;

// The object a thread is recording on a list in a frame: its draws' root arguments
struct Run
{
   const void* command_list = nullptr;
   uint64_t frame = UINT64_MAX;
   D3D12_GPU_VIRTUAL_ADDRESS vertex_buffer = 0;
   uint32_t last_first_index = 0;
   std::array<uint32_t, 4> draw_constants = {}; // Read base, write base, slot vertex count, has previous
   // Of the frame's caches, which State keeps through it
   ID3D12Resource* write_cache = nullptr;
   ID3D12Resource* read_cache = nullptr;
   CameraConstants camera_constants = {};
   size_t object = 0; // In the frame's `objects`
   std::vector<uint32_t> previous_parts; // The parts its match drew last frame, empty without one
};

enum class RigidMotion : uint8_t
{
   Static,
   Moving,
   New,
};

struct DrawInputs
{
   const Pair* pair = nullptr;
   const World* world = nullptr; // Bone 0's or the part's. Null: the engine's constants couldn't be read.
   const World* previous_world = nullptr; // A moved rigid part's last frame's
   uint64_t frame = 0;
   // The draw's own
   uint32_t target_count = 0;
   D3D12_CPU_DESCRIPTOR_HANDLE target = {};
   DXGI_FORMAT target_format = DXGI_FORMAT_UNKNOWN;
   D3D12_CPU_DESCRIPTOR_HANDLE depth = {}; // Zero if it isn't the scene's
   // The object motion vectors', a render target of the draw's target's size that holds the marker. Null if it can't be written now.
   ID3D12Resource* motion = nullptr;
   D3D12_CPU_DESCRIPTOR_HANDLE motion_target = {};
};

// A device's. Any thread.
class State
{
public:
   // Records the draw in the game's place with its patched shaders: true. Else the game's has to run, and its object keeps the camera's
   // motion. The game's pipeline and targets are bound again after it.
   bool Draw(const Luma::Game::D3D12::Call& call, const DrawInputs& inputs);
   // A rigid part against last frame's draws of it: one with the same matrix, else the nearest within RigidMatchDistance (its matrix goes to
   // `previous_world`)
   RigidMotion MatchRigid(const Luma::Game::D3D12::Call& call, const World& world, uint64_t frame, World& previous_world);
   // Motion vectors stopped: the caches go with their history
   void Release();

private:
   // A camera as the engine's constants had it at the first patched draw of a frame, and the jitter that frame's projections got
   struct Camera
   {
      std::array<float, OldEngine::CAMERA_CONSTANTS> constants = {};
      Luma::Math::float2 jitter_ndc = {};
   };

   struct RigidPart
   {
      D3D12_GPU_VIRTUAL_ADDRESS vertex_buffer = 0;
      uint32_t first_index = 0; // A part's draw always starts there

      bool operator==(const RigidPart&) const = default;
   };

   struct RigidPartHash
   {
      size_t operator()(const RigidPart& part) const { return size_t((part.vertex_buffer * 0x9E3779B97F4A7C15ull) ^ (uint64_t(part.first_index) * 0xC2B2AE3D27D4EB4Full)); }
   };

   struct RigidDraw
   {
      World world = {};
      bool claimed = false;
   };

   using RigidDraws = std::unordered_map<RigidPart, std::vector<RigidDraw>, RigidPartHash>;

   // With `mutex` held. False if there are no caches or constants.
   bool BeginFrame(ID3D12Device* device, uint64_t new_frame);
   bool StartRun(Run& run, const Luma::Game::D3D12::Call& call, const DrawInputs& inputs, D3D12_GPU_VIRTUAL_ADDRESS vertex_buffer, uint32_t vertex_count);
   void AddPart(const Run& run, uint32_t first_index);
   bool StartRigidDraw(Run& run, ID3D12Device* device, const DrawInputs& inputs);

   std::mutex mutex; // Guards all but the rigid draws
   uint64_t frame = UINT64_MAX; // Of `objects`
   std::vector<Object> previous_objects;
   std::vector<Object> objects;
   uint64_t next_byte = 0; // Where the next slot may start in this frame's cache
   Camera camera; // Of `frame`
   CameraConstants camera_constants = {};
   // Raw buffers in the common state, never transitioned: D3D12 promotes a buffer at its first use in an execution and decays it after. Each
   // frame writes one and reads the other, by its parity.
   std::array<ComPtr<ID3D12Resource>, 2> caches;
   bool caches_failed = false;

   std::mutex rigid_mutex; // Guards the rest
   uint64_t rigid_frame = UINT64_MAX;
   RigidDraws previous_rigid_draws;
   RigidDraws rigid_draws;
};
} // namespace ObjectMotion
