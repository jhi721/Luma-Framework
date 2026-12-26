#pragma once

#include <Windows.h>
#include <array>
#include <concepts>
#include <cstdint>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Hooks/D3D11Functions.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Common/Api.hpp"
#include "Common/Device.hpp"
#include "Common/Math.hpp"
#include "Compatibility/Compatibility.hpp"
#include "Display/Display.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/LowLatency/LowLatency.hpp"
#include "Effects/SuperResolution/SuperResolution.hpp"
#include "Resources/Resources.hpp"
#include "Notifications/Notifications.hpp"
#include "Settings/Settings.hpp"
#include "Shaders/Shaders.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

namespace Luma {
struct DeviceData;

namespace Game {
enum class DrawResult : uint8_t
{
   None, // The game's call runs, with what the callback changed
   Skip, // The game's call doesn't run
   Replaced, // The callback drew in its place (RunOriginal draws the game's call with other bindings): the game's call doesn't run
};

struct SwapchainDesc
{
   Api api = Api::D3D11; // The device or queue that creates it
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT buffer_count = 0;
   UINT flags = 0;
   // Kept by a resize, which ignores changes to them
   DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_DISCARD;
   UINT sample_count = 1;
   bool windowed = true;
   // ResizeBuffers: the format and count are the swapchain's current ones where the game kept them (zero or unknown)
   bool resize = false;
};

// Init only: registration requests hooks. Callbacks are untracked and observe-only unless documented otherwise.
struct Events
{
   // After Core's objects on the device and the GameDeviceData are created
   void (*on_init_device)(DeviceData& device_data) = nullptr;
   // The game released its last reference. First, while Core's objects are still valid; the GameDeviceData is destroyed after.
   void (*on_destroy_device)(DeviceData& device_data) = nullptr;
   // At each creation and resize, before Core's own changes: may edit the desc. On Vulkan the desc says what the game's swapchain means in DXGI's
   // terms, and what the surface or the swapchain doesn't allow is refused with a log:
   // - buffer_count is kept within what the surface allows.
   // - flags only has DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING, which is the present mode (immediate or relaxed FIFO).
   // - windowed is false for a game that may take exclusive fullscreen (VK_EXT_full_screen_exclusive). Set, it doesn't get it; it can't be cleared.
   // - format can't change, the game's views name it: Display::Swapchain::Options::upgrade_buffer changes it with them.
   // - swap_effect and sample_count have no meaning.
   void (*on_create_swapchain)(SwapchainDesc& desc) = nullptr;
   // At the end of a creation and of each resize, the device's output resolution already set. The swapchain is null on Vulkan.
   void (*on_init_swapchain)(DeviceData& device_data, IDXGISwapChain* swapchain, bool resize) = nullptr;
   // Before per-device present work, display update, composition, overlay and LumaSettings publication, so the callback can contribute to the frame being composed and reset per-frame state. The swapchain is null on Vulkan.
   void (*on_present)(DeviceData& device_data, IDXGISwapChain* swapchain) = nullptr;
   // After Core's own work on a present that succeeded, on the presenting thread. The swapchain is null on Vulkan.
   void (*on_post_present)(DeviceData& device_data, IDXGISwapChain* swapchain) = nullptr;
   // Before Core forgets the swapchain, which is null on Vulkan
   void (*on_destroy_swapchain)(IDXGISwapChain* swapchain) = nullptr;

   // The overlay, on the presenting thread while the part is shown: drawn with UI::Widgets. Plain settings go through the registry instead.
   void (*on_draw_settings)(DeviceData& device_data) = nullptr; // Below the registry's settings
   void (*on_draw_info)(DeviceData& device_data) = nullptr; // In the Info tab (Development and Test) or above About
   void (*on_draw_about)(DeviceData& device_data) = nullptr; // Above the credits
   void (*on_draw_development)(DeviceData& device_data) = nullptr; // Development builds only
};

namespace D3D11 {
// The arguments `function` doesn't take are zero
struct DrawCall
{
   Hooks::D3D11::Function function;
   UINT vertex_or_index_count = 0;
   UINT instance_count = 0;
   UINT start_vertex_or_index = 0;
   INT base_vertex = 0;
   UINT start_instance = 0;
   ID3D11Buffer* arguments = nullptr; // Indirect draws
   UINT arguments_offset = 0;
};

struct DispatchCall
{
   UINT x = 0;
   UINT y = 0;
   UINT z = 0;
   ID3D11Buffer* arguments = nullptr;
   UINT arguments_offset = 0;
};

struct Call
{
   ID3D11Device* device = nullptr;
   ID3D11DeviceContext* context = nullptr;
   DeviceData* device_data = nullptr;
   const DrawCall* draw = nullptr; // Null for a dispatch
   const DispatchCall* dispatch = nullptr; // Null for a draw
   // The game's shader bound per stage (ShaderStage order), 0 where none is or for one Luma didn't see created
   std::array<uint32_t, 6> hashes = {};
   Shaders::StageSet variant_stages;
};

using DrawCallback = DrawResult (*)(const Call& call);

// `callback` runs for a call with any of `hashes` bound. The hashes must outlive Luma (static arrays).
struct ShaderDraw
{
   std::span<const uint32_t> hashes;
   DrawCallback callback = nullptr;
};

// Callbacks receive real API objects, not Luma's proxies.
struct Events
{
   // After Core tracked it. `hash` is the game's bytecode's: shaders are changed through variants, never here.
   void (*on_create_shader)(ID3D11Device* device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> bytecode, ID3D11DeviceChild* shader) = nullptr;

