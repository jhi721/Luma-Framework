#include "ObjectMotion.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

#include "Draw/D3D12/D3D12Draw.hpp"
#include "Draw/D3D12/D3D12ResourcePasses.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"

#include "MotionVectorShaders.h"
#include "Passes.hpp"

using namespace Luma;
using Passes::Retain;

namespace ObjectMotion {
namespace {
namespace PipelineDB = Shaders::Database::D3D12;

// A cache holds this many vertices of the largest stride. A slot's base is in vertices of its pair's stride (the shader multiplies). The
// first 16 bytes are the trash slot that vertices outside their object's slot read and write.
constexpr uint64_t CACHE_VERTICES = 1u << 21;
constexpr uint32_t MAX_VERTEX_STRIDE = 4 * sizeof(float);
constexpr uint64_t CACHE_BYTES = CACHE_VERTICES * MAX_VERTEX_STRIDE;
constexpr uint32_t MAX_SLOT_VERTICES = 65536; // 16 bit indices

// cb12 holds the transposed projection: P._31 and P._32 (which the jitter moves) are the z of its rows 0 and 1. Then the transposed view and
// view projection (the trees' shader reads it), and c_location.
constexpr size_t PROJECTION_31 = 2;
constexpr size_t PROJECTION_32 = 6;
constexpr size_t VIEW = 4 * 4;
constexpr size_t VIEW_PROJECTION = 8 * 4;
constexpr size_t LOCATION = 30 * 4;
constexpr size_t FRAME_ROW = OldEngine::CAMERA_CONSTANTS; // The jitter and gate, then the location's move
constexpr size_t PREVIOUS_WORLD = 33 * 4;
static_assert(FRAME_ROW == 31 * 4 && PREVIOUS_WORLD == FRAME_ROW + 8);

// ---- The shaders ----

// The Yakuza 0 hash of each shader of a pair: its DXIL is the same, so the patched code serves both games
constexpr std::pair<uint32_t, uint32_t> YAKUZA_0_HASHES[] = {
   {0x026FFF36, 0x47138318}, // vs_normal_skin_n
   {0x6A6B42A3, 0x3A99DC0C}, // vs_depth_skin_pt
   {0x6AE49DE2, 0x3CD0C1DD}, // vs_normal_skin_n_pt
   {0xC3E471F7, 0xA0E3F3F0}, // vs_normal_skin_pt
   {0xD5A379DD, 0x68467638}, // vs_depth_skin
   {0xDBB9339C, 0x4AB4EC35}, // vs_normal_skin
   {0xEEFE68EE, 0x07B594F4}, // vs_normal_skin_n_wk
   {0x0ED40764, 0xC20DFEC0}, // vs_normal_rigid_pt
   {0x277CAA28, 0xC2901A99}, // vs_normal_rigid
   {0x74E0172A, 0x09ADA7A6}, // vs_depth_rigid_tree_2d
   {0x3042199D, 0x290B6E5D}, // ps_normal
   {0x67460504, 0x5DF51494}, // ps_normal_mask_pt
   {0x8146B106, 0xFAE558D6}, // ps_normal_mask_n
   {0x898DF083, 0xEE07C817}, // ps_normal_mask_n_wk
   {0xB805419B, 0x36BFA986}, // ps_normal_mask_n_pt
   {0xBF3BF1B6, 0x1E39845F}, // ps_depth_pt
   {0xC7813028, 0xD361D930}, // ps_normal_mask
   {0xED7A1AD9, 0x3102893E}, // ps_depth
   {0x4FA302B9, 0xAD541A31}, // ps_normal_pt
   {0x4F16A152, 0xB61B8C83}, // ps_normal_tree
};

struct HashedPair
{
   uint32_t vertex_shader = 0;
   uint32_t pixel_shader = 0;
   Pair pair;
};

constexpr size_t PAIR_COUNT = std::size(MotionVectorShaders::PAIRS);
// Under Yakuza Kiwami's hashes, then the same under Yakuza 0's
constexpr auto PAIRS = [] {
   const auto to_yakuza_0 = [](uint32_t hash) {
      const auto found = std::ranges::find(YAKUZA_0_HASHES, hash, &std::pair<uint32_t, uint32_t>::first);
      if (found == std::end(YAKUZA_0_HASHES))
         throw "A motion vector shader without a Yakuza 0 hash"; // Fails the compilation
      return found->second;
   };
   std::array<HashedPair, PAIR_COUNT * 2> pairs = {};
   for (size_t i = 0; i < PAIR_COUNT; i++)
   {
      const MotionVectorShaders::Pair& source = MotionVectorShaders::PAIRS[i];
      const Pair pair = {.vertex_shader = source.vertex_shader_code,
         .pixel_shader = source.pixel_shader_code,
         .rigid = source.kind == MotionVectorShaders::Kind::RIGID_MATRIX,
         .cache_stride = uint32_t((source.kind == MotionVectorShaders::Kind::TREE_CACHE ? 4 : 3) * sizeof(float))};
      pairs[i] = {source.vertex_shader_hash, source.pixel_shader_hash, pair};
      pairs[PAIR_COUNT + i] = {to_yakuza_0(source.vertex_shader_hash), to_yakuza_0(source.pixel_shader_hash), pair};
   }
   return pairs;
}();

constexpr auto PIXEL_SHADERS = [] {
   std::array<uint32_t, PAIRS.size()> hashes = {};
   std::ranges::transform(PAIRS, hashes.begin(), &HashedPair::pixel_shader);
   return hashes;
}();

// ---- The pipelines ----

// The patched pipelines of a game's one, attached to it
struct PipelineVariants
{
   struct Variant
   {
      DXGI_FORMAT target_format = DXGI_FORMAT_UNKNOWN;
      ComPtr<ID3D12PipelineState> pipeline; // Null: refused
   };

