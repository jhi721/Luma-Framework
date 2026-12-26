#pragma once

#if DEVELOPMENT
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "Trace/DebugDraw.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Internal {
constexpr uint32_t DIM_BIT_MS = 1u << 11;
constexpr uint32_t DIM_BIT_ARRAY = 1u << 12;
constexpr uint32_t DIM_BIT_2D = 1u << 13;
constexpr uint32_t DIM_BIT_3D = 1u << 14;
// Vulkan: something is bound (D3D's empty slots are null textures)
constexpr uint32_t BOUND_BIT = 1u << 22;
// Vulkan: an integer texture, shown divided by 255. Signed ones are read as unsigned: from SIGN_SHIFT, 1, 2 or 3 for signs in channels of 8, 16 or 32 bits.
constexpr uint32_t INTEGER_BIT = 1u << 23;
constexpr uint32_t SIGN_SHIFT = 24;

// Matches Luma_DisplayComposition.ps_5_0.hlsl t2..t8
enum class Slot : uint32_t
{
   Texture2D = 2,
   Texture2DMS = 3,
   Texture2DArray = 4,
   Texture2DMSArray = 5,
   Texture3D = 6,
   Texture1D = 7,
   Texture1DArray = 8,
};

// Shared state protected by `mutex` (atomics allow lock-free early-out on hot draw paths)
extern std::atomic<bool> active;
extern std::atomic<bool> pass_active;
extern std::atomic<uint64_t> target_address; // Vulkan's handles are 64 bits on x86 too
// Monotonically incremented whenever the target changes, so in-flight deferred/D3D12 candidate snapshots from an older target are ignored
extern std::atomic<uint64_t> target_generation;
// Submission-order instance counter reset on Present (for immediate D3D11 draws and ExecuteCommandList(s) resolution)
extern std::atomic<int32_t> frame_instance_counter;
// Learned per-list local offset for multi-list passes (keeps VRAM to at most 1 snapshot texture per matching command list)
extern std::atomic<int32_t> expected_local_offset;
extern std::mutex mutex;
extern std::string target_id;
extern std::optional<PassTarget> pass_target;
extern ViewMode last_view_mode;
extern uint32_t last_view_slot;
extern uint32_t last_view_space;
extern Options current_options;
extern SnapshotInfo snapshot_info;
extern bool captured_this_frame;
extern bool captured_prev_frame;
extern std::string problem; // Why the last matching call has no snapshot (Vulkan, and D3D for a register space)

extern std::string option_problem; // Why an option can't be applied to the last matching call (Vulkan)

inline bool IsTargetInstance(std::atomic<int32_t>& instance, int32_t target_instance)
{
   const int32_t current_instance = instance.fetch_add(1, std::memory_order_relaxed);
   return target_instance < 0 || current_instance == target_instance;
}

// API-agnostic pass match check against `target` (pipeline_hash or shader_hash, optional native_object and thread_id)
bool MatchesPassIdentity(const PassTarget& target, const Options& options, uint64_t pipeline_hash, uint32_t shader_hash, uintptr_t native_object,
   uint32_t current_thread_id);

// D3D's targets are found by their register alone. Refuses one of another register space with the problem `reason`, so that the same register's in
// space 0 isn't shown for it.
bool RefuseSpace(const PassTarget& target, std::string_view reason);

bool IsDisplayCompositionTargetLocked();
bool HasFreshSnapshotLocked();
bool IsFloatFormat(DXGI_FORMAT format);
bool IsLinearFormat(DXGI_FORMAT format);
// Converts depth/stencil/typeless formats into a readable SRV format (and optional forced typeless resource format for depth/stencil)
DXGI_FORMAT GetReadableSrvFormat(DXGI_FORMAT format, bool stencil = false, DXGI_FORMAT* forced_resource_format = nullptr);
uint64_t ParseAddress(std::string_view text);

// Backend clear hooks called by DebugDraw.cpp on Clear / SetTarget / SetPassTarget / ResetFrame
void ClearD3D11StateLocked(bool clear_frozen_inputs);
void ClearD3D12StateLocked();
void ClearVulkanStateLocked(bool clear_learned); // Which view the target's is, where only its submit tells
// Called by ResetFrame
void EndVulkanFrameLocked();
void ResetD3D11FrozenInputsLocked();
void ResetVulkanFrozenInputsLocked();
// Unless the target changed since `generation`. Empty when they were applied.
void SetOptionProblem(uint64_t generation, std::string problem);
} // namespace Internal
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