   // Resources, views and state objects. An on_create_* runs before Core and may edit the desc (Core sees the edit), an on_init_*
   // after Core with the effective object (Luma's mirror if Core replaced it while swapping, else the game's original)
   void (*on_create_buffer)(ID3D11Device* device, D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA*& initial_data) = nullptr;
   void (*on_init_buffer)(ID3D11Device* device, const D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Buffer* buffer) = nullptr;
   void (*on_create_texture_2d)(ID3D11Device* device, D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA*& initial_data) = nullptr;
   void (*on_init_texture_2d)(ID3D11Device* device, const D3D11_TEXTURE2D_DESC1& desc, const D3D11_SUBRESOURCE_DATA* initial_data, ID3D11Texture2D* texture) = nullptr;
   // Buffers and textures of every dimension
   void (*on_resource_destroyed)(ID3D11Device* device, const ID3D11Resource* resource) = nullptr;
   // A null desc is the game's null one
   void (*on_init_shader_resource_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_SHADER_RESOURCE_VIEW_DESC1* desc, ID3D11ShaderResourceView* view) = nullptr;
   void (*on_init_render_target_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_RENDER_TARGET_VIEW_DESC1* desc, ID3D11RenderTargetView* view) = nullptr;
   void (*on_init_unordered_access_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_UNORDERED_ACCESS_VIEW_DESC1* desc, ID3D11UnorderedAccessView* view) = nullptr;
   void (*on_init_depth_stencil_view)(ID3D11Device* device, ID3D11Resource* resource, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView* view) = nullptr;
   void (*on_view_destroyed)(ID3D11Device* device, const ID3D11View* view) = nullptr;
   // Before Core's sampler mirror: may edit the desc
   void (*on_create_sampler_state)(ID3D11Device* device, D3D11_SAMPLER_DESC& desc) = nullptr;
   // CreateBlendState is reported as a DESC1 with logic ops disabled
   void (*on_create_blend_state)(ID3D11Device* device, D3D11_BLEND_DESC1& desc) = nullptr;
   // The elements are the game's, gone after the callback: D3D11 can't query a layout's. A destroyed layout's address can come back.
   void (*on_init_input_layout)(ID3D11Device* device, std::span<const D3D11_INPUT_ELEMENT_DESC> elements, ID3D11InputLayout* layout) = nullptr;
   void (*on_input_layout_destroyed)(ID3D11Device* device, const ID3D11InputLayout* layout) = nullptr;

   // Render target binds, after Core swaps in mirrors (so the event sees the effective views): may edit the arrays (copies of the game's;
   // null when the game keeps the bound ones, D3D11_KEEP_*). True skips the bind.
   bool (*on_bind_render_targets)(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views, ID3D11DepthStencilView*& depth_stencil) = nullptr;
   bool (*on_bind_render_targets_and_unordered_access_views)(ID3D11DeviceContext* context, UINT count, ID3D11RenderTargetView** views,
      ID3D11DepthStencilView*& depth_stencil, UINT uav_start, UINT uav_count, ID3D11UnorderedAccessView** uavs, const UINT* initial_counts) = nullptr;
   // Observe-only state binds (after Core records them, except constant buffers, reported first)
   // Before Core records them. May edit the copies of the arrays; `first_constant` and `num_constants` are null for the non-1 functions
   // (and for a game's null ranges), copies of the game's for *SetConstantBuffers1
   void (*on_bind_constant_buffers)(ID3D11DeviceContext* context, ShaderStage stage, UINT start, UINT count, ID3D11Buffer** buffers, UINT* first_constant,
      UINT* num_constants) = nullptr;
   void (*on_bind_viewports)(ID3D11DeviceContext* context, UINT count, const D3D11_VIEWPORT* viewports) = nullptr;
   void (*on_bind_scissor_rects)(ID3D11DeviceContext* context, UINT count, const D3D11_RECT* rects) = nullptr;
   void (*on_bind_blend_state)(ID3D11DeviceContext* context, ID3D11BlendState* state, const FLOAT blend_factor[4], UINT sample_mask) = nullptr;
   void (*on_bind_depth_stencil_state)(ID3D11DeviceContext* context, ID3D11DepthStencilState* state, UINT stencil_ref) = nullptr;
   void (*on_bind_vertex_buffers)(ID3D11DeviceContext* context, UINT start, UINT count, ID3D11Buffer* const* buffers, const UINT* strides, const UINT* offsets) = nullptr;
   void (*on_bind_index_buffer)(ID3D11DeviceContext* context, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset) = nullptr;
   // After Core forgot what it recorded
   void (*on_clear_state)(ID3D11DeviceContext* context) = nullptr;