   std::mutex mutex;
   std::vector<Variant> variants;
};

template <typename Visitor>
bool VisitSubobjects(std::vector<std::byte>& stream, Visitor&& visit)
{
   for (size_t offset = 0; offset + sizeof(D3D12_PIPELINE_STATE_SUBOBJECT_TYPE) <= stream.size();)
   {
      D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type;
      std::memcpy(&type, stream.data() + offset, sizeof(type));
      const auto layout = PipelineDB::GetSubobjectLayout(type);
      if (!layout)
         return false;
      visit(type, stream.data() + offset + layout->value_offset);
      offset += layout->size;
   }
   return true;
}

// The game's pipeline with the pair's shaders and the motion vectors as a second target. Null for one that doesn't write depth into one
// color target (a test-only redraw with the same shaders must not write motion).
ComPtr<ID3D12PipelineState> CreateVariant(ID3D12Device* device, const PipelineDB::Pipeline& pipeline, const Pair& pair, DXGI_FORMAT target_format)
{
   if (!pipeline.desc || pipeline.desc->kind == PipelineDB::PipelineKind::Compute)
      return nullptr;
   const std::optional<PipelineDB::GraphicsState> state = PipelineDB::GetGraphicsState(*pipeline.desc);
   if (!state || state->targets.NumRenderTargets != 1 || !state->depth_stencil.DepthEnable || state->depth_stencil.DepthWriteMask != D3D12_DEPTH_WRITE_MASK_ALL)
      return nullptr;

   D3D12_BLEND_DESC blend = state->blend;
   blend.IndependentBlendEnable = TRUE;
   blend.RenderTarget[1] = Passes::OPAQUE_BLEND;
   D3D12_RT_FORMAT_ARRAY targets = state->targets;
   targets.RTFormats[0] = target_format;
   targets.RTFormats[1] = FORMAT;
   targets.NumRenderTargets = 2;

   std::vector<std::byte> bytes = pipeline.desc->bytes;
   for (const auto& [stage, code] : {std::pair{ShaderStage::Vertex, pair.vertex_shader}, std::pair{ShaderStage::Pixel, pair.pixel_shader}})
   {
      const size_t offset = pipeline.desc->stages[size_t(stage)];
      if (offset == SIZE_MAX)
         return nullptr;
      const D3D12_SHADER_BYTECODE bytecode = {code.data(), code.size()};
      std::memcpy(bytes.data() + offset, &bytecode, sizeof(bytecode));
   }

   Hooks::Scope::Guard scope;
   ComPtr<ID3D12PipelineState> variant;
   HRESULT result = E_FAIL;
   if (pipeline.desc->kind == PipelineDB::PipelineKind::Graphics)
   {
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc;
      std::memcpy(&desc, bytes.data(), sizeof(desc));
      desc.BlendState = blend;
      std::ranges::copy(targets.RTFormats, desc.RTVFormats);
      desc.NumRenderTargets = targets.NumRenderTargets;
      desc.CachedPSO = {};
      result = device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&variant));
   }
   else
   {
      // Without a blend subobject both targets have the default blend, which is opaque
      const bool visited = VisitSubobjects(bytes, [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, std::byte* value) {
         constexpr D3D12_CACHED_PIPELINE_STATE NO_CACHE = {};
         if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND)
            std::memcpy(value, &blend, sizeof(blend));
         else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS)
            std::memcpy(value, &targets, sizeof(targets));
         else if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CACHED_PSO)
            std::memcpy(value, &NO_CACHE, sizeof(NO_CACHE));
      });
      ComPtr<ID3D12Device2> device2;
      const D3D12_PIPELINE_STATE_STREAM_DESC desc = {bytes.size(), bytes.data()};
      if (visited && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device2))))
         result = device2->CreatePipelineState(&desc, IID_PPV_ARGS(&variant));
   }
   if (FAILED(result))
   {
      Log::Warning("Object motion: the device refused a patched pipeline ({:#010x}), its objects keep the camera's motion", uint32_t(result));
      return nullptr;
   }
   variant->SetName(L"Luma object motion");
   return variant;
}

ComPtr<ID3D12PipelineState> GetVariant(const Game::D3D12::Call& call, const PipelineDB::Pipeline& pipeline, const Pair& pair, DXGI_FORMAT target_format)
{
   PipelineVariants* const variants = Hooks::Lifetime::GetOrCreateStateCached<PipelineVariants>(call.pipeline);
   if (!variants)
      return nullptr;
   std::scoped_lock lock(variants->mutex);
   const auto found = std::ranges::find(variants->variants, target_format, &PipelineVariants::Variant::target_format);
   if (found != variants->variants.end())
      return found->pipeline;
   return variants->variants.emplace_back(target_format, CreateVariant(call.device, pipeline, pair, target_format)).pipeline;
}

// The vertex slots the input layout reads per vertex. The engine rebinds slot 0 alone, so slot 1 can still hold the instance stream of an
// earlier instanced draw.
uint32_t GetVertexSlots(const PipelineDB::DescCopy& desc)
{
   D3D12_INPUT_LAYOUT_DESC layout = {};
   if (desc.kind == PipelineDB::PipelineKind::Graphics)
      std::memcpy(&layout, desc.bytes.data() + offsetof(D3D12_GRAPHICS_PIPELINE_STATE_DESC, InputLayout), sizeof(layout));
   else
   {
      std::vector<std::byte> bytes = desc.bytes;
      VisitSubobjects(bytes, [&](D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type, const std::byte* value) {
         if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT)
            std::memcpy(&layout, value, sizeof(layout));
      });
   }
   uint32_t slots = 0;
   for (const D3D12_INPUT_ELEMENT_DESC& element : std::span(layout.pInputElementDescs, layout.NumElements))
   {
      if (element.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA)
         slots |= 1u << element.InputSlot;
   }
   return slots;
}

// ---- The lists ----

struct VertexBuffers
{
   std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> views = {};
};