   // CPU writes, copies and clears (on_map and on_unmapped after the call). Copies, resolves and clears receive the effective
   // (mirror-resolved) resources/views while swapping, before Core issues its redirected call. True skips the call.
   void (*on_map)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE& mapped) = nullptr;
   bool (*on_unmap)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) = nullptr;
   // After the original returned (the mapped memory is gone)
   void (*on_unmapped)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource) = nullptr;
   // `copy_flags` is only set by UpdateSubresource1
   bool (*on_update_subresource)(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT subresource, const D3D11_BOX* box, const void* data,
      UINT row_pitch, UINT depth_pitch, UINT copy_flags) = nullptr;
   bool (*on_copy_resource)(ID3D11DeviceContext* context, ID3D11Resource* destination, ID3D11Resource* source) = nullptr;
   // A whole-subresource copy has no box, as the game passed it
   bool (*on_copy_subresource_region)(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, UINT x, UINT y, UINT z,
      ID3D11Resource* source, UINT source_subresource, const D3D11_BOX* box, UINT copy_flags) = nullptr;
   bool (*on_copy_structure_count)(ID3D11DeviceContext* context, ID3D11Buffer* destination, UINT destination_offset, ID3D11UnorderedAccessView* source) = nullptr;
   bool (*on_resolve_subresource)(ID3D11DeviceContext* context, ID3D11Resource* destination, UINT destination_subresource, ID3D11Resource* source,
      UINT source_subresource, DXGI_FORMAT format) = nullptr;
   bool (*on_clear_render_target_view)(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const FLOAT color[4]) = nullptr;
   bool (*on_clear_depth_stencil_view)(ID3D11DeviceContext* context, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil) = nullptr;
   // Not reported as a render target clear, even on a render target view
   bool (*on_clear_view)(ID3D11DeviceContext* context, ID3D11View* view, const FLOAT color[4], const D3D11_RECT* rects, UINT rect_count) = nullptr;

   // Draws and dispatches, before the game's call and before the variants' requests are bound (they're bound after the events, only when they all return None). A result can skip or replace the call. Their own calls aren't hooked or traced, so they restore what later draws would see. None while Luma is off.
   // on_variant_draw runs first, only for a call with a variant bound (`variant_stages`): the other events run only if it returns None.
   DrawResult (*on_variant_draw)(const Call& call) = nullptr;
   // By the hash of a shader bound on any stage (pixel first, then vertex, geometry, hull, domain, compute). One callback per hash, the
   // last one listed.
   std::vector<ShaderDraw> on_shader_draw;
   // For each call no on_shader_draw callback took
   DrawResult (*on_draw_or_dispatch)(const Call& call) = nullptr;
   // Before each draw while Luma is off, when none of the above run: puts back what a draw callback left bound for the next draws
   void (*on_draw_while_off)(ID3D11DeviceContext* context) = nullptr;

   void (*on_init_deferred_context)(ID3D11Device* device, ID3D11DeviceContext* context) = nullptr;
   void (*on_deferred_context_destroyed)(ID3D11Device* device, const ID3D11DeviceContext* context) = nullptr;
   // After Core's handling
   void (*on_finish_command_list)(ID3D11DeviceContext* context, BOOL restore, ID3D11CommandList* command_list) = nullptr;
   // Before Core's handling, so the game can run its own lists first. True skips the execution.
   bool (*on_execute_command_list)(ID3D11DeviceContext* context, ID3D11CommandList* command_list, BOOL restore) = nullptr;
};

} // namespace D3D11