// The vertices an object's streams hold, at most: the buffer is the asset's, and they're the first ones of the asset
uint32_t GetVertexCount(const VertexBuffers& buffers, uint32_t slots)
{
   uint32_t count = MAX_SLOT_VERTICES;
   for (; slots; slots &= slots - 1)
   {
      const D3D12_VERTEX_BUFFER_VIEW& view = buffers.views[std::countr_zero(slots)];
      if (view.BufferLocation == 0 || view.StrideInBytes == 0)
         continue;
      const auto buffer = Resources::Descriptors::D3D12::FindBuffer(view.BufferLocation);
      const uint64_t size = buffer ? buffer->address + buffer->desc.Width - view.BufferLocation : view.SizeInBytes;
      count = uint32_t(std::min<uint64_t>(count, size / view.StrideInBytes));
   }
   return count;
}

// ---- The camera constants' memory ----

struct UploadPage
{
   ComPtr<ID3D12Resource> buffer;
   std::byte* memory = nullptr;
   D3D12_GPU_VIRTUAL_ADDRESS address = 0;
};

constexpr uint64_t UPLOAD_PAGE_BYTES = 64 * 1024;
constexpr uint64_t UPLOAD_BYTES = (sizeof(CameraConstants) + D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1) & ~uint64_t(D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT - 1);

// A device's. A page is free again when only the pool holds it: a list writes into its current one, and keeps the ones it recorded with
// until it has executed.
struct UploadPool
{
   std::mutex mutex;
   std::vector<UploadPage> pages;
};

struct ListUploads
{
   UploadPage page;
   uint64_t used = UPLOAD_PAGE_BYTES;
};

UploadPage AcquirePage(ID3D12Device* device)
{
   UploadPool* const pool = Hooks::Lifetime::GetOrCreateStateCached<UploadPool>(device);
   if (!pool)
      return {};
   std::scoped_lock lock(pool->mutex);
   for (const UploadPage& page : pool->pages)
   {
      page.buffer->AddRef();
      if (page.buffer->Release() == 1)
         return page;
   }
   Hooks::Scope::Guard scope;
   UploadPage page;
   constexpr D3D12_HEAP_PROPERTIES HEAP = {D3D12_HEAP_TYPE_UPLOAD};
   constexpr D3D12_RESOURCE_DESC DESC = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = UPLOAD_PAGE_BYTES, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   constexpr D3D12_RANGE NO_READ = {};
   if (FAILED(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &DESC, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&page.buffer))) ||
      FAILED(page.buffer->Map(0, &NO_READ, reinterpret_cast<void**>(&page.memory))))
      return {};
   page.buffer->SetName(L"Luma object motion constants");
   page.address = page.buffer->GetGPUVirtualAddress();
   return pool->pages.emplace_back(std::move(page));
}

struct Upload
{
   std::byte* memory = nullptr;
   D3D12_GPU_VIRTUAL_ADDRESS address = 0;
};

// Null without memory
Upload AllocateUpload(const Game::D3D12::Call& call)
{
   ListUploads* const uploads = Hooks::Lifetime::GetOrCreateStateCached<ListUploads>(call.command_list);
   if (!uploads)
      return {};
   if (uploads->used + UPLOAD_BYTES > UPLOAD_PAGE_BYTES)
   {
      uploads->page = AcquirePage(call.device);
      uploads->used = uploads->page.memory ? 0 : UPLOAD_PAGE_BYTES;
   }
   if (!uploads->page.memory || !Retain(call.command_list, uploads->page.buffer.Get()))
      return {};
   const uint64_t offset = std::exchange(uploads->used, uploads->used + UPLOAD_BYTES);
   return {uploads->page.memory + offset, uploads->page.address + offset};
}

float GetDistanceSquared(float x, float y, float z)
{
   return x * x + y * y + z * z;
}

thread_local Run object_run;
} // namespace

const Pair* FindPair(uint32_t vertex_shader, uint32_t pixel_shader)
{
   const auto get_key = [](uint32_t vertex, uint32_t pixel) { return uint64_t(vertex) << 32 | pixel; };
   static const auto PAIRS_BY_HASHES = [&] {
      std::unordered_map<uint64_t, const Pair*> pairs;
      for (const HashedPair& pair : PAIRS)
         pairs.emplace(get_key(pair.vertex_shader, pair.pixel_shader), &pair.pair);
      return pairs;
   }();
   const auto found = PAIRS_BY_HASHES.find(get_key(vertex_shader, pixel_shader));
   return found != PAIRS_BY_HASHES.end() ? found->second : nullptr;
}

std::span<const uint32_t> GetPixelShaders()
{
   return PIXEL_SHADERS;
}

void OnSetVertexBuffers(ID3D12GraphicsCommandList* command_list, UINT start, UINT count, const D3D12_VERTEX_BUFFER_VIEW* views)
{
   VertexBuffers* const buffers = Hooks::Lifetime::GetOrCreateStateCached<VertexBuffers>(command_list);
   if (!buffers || start >= buffers->views.size())
      return;
   count = std::min<UINT>(count, UINT(buffers->views.size()) - start);
   if (views)
      std::copy_n(views, count, buffers->views.begin() + start);
   else
      std::fill_n(buffers->views.begin() + start, count, D3D12_VERTEX_BUFFER_VIEW{});
}