namespace D3D12 {
enum class DrawFunction : uint8_t
{
   DrawInstanced,
   DrawIndexedInstanced,
   DispatchMesh,
   ExecuteIndirect, // Draws of a graphics pipeline
};

struct IndirectArguments
{
   ID3D12CommandSignature* signature = nullptr;
   UINT max_count = 0;
   ID3D12Resource* arguments = nullptr;
   UINT64 arguments_offset = 0;
   ID3D12Resource* count_buffer = nullptr;
   UINT64 count_offset = 0;
};

struct DrawCall
{
   DrawFunction function = DrawFunction::DrawInstanced;
   UINT vertex_or_index_count = 0;
   UINT instance_count = 0;
   UINT start_vertex_or_index = 0;
   INT base_vertex = 0;
   UINT start_instance = 0;
   std::array<UINT, 3> mesh_groups = {}; // DispatchMesh
   IndirectArguments indirect;
};

struct DispatchCall
{
   UINT x = 0;
   UINT y = 0;
   UINT z = 0;
   bool indirect_call = false; // ExecuteIndirect with a compute pipeline bound
   IndirectArguments indirect;
};

// A draw or a dispatch of the game, as its draw events get it. D3D12 bakes the shaders into a pipeline: `pipeline` is the game's
// (bound by the game, the variant runs in its place), null for a state object or one Luma didn't see created.
struct Call
{
   ID3D12Device* device = nullptr;
   ID3D12GraphicsCommandList* command_list = nullptr;
   DeviceData* device_data = nullptr;
   const DrawCall* draw = nullptr; // Null for a dispatch
   const DispatchCall* dispatch = nullptr; // Null for a draw
   ID3D12PipelineState* pipeline = nullptr;
   // The game's shader per stage (ShaderStage order), 0 where the pipeline has none
   std::array<uint32_t, Shaders::STAGE_COUNT> hashes = {};
   Shaders::StageSet variant_stages;
};

using DrawCallback = DrawResult (*)(const Call& call);

// Matches any listed hash; the hash array must outlive Luma.
struct ShaderDraw
{
   std::span<const uint32_t> hashes;
   DrawCallback callback = nullptr;
};

enum class CopyFunction : uint8_t
{
   CopyResource,
   CopyTextureRegion,
   CopyBufferRegion,
   ResolveSubresource,
};

// A copy of the game's with its function's arguments. The ones the function doesn't take are zero or null.
struct CopyCall
{
   CopyFunction function = CopyFunction::CopyResource;
   ID3D12Resource* destination = nullptr;
   ID3D12Resource* source = nullptr;
   const D3D12_TEXTURE_COPY_LOCATION* destination_location = nullptr; // CopyTextureRegion
   const D3D12_TEXTURE_COPY_LOCATION* source_location = nullptr;
   UINT x = 0;
   UINT y = 0;
   UINT z = 0;
   const D3D12_BOX* box = nullptr;
   UINT destination_subresource = 0; // ResolveSubresource
   UINT source_subresource = 0;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT64 destination_offset = 0; // CopyBufferRegion
   UINT64 source_offset = 0;
   UINT64 size = 0;
};

struct Events
{
   // Right after the shared on_present, for a game that submits work on the presenting queue
   void (*on_present)(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue) = nullptr;

   // Draws, dispatches and ExecuteIndirect on the game's command lists (bundles included), as D3D11's: before the game's call, the variants' requests bound after them when all return None. Their own list calls aren't hooked or traced. None while Luma is off.
   DrawResult (*on_variant_draw)(const Call& call) = nullptr;
   // By the hash of a shader of the bound pipeline (mesh and amplification after vertex)
   std::vector<ShaderDraw> on_shader_draw;
   DrawResult (*on_draw_or_dispatch)(const Call& call) = nullptr;

   // After the original Map succeeds, with the pointer it returned. Not for middleware's calls.
   void (*on_map)(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* read_range, void* data) = nullptr;
   // Before the original Unmap
   void (*on_unmap)(ID3D12Resource* resource, UINT subresource, const D3D12_RANGE* written_range) = nullptr;
   // Before Core's mirrors and pool handling. True skips the game's copy or resolve.
   bool (*on_copy)(ID3D12GraphicsCommandList* command_list, const CopyCall& call) = nullptr;
   // The game's barriers, before Core adds its own
   void (*on_resource_barrier)(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RESOURCE_BARRIER* barriers) = nullptr;
   // The game's root binds, before the call. `compute` is the compute root signature.
   void (*on_set_root_cbv)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) = nullptr;
   void (*on_set_root_srv)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) = nullptr;
   void (*on_set_root_uav)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) = nullptr;
   void (*on_set_root_constants)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, UINT count, const void* values, UINT offset) = nullptr;
   void (*on_set_root_descriptor_table)(ID3D12GraphicsCommandList* command_list, bool compute, UINT index, D3D12_GPU_DESCRIPTOR_HANDLE table) = nullptr;
   // The game's vertex buffer binds, before the call. Null `views` unbinds the range.
   void (*on_set_vertex_buffers)(ID3D12GraphicsCommandList* command_list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views) = nullptr;
   // The game's clears, before Core swaps in the mirror's view: `view` is the game's handle
   void (*on_clear_render_target_view)(ID3D12GraphicsCommandList* command_list, D3D12_CPU_DESCRIPTOR_HANDLE view, const FLOAT color[4]) = nullptr;
};

} // namespace D3D12

namespace Vulkan {
// The counts of an indirect draw aren't known: they are 0
struct DrawCall
{
   bool indexed = false;
   bool indirect = false;
   uint32_t vertex_or_index_count = 0;
   uint32_t instance_count = 0;
   uint32_t start_vertex_or_index = 0;
   int32_t base_vertex = 0;
   uint32_t start_instance = 0;
   std::array<uint32_t, 3> mesh_groups = {}; // A mesh shader's draw
   uint32_t draw_count = 1; // More for vkCmdDrawMultiEXT and vkCmdDrawMultiIndexedEXT, whose first draw the rest is of
};

struct DispatchCall
{
   uint32_t x = 0;
   uint32_t y = 0;
   uint32_t z = 0;
   bool indirect = false;
   std::array<uint32_t, 3> base = {}; // The first groups, of vkCmdDispatchBase
};

// The game's shader per stage (ShaderStage order), 0 where there is none
using ShaderHashes = std::array<uint32_t, Shaders::STAGE_COUNT>;

// A draw or a dispatch of the game, as its draw events get it. `pipeline` is the game's (its variant runs in its place). What the game bound
// is read from the command buffer: Resources::Database::FindBoundImage, FindBoundBuffer...
struct Call
{
   VkDevice device = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   DeviceData* device_data = nullptr;
   const DrawCall* draw = nullptr; // Null for a dispatch
   const DispatchCall* dispatch = nullptr; // Null for a draw
   VkPipeline pipeline = VK_NULL_HANDLE;
   ShaderHashes hashes = {};
   Shaders::StageSet variant_stages;
   // Of the game's, where only draws to its targets are allowed: Luma's passes (Draw::Vulkan) leave it on their own, and it's resumed before the
   // game's call. A callback that records other commands itself calls Draw::Vulkan::LeaveRenderPass first.
   bool in_render_pass = false;
   const std::function<void()>* original = nullptr; // Draw::RunOriginal
};

using DrawCallback = DrawResult (*)(const Call& call);

// Matches any listed hash; the hash array must outlive Luma.
struct ShaderDraw
{
   std::span<const uint32_t> hashes;
   DrawCallback callback = nullptr;
};

// A copy, blit or resolve of the game's, one of the first version as the second one's info
using CopyCall = std::variant<const VkCopyBufferInfo2*, const VkCopyImageInfo2*, const VkBlitImageInfo2*, const VkResolveImageInfo2*, const VkCopyBufferToImageInfo2*,
   const VkCopyImageToBufferInfo2*>;

// What a pass with dynamic rendering draws to, null for the ones it doesn't have
struct RenderingAttachments
{
   std::span<VkRenderingAttachmentInfo> colors;
   VkRenderingAttachmentInfo* depth = nullptr;
   VkRenderingAttachmentInfo* stencil = nullptr;
};

// The part of the blending that a command sets, the rest is empty: of the color attachments from `first` on, or their blend constants
struct DynamicBlend
{
   uint32_t first = 0;
   std::span<const VkBool32> enables;
   std::span<const VkColorBlendEquationEXT> equations;
   std::span<const VkColorComponentFlags> write_masks;
   std::span<const float> constants;
};

// The part of the depth and stencil state that a command sets, as DynamicBlend
struct DynamicDepthStencil
{
   struct StencilOps
   {
      VkStencilOp fail = VK_STENCIL_OP_KEEP;
      VkStencilOp pass = VK_STENCIL_OP_KEEP;
      VkStencilOp depth_fail = VK_STENCIL_OP_KEEP;
      VkCompareOp compare = VK_COMPARE_OP_NEVER;
   };

   std::optional<bool> depth_test;
   std::optional<bool> depth_write;
   std::optional<VkCompareOp> depth_compare;
   std::optional<bool> stencil_test;
   VkStencilFaceFlags faces = 0; // Those the following ones are of
   std::optional<StencilOps> stencil_ops;
   std::optional<uint32_t> stencil_compare_mask;
   std::optional<uint32_t> stencil_write_mask;
   std::optional<uint32_t> stencil_reference;
};

struct Events
{
   // Right after the shared events of the same name, with the swapchain. `info` is what the game asked for.
   void (*on_init_swapchain)(VkDevice device, const VkSwapchainCreateInfoKHR& info, VkSwapchainKHR swapchain) = nullptr;
   void (*on_destroy_swapchain)(VkDevice device, VkSwapchainKHR swapchain) = nullptr;
   // Right after the shared on_present, for a game that submits work on the presenting queue
   void (*on_present)(VkSwapchainKHR swapchain, VkQueue queue) = nullptr;

   // Draws and dispatches on the game's command buffers, as D3D12's: before the game's call. The callback's own commands aren't followed: Luma's
   // passes restore what the game bound. None while Luma is off.
   DrawResult (*on_variant_draw)(const Call& call) = nullptr;
   // By the hash of a shader of the bound pipeline (mesh and amplification after vertex)
   std::vector<ShaderDraw> on_shader_draw;
   DrawResult (*on_draw_or_dispatch)(const Call& call) = nullptr;
   // Before each of the game's draws while Luma is off, to put back what the module changed. Luma's passes don't run then.
   void (*on_draw_while_off)(VkCommandBuffer command_buffer) = nullptr;