bool State::Draw(const Game::D3D12::Call& call, const DrawInputs& inputs)
{
   const Pair& pair = *inputs.pair;
   const Game::D3D12::DrawCall& draw = *call.draw;
   const auto refuse = [](Count reason) {
      AddCount(reason);
      return false;
   };
   if (!inputs.world)
      return refuse(Count::RefusedNoMirror);
   if (call.command_list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return refuse(Count::RefusedBundle);
   if (draw.function != Game::D3D12::DrawFunction::DrawIndexedInstanced)
      return refuse(Count::RefusedNotIndexed);
   if (draw.instance_count != 1)
      return refuse(Count::RefusedInstanced);
   if (inputs.target_count != 1 || !inputs.target.ptr || inputs.target_format == DXGI_FORMAT_UNKNOWN)
      return refuse(Count::RefusedTargets);
   if (!inputs.depth.ptr)
      return refuse(Count::RefusedOtherDepth);
   if (!inputs.motion)
      return refuse(Count::RefusedNoTexture);
   // The caches are indexed by SV_VertexID, which doesn't have the base vertex: parts of one vertex buffer with other bases would share
   // entries. Every captured character draw has 0.
   if (!pair.rigid && draw.base_vertex != 0)
      return refuse(Count::RefusedBaseVertex);
   const VertexBuffers* const buffers = Hooks::Lifetime::GetOrCreateStateCached<VertexBuffers>(call.command_list);
   const D3D12_GPU_VIRTUAL_ADDRESS vertex_buffer = buffers ? buffers->views[0].BufferLocation : 0;
   if (!vertex_buffer)
      return refuse(Count::RefusedNoVertexBuffer);
   const PipelineDB::Pipeline* const tracked = call.pipeline ? Shaders::Variants::D3D12::GetBoundPipeline(call.command_list).tracked : nullptr;
   const std::optional<uint32_t> root = tracked && tracked->root_layout ? PipelineDB::GetGameParameter(*tracked->root_layout) : std::nullopt;
   if (!root)
      return refuse(Count::RefusedNoRoot);
   const ComPtr<ID3D12PipelineState> variant = GetVariant(call, *tracked, pair, inputs.target_format);
   if (!variant)
      return refuse(Count::RefusedNoVariant);

   // Before the run records the part as drawn: a part refused after that would leave its cache entries as they were, while the next frame
   // reads them as this one's
   const Upload upload = AllocateUpload(call);
   if (!upload.memory || !Retain(call.command_list, variant.Get()) || !Retain(call.command_list, inputs.motion))
      return refuse(Count::RefusedNoBuffers);

   // A rigid part draws alone. The parts of a skinned object come one after the other on this list, their first indices rising.
   Run rigid_run;
   Run& run = pair.rigid ? rigid_run : object_run;
   if (pair.rigid)
   {
      if (!StartRigidDraw(run, call.device, inputs))
         return refuse(Count::RefusedNoBuffers);
   }
   else if (run.command_list == call.command_list && run.frame == inputs.frame && run.vertex_buffer == vertex_buffer && draw.start_vertex_or_index > run.last_first_index)
   {
      run.last_first_index = draw.start_vertex_or_index;
      AddPart(run, draw.start_vertex_or_index);
   }
   else if (!StartRun(run, call, inputs, vertex_buffer, GetVertexCount(*buffers, GetVertexSlots(*tracked->desc))))
      return refuse(Count::RefusedNoBuffers);
   if (!Retain(call.command_list, run.write_cache) || !Retain(call.command_list, run.read_cache))
      return refuse(Count::RefusedNoBuffers);
   std::memcpy(upload.memory, run.camera_constants.data(), sizeof(run.camera_constants));

   // A part the object didn't draw last frame (culled, another LOD) has no positions of last frame in the slot, only older ones, maybe
   // another object's: it keeps the camera motion
   std::array<uint32_t, 4> draw_constants = run.draw_constants;
   if (!std::ranges::binary_search(run.previous_parts, draw.start_vertex_or_index))
      draw_constants[3] = 0;

   Hooks::Scope::Guard scope;
   ID3D12GraphicsCommandList* const list = call.command_list;
   const D3D12_CPU_DESCRIPTOR_HANDLE targets[] = {inputs.target, inputs.motion_target};
   list->OMSetRenderTargets(UINT(std::size(targets)), targets, FALSE, &inputs.depth);
   list->SetPipelineState(variant.Get());
   list->SetGraphicsRootConstantBufferView(*root, upload.address);
   list->SetGraphicsRoot32BitConstants(*root + 1, UINT(draw_constants.size()), draw_constants.data(), 0);
   list->SetGraphicsRootUnorderedAccessView(*root + 2, run.write_cache->GetGPUVirtualAddress());
   list->SetGraphicsRootShaderResourceView(*root + 3, run.read_cache->GetGPUVirtualAddress());
   list->DrawIndexedInstanced(draw.vertex_or_index_count, 1, draw.start_vertex_or_index, draw.base_vertex, draw.start_instance);
   Shaders::Variants::D3D12::RestorePipeline(list);
   list->OMSetRenderTargets(1, &inputs.target, FALSE, &inputs.depth);
   AddCount(Count::Patched);
   return true;
}

RigidMotion State::MatchRigid(const Game::D3D12::Call& call, const World& world, uint64_t new_frame, World& previous_world)
{
   const VertexBuffers* const buffers = Hooks::Lifetime::GetOrCreateStateCached<VertexBuffers>(call.command_list);
   const RigidPart part = {buffers ? buffers->views[0].BufferLocation : 0, call.draw->start_vertex_or_index};
   std::scoped_lock lock(rigid_mutex);
   if (rigid_frame != new_frame)
   {
      if (rigid_frame != UINT64_MAX && rigid_frame + 1 == new_frame)
      {
         previous_rigid_draws.swap(rigid_draws);
         // The parts still drawn keep their allocations (thousands a frame)
         std::erase_if(rigid_draws, [](auto& entry) {
            const bool unused = entry.second.empty();
            entry.second.clear();
            return unused;
         });
      }
      else
      {
         previous_rigid_draws.clear();
         rigid_draws.clear();
      }
      rigid_frame = new_frame;
   }

   // An unchanged draw is looked for first, so a moving copy of an asset doesn't take a static copy's draw
   RigidMotion motion = RigidMotion::New;
   RigidDraw* match = nullptr;
   if (const auto found = previous_rigid_draws.find(part); found != previous_rigid_draws.end())
   {
      float nearest = RigidMatchDistance * RigidMatchDistance;
      for (RigidDraw& candidate : found->second)
      {
         if (candidate.claimed)
            continue;
         if (candidate.world == world)
         {
            motion = RigidMotion::Static;
            match = &candidate;
            break;
         }
         const float distance = GetDistanceSquared(candidate.world[3] - world[3], candidate.world[7] - world[7], candidate.world[11] - world[11]);
         if (distance <= nearest)
         {
            nearest = distance;
            motion = RigidMotion::Moving;
            match = &candidate;
         }
      }
   }
   if (match)
   {
      match->claimed = true;
      previous_world = match->world;
   }
   rigid_draws[part].push_back({.world = world});
   switch (motion)
   {
   case RigidMotion::Static: AddCount(Count::RigidStatic); break;
   case RigidMotion::Moving: AddCount(Count::RigidMoving); break;
   case RigidMotion::New: AddCount(Count::RigidNew); break;
   }
   return motion;
}

void State::Release()
{
   std::scoped_lock lock(mutex, rigid_mutex);
   caches = {};
   caches_failed = false;
   frame = UINT64_MAX;
   previous_objects.clear();
   objects.clear();
   rigid_frame = UINT64_MAX;
   previous_rigid_draws.clear();
   rigid_draws.clear();
}

bool State::BeginFrame(ID3D12Device* device, uint64_t new_frame)
{
   const float* const constants = OldEngine::GetCameraConstants();
   if (!constants || caches_failed)
      return false;
   const bool fresh_caches = !caches[0];
   if (fresh_caches)
   {
      Hooks::Scope::Guard scope;
      constexpr D3D12_HEAP_PROPERTIES HEAP = {D3D12_HEAP_TYPE_DEFAULT};
      constexpr D3D12_RESOURCE_DESC DESC = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = CACHE_BYTES, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      for (ComPtr<ID3D12Resource>& cache : caches)
      {
         if (FAILED(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &DESC, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&cache))))
         {
            caches = {};
            caches_failed = true;
            Log::Error("Object motion: the device refused the position caches, so objects keep the camera's motion");
            return false;
         }
         cache->SetName(L"Luma position cache");
      }
   }

   Camera current;
   std::copy_n(constants, current.constants.size(), current.constants.data());
   const OldEngine::CameraFrame camera_frame = OldEngine::GetCameraFrame();
   if (camera_frame.motion_active)
      current.jitter_ndc = camera_frame.jitter_ndc;

   const bool has_previous = !fresh_caches && frame != UINT64_MAX && frame + 1 == new_frame;
   frame = new_frame;
   if (has_previous)
      previous_objects.swap(objects);
   else
      previous_objects.clear();
   objects.clear();
   next_byte = MAX_VERTEX_STRIDE;

   // Last frame's camera with its jitter taken out. Without a last frame, this one (no motion).
   const Camera& previous = has_previous ? camera : current;
   std::ranges::copy(previous.constants, camera_constants.begin());
   camera_constants[PROJECTION_31] += previous.jitter_ndc.x;
   camera_constants[PROJECTION_32] += previous.jitter_ndc.y;
   // The view projection's rows 0 and 1 got it through the projection's _31 and _32 times the view's row 2
   for (size_t i = 0; i < 4; i++)
   {
      camera_constants[VIEW_PROJECTION + i] += previous.jitter_ndc.x * previous.constants[VIEW + 2 * 4 + i];
      camera_constants[VIEW_PROJECTION + 4 + i] += previous.jitter_ndc.y * previous.constants[VIEW + 2 * 4 + i];
   }
   camera_constants[FRAME_ROW + 0] = current.jitter_ndc.x;
   camera_constants[FRAME_ROW + 1] = current.jitter_ndc.y;
   camera_constants[FRAME_ROW + 2] = MaxDistance * MaxDistance;
   camera_constants[FRAME_ROW + 3] = 0.f;
   for (size_t i = 0; i < 3; i++)
      camera_constants[FRAME_ROW + 4 + i] = current.constants[LOCATION + i] - previous.constants[LOCATION + i];
   camera_constants[FRAME_ROW + 7] = 0.f;
   camera = current;
   return true;
}