   // The game's own calls, on the thread that makes them: several can at once, each with command buffers of its own. The handles and formats are the game's, before
   // Core's upgrades and mirrors. The callbacks' own calls aren't followed. What a call points to is only valid during the callback.
   // An image made again as the upgrades' settings changed (Resources::Upgrade::Vulkan::Live) is told as the game's next one: on_create_image, on_init_image and its views',
   // then its handles in the commands, which a callback's own commands need too. The one the game has isn't the image any more.

   // After the memory was mapped, with the pointer to `offset`. Not for middleware's calls. Many games keep it mapped: on_submit is then where what they wrote is complete.
   void (*on_map)(VkDevice device, VkDeviceMemory memory, VkDeviceSize offset, VkDeviceSize size, void* data) = nullptr;
   void (*on_unmap)(VkDevice device, VkDeviceMemory memory) = nullptr; // Before, as on_map
   void (*on_free_memory)(VkDevice device, VkDeviceMemory memory) = nullptr; // Before. It can still be mapped: there's no on_unmap then.
   // Before the submit, once per vkQueueSubmit
   void (*on_submit)(VkQueue queue, std::span<const VkCommandBuffer> command_buffers) = nullptr;

   // Before the command. True skips it.
   bool (*on_update_buffer)(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, std::span<const std::byte> data) = nullptr;
   bool (*on_copy)(VkCommandBuffer command_buffer, const CopyCall& call) = nullptr;
   // The ranges' aspects tell which of the value's members it is
   bool (*on_clear_image)(VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearValue& value, std::span<const VkImageSubresourceRange> ranges) = nullptr;
   // In a render pass
   bool (*on_clear_attachments)(VkCommandBuffer command_buffer, std::span<const VkClearAttachment> attachments, std::span<const VkClearRect> rects) = nullptr;
   bool (*on_execute_commands)(VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries) = nullptr;

   // Before the command
   // Pipeline barriers and waits for events, those of the first version as the second one's info. One without barriers has a memory barrier with its stages.
   void (*on_barrier)(VkCommandBuffer command_buffer, const VkDependencyInfo& info) = nullptr;
   // Sets of a descriptor pool. The three after it tell the other ways to bind. What a shader reads of any of them is found at its draw
   // (Resources::Database::Vulkan::FindBoundImage, FindBoundBuffer).
   void (*on_bind_descriptor_sets)(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, std::span<const VkDescriptorSet> sets,
      std::span<const uint32_t> dynamic_offsets) = nullptr;
   // The writes have no set of their own. A push with an update template is told as writes too.
   void (*on_push_descriptors)(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set,
      std::span<const VkWriteDescriptorSet> writes) = nullptr;
   void (*on_bind_descriptor_buffers)(VkCommandBuffer command_buffer, std::span<const VkDescriptorBufferBindingInfoEXT> buffers) = nullptr;
   // The sets from `first` on are at the offsets in the buffers bound with those indices
   void (*on_set_descriptor_buffer_offsets)(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, std::span<const uint32_t> buffers,
      std::span<const VkDeviceSize> offsets) = nullptr;
   // The samplers' heap or the resources'
   void (*on_bind_descriptor_heap)(VkCommandBuffer command_buffer, bool has_samplers, const VkBindHeapInfoEXT& info) = nullptr;
   // Pushed data (VK_EXT_descriptor_heap) has no layout and stages
   void (*on_push_constants)(VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, std::span<const std::byte> data) = nullptr;
   // No `sizes` and `strides` where the game gave none
   void (*on_bind_vertex_buffers)(VkCommandBuffer command_buffer, uint32_t first, std::span<const VkBuffer> buffers, std::span<const VkDeviceSize> offsets,
      std::span<const VkDeviceSize> sizes, std::span<const VkDeviceSize> strides) = nullptr;
   void (*on_bind_index_buffer)(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) = nullptr;
   // The whole vertex input of the pipelines that have it dynamic (VK_EXT_vertex_input_dynamic_state). The others' is in their create info.
   void (*on_set_vertex_input)(VkCommandBuffer command_buffer, std::span<const VkVertexInputBindingDescription2EXT> bindings,
      std::span<const VkVertexInputAttributeDescription2EXT> attributes) = nullptr;
   // May edit the rects, copies of the game's. Those a pipeline fixes are in its create info (on_create_graphics_pipeline).
   void (*on_set_viewports)(VkCommandBuffer command_buffer, uint32_t first, std::span<VkViewport> viewports) = nullptr;
   void (*on_set_scissors)(VkCommandBuffer command_buffer, uint32_t first, std::span<VkRect2D> scissors) = nullptr;
   // What the commands set of a pipeline's dynamic states. The others are in its create info too.
   void (*on_set_blend)(VkCommandBuffer command_buffer, const DynamicBlend& blend) = nullptr;
   void (*on_set_depth_stencil)(VkCommandBuffer command_buffer, const DynamicDepthStencil& depth_stencil) = nullptr;
   // The begin of a pass can't be skipped, its draws and its end follow. May edit the clear values, by attachment: the load ops and the targets belong to the pass and
   // the framebuffer.
   void (*on_begin_render_pass)(VkCommandBuffer command_buffer, const VkRenderPassBeginInfo& info, std::span<VkClearValue> clear_values) = nullptr;
   // May edit the attachments, copies of the game's that `info` has: the load ops, the clear values, and the views for others of the same format, samples and size. The parts of a
   // suspended pass need the same edit.
   void (*on_begin_rendering)(VkCommandBuffer command_buffer, const VkRenderingInfo& info, const RenderingAttachments& attachments) = nullptr;
   // After either kind ended, and what Core does then
   void (*on_end_pass)(VkCommandBuffer command_buffer) = nullptr;
   // After the recording began, before the game's first command: the callback can record. A secondary command buffer's `info` may continue a pass, which can't be left.
   void (*on_begin_command_buffer)(VkCommandBuffer command_buffer, const VkCommandBufferBeginInfo& info) = nullptr;
   // Before the recording ends: the callback can still record. The command buffer may be recorded again later, or be destroyed without a word.
   void (*on_end_command_buffer)(VkCommandBuffer command_buffer) = nullptr;

   // The code of each shader the game makes, for each stage it has an entry point for: of a module or a shader object after its creation, of a pipeline that has it in place of
   // a module before its. `hash` is the game's code's: shaders are changed through variants and Options::patching, never here. Binary shader objects have no code to
   // tell, and ray tracing shaders no stage.
   void (*on_create_shader)(VkDevice device, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code) = nullptr;
   // Before the creation, before Core's own changes: may edit `info`, which the game's replaces when the pipeline can't be created with it. What it points to is the game's: an
   // edit points to a copy in `arena`, which lives until the creation returned (the game may create many at once). `hashes` has the shaders of the libraries it's linked from
   // too. As Vulkan has it, the pointers of the state a library doesn't have, or a pipeline that is only linked, may be garbage.
   void (*on_create_graphics_pipeline)(VkDevice device, VkGraphicsPipelineCreateInfo& info, const ShaderHashes& hashes, Utils::Vulkan::Arena& arena) = nullptr;
   // After a creation that succeeded, with the info on_create_graphics_pipeline left. Libraries too, which are never bound. A driver may give pipelines created alike the
   // same handle: it's told, and destroyed, as often as it was created.
   void (*on_init_graphics_pipeline)(VkDevice device, const VkGraphicsPipelineCreateInfo& info, const ShaderHashes& hashes, VkPipeline pipeline) = nullptr;
   void (*on_init_compute_pipeline)(VkDevice device, const VkComputePipelineCreateInfo& info, uint32_t hash, VkPipeline pipeline) = nullptr;
   void (*on_destroy_pipeline)(VkDevice device, VkPipeline pipeline) = nullptr; // Before. Ray tracing pipelines too, whose creation isn't told.
   // One stage without a pipeline (VK_EXT_shader_object): all its state is dynamic. `hash` is 0 for a binary.
   void (*on_init_shader_object)(VkDevice device, const VkShaderCreateInfoEXT& info, uint32_t hash, VkShaderEXT shader) = nullptr;
   void (*on_destroy_shader_object)(VkDevice device, VkShaderEXT shader) = nullptr;

   // Before the creation, before Core's own changes: may edit `info`, which the game's info replaces when the image can't be created with it. The same edit must be made each time:
   // it's also asked for when the game asks for an image's memory requirements ahead of it.
   void (*on_create_image)(VkDevice device, VkImageCreateInfo& info) = nullptr;
   // After a creation that succeeded, with the info on_create_image left
   void (*on_init_image)(VkDevice device, const VkImageCreateInfo& info, VkImage image) = nullptr;
   void (*on_destroy_image)(VkDevice device, VkImage image) = nullptr; // Before, as the other destructions
   void (*on_init_image_view)(VkDevice device, const VkImageViewCreateInfo& info, VkImageView view) = nullptr;
   void (*on_destroy_image_view)(VkDevice device, VkImageView view) = nullptr;
   // Before the creation, as on_create_image: may edit `info`, the same way each time. It's also asked for when the game asks for a buffer's memory requirements ahead of it.
   void (*on_create_buffer)(VkDevice device, VkBufferCreateInfo& info) = nullptr;
   // After a creation that succeeded, with the info on_create_buffer left
   void (*on_init_buffer)(VkDevice device, const VkBufferCreateInfo& info, VkBuffer buffer) = nullptr;
   void (*on_bind_buffer_memory)(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset) = nullptr; // After it succeeded
   void (*on_destroy_buffer)(VkDevice device, VkBuffer buffer) = nullptr;
   // Before the creation, may edit `info`. Descriptor heaps' samplers too, which are never created.
   void (*on_create_sampler)(VkDevice device, VkSamplerCreateInfo& info) = nullptr;
};
} // namespace Vulkan