// The first part of an object this thread records on this list in this frame: finds its slot in the caches and the one it had last frame
bool State::StartRun(Run& run, const Game::D3D12::Call& call, const DrawInputs& inputs, D3D12_GPU_VIRTUAL_ADDRESS vertex_buffer, uint32_t vertex_count)
{
   std::scoped_lock lock(mutex);
   if (frame != inputs.frame && !BeginFrame(call.device, inputs.frame))
      return false;

   const uint32_t first_index = call.draw->start_vertex_or_index;
   const std::array<float, 3> anchor = {(*inputs.world)[3], (*inputs.world)[7], (*inputs.world)[11]};
   // The nearest object of last frame with the same asset and first part
   Object* match = nullptr;
   float nearest = MatchDistance * MatchDistance;
   uint32_t candidates = 0; // More than one: identical objects could have swapped
   for (Object& candidate : previous_objects)
   {
      if (candidate.claimed || candidate.first_index != first_index || candidate.vertex_buffer != vertex_buffer)
         continue;
      const float distance = GetDistanceSquared(candidate.anchor[0] - anchor[0], candidate.anchor[1] - anchor[1], candidate.anchor[2] - anchor[2]);
      if (distance <= MatchDistance * MatchDistance)
         candidates++;
      if (distance <= nearest)
      {
         nearest = distance;
         match = &candidate;
      }
   }
   if (candidates > 1)
      AddCount(Count::TiebreakCollisions);

   // Out of slots: all trash, so the object keeps the camera motion
   const uint32_t stride = inputs.pair->cache_stride;
   const uint64_t slot = (next_byte + stride - 1) / stride;
   const bool has_slot = vertex_count != 0 && (slot + vertex_count) * stride <= CACHE_BYTES;
   Object object = {.vertex_buffer = vertex_buffer, .first_index = first_index, .anchor = anchor, .parts = {first_index}};
   if (has_slot)
   {
      object.write_base = uint32_t(slot);
      object.vertex_count = vertex_count;
      next_byte = (slot + vertex_count) * stride;
   }
   else
      AddCount(Count::Overflow);
   AddCount(match ? Count::Matched : Count::New);

   // A mesh of another size isn't the same object: its vertices aren't the ones last frame's slot holds
   const bool has_previous = match && has_slot && match->vertex_count == vertex_count;
   run.command_list = call.command_list;
   run.frame = inputs.frame;
   run.vertex_buffer = vertex_buffer;
   run.last_first_index = first_index;
   run.draw_constants = {has_previous ? match->write_base : 0, object.write_base, object.vertex_count, has_previous ? 1u : 0u};
   run.camera_constants = camera_constants;
   run.write_cache = caches[inputs.frame & 1].Get();
   run.read_cache = caches[(inputs.frame & 1) ^ 1].Get();
   run.previous_parts.clear();
   if (match)
      match->claimed = true;
   if (has_previous)
      run.previous_parts.swap(match->parts);
   run.object = objects.size();
   objects.push_back(std::move(object));
   return true;
}

void State::AddPart(const Run& run, uint32_t first_index)
{
   std::scoped_lock lock(mutex);
   if (frame == run.frame && run.object < objects.size())
      objects[run.object].parts.push_back(first_index);
}

// The shader reads no cache, but its root descriptors must point at them
bool State::StartRigidDraw(Run& run, ID3D12Device* device, const DrawInputs& inputs)
{
   std::scoped_lock lock(mutex);
   if (frame != inputs.frame && !BeginFrame(device, inputs.frame))
      return false;
   run.camera_constants = camera_constants;
   std::ranges::copy(*inputs.previous_world, run.camera_constants.begin() + PREVIOUS_WORLD);
   run.write_cache = caches[inputs.frame & 1].Get();
   run.read_cache = caches[(inputs.frame & 1) ^ 1].Get();
   return true;
}
} // namespace ObjectMotion