// Each call replaces the events of the same type set before
void SetEvents(const Events& events);
void SetEvents(const D3D11::Events& events);
void SetEvents(const D3D12::Events& events);
void SetEvents(const Vulkan::Events& events);
} // namespace Game
} // namespace Luma

// "name"_h, how Luma's resources and shaders are named in the calls below
#include "Utils/Hash.hpp"

namespace Luma {
namespace Game {
struct Link
{
   std::string_view label;
   std::string_view url;
};

// How far the mod is, shown in About. Publishing builds warn about the last two at start.
enum class DevelopmentState : uint8_t
{
   Finished,
   Playable,
   WorkInProgress,
   NonFunctional,
};

constexpr std::string_view GetName(DevelopmentState state)
{
   switch (state)
   {
   case DevelopmentState::Finished: return "Finished";
   case DevelopmentState::Playable: return "Playable";
   case DevelopmentState::WorkInProgress: return "Work in Progress";
   case DevelopmentState::NonFunctional: return "Non Functional";
   }
   return "?";
}

struct Info
{
   // Shown in the overlay's footer. Must outlive Luma (string literals, static arrays).
   std::string_view name;
   std::string_view version;
   // What the mod does and who made it, at the top of the About section
   std::string_view description;
   std::span<const std::string_view> credits;
   std::span<const Link> links;
   DevelopmentState state = DevelopmentState::Finished;
};

// For a game that defines `struct Luma::Game::GameDeviceData`. Created with each device before Core's objects, destroyed after
// on_destroy_device.
struct GameDeviceDataType
{
   GameDeviceData* (*create)() = nullptr;
   void (*destroy)(GameDeviceData* data) = nullptr;

   // A template, so it's compiled where the game's definition is visible
   template <typename T>
      requires std::same_as<T, GameDeviceData>
   static GameDeviceDataType Of()
   {
      return {[]() -> GameDeviceData* { return new T(); }, [](GameDeviceData* data) { delete static_cast<T*>(data); }};
   }
};

// Fixed for the process: anything changed at runtime is a setting instead
struct Options
{
   // The LumaData writer runs at every draw with a Luma shader; LumaData uploads only when its bytes changed
   Resources::LumaCBuffers::Options cbuffers;
   // The bound-state cache's groups
   Draw::Options draw;
   // Where Luma's own bindings go (D3D12's register space), and its D3D12 static samplers
   Resources::Bindings::Options bindings;
   // The .dds files of the Textures folders, as Resources::Database entries
   Resources::Textures::Options textures;
   // Register Core SMAA shaders and LUTs. D3D12 uses Luma's static clamp samplers.
   bool smaa = false;
   // Register the Core XeGTAO and GTVBAO passes. Scratch textures are created on the first Draw.
   bool xegtao = false;
   // Register Core bloom shaders. Allocate the pyramid on first use.
   bool bloom = false;
   // The game's anisotropic samplers get Luma's mirrors (16x, SR's LOD bias)
   Resources::Samplers::Options samplers;
   // Indirect mirror propagation across copies, draws and shader-hash seeds
   Resources::Chains::Options chains;
   // Resolution scaling for mirrors, viewports, scissors and copies
   Resources::Scaling::Options scaling;
   // D3D12 committed buffer pooling and time-budgeted deferred destruction (opt-in)
   Resources::Pool::Options resource_pool;
   // The game's own bytecode patches (recipes are files in the Recipes folder)
   Shaders::Patching::Options patching;
   // How Luma presents: Mirror (the game draws to Luma's buffers) or in place, the HDR output mode, borderless
   Display::Swapchain::Options swapchain;
   // Default display composition pipeline space and gamma/gamut/UI parameters (written to LumaSettings.DisplayComposition)
   Display::Composition::Options composition;
   Effects::SR::Options sr;
   // Luma's own Frame Generation (DLSS-G, XeSS-FG, FSR FG); reads the Scene inputs SR reads, optional HUDless
   Effects::FG::Options fg;
   // NVIDIA Reflex, or Luma's frame pacer on other GPUs, on by default
   Effects::LowLatency::Options low_latency;
   // Compatibility with SR and FG that ship with the game (Direct NGX, Streamline, native FSR, native XeSS / XeSS-FG)
   Compatibility::Options compatibility;
   GameDeviceDataType device_data;
   // The default of the Luma.System.SilentAsserts setting
   Notifications::Options notifications;
   // What Luma adds to the game's Vulkan instance and device
   Hooks::Vulkan::RequirementOptions vulkan;
   // Only these APIs are hooked: a device or swapchain of another is left to the game
   ApiSet supported_apis = {Api::D3D11, Api::D3D12};
};

// Implemented by the game. Under the loader lock: declarations only (no dll loads, threads or API objects).
void Init();

void SetInfo(const Info& info);

// Once, in Init. A second call is ignored.
void SetOptions(const Options& options);
} // namespace Game
} // namespace Luma
