#pragma once

#include <optional>
#include <shared_mutex>
#include <thread>

#include "..\..\Core\includes\patched_draws.h"

#include "MotionVectorPatches.h"

// Draws the game's motion vector draws with last frame's object constants where the engine only has last frame's camera (see
// "MotionVectorPatches.h"). The game records them on several deferred contexts, one thread each. Constants are copied as the game uploads
// them, an object is matched to last frame's by its mesh and nearest transform, and that copy is bound for the patched vertex shader.
class PreviousPositions
{
   using Copy = PatchedDraws::ObjectConstants::Copy;

   struct VertexShader
   {
      com_ptr<ID3D11VertexShader> shader; // Null if it can't be patched
      MotionVectorPatches::PreviousPositionPatch patch;
      std::string refusal; // Empty if patched
   };

   struct Object
   {
      PatchedDraws::ObjectTransform transform = {};
      Copy constants;
      Copy wind;
   };

   // The persistent palettes (not dynamic, so there is no upload to copy) come in pairs that swap every frame, keyed by the one bound as current
   using PalettePairs = std::unordered_map<ID3D11Buffer*, std::pair<com_ptr<ID3D11Buffer>, com_ptr<ID3D11Buffer>>>;

   // The map events don't name the context, but a thread only records one command list at a time
   static inline thread_local PatchedDraws::ObjectConstants uploads;

   std::shared_mutex shaders_mutex;
   std::unordered_map<uint32_t, VertexShader> shaders; // Element addresses are stable, "OnDraw" keeps one after unlocking

   std::shared_mutex frame_mutex;
   PatchedDraws::FrameObjects<Object> objects;
   PalettePairs palette_pairs;
   PalettePairs previous_palette_pairs;
   std::unordered_map<std::thread::id, PatchedDraws::PreviousConstants> previous_constants; // By recording thread
   std::atomic<bool> active = false;

public:
   // The vertex shader "OnDraw" left bound
   enum class Bound : uint8_t
   {
      NOT_PATCHABLE, // The game's, untouched
      GAME,
      PATCHED,
   };

   // Draws of a frame by outcome, counted in development builds
   enum Outcome
   {
      OUTCOME_REPLACED,  // Drawn with last frame's object
      OUTCOME_PALETTE,   // Same, with the other palette of the pair
      OUTCOME_STATIC,    // The object didn't move: the game's is right
      OUTCOME_ENGINE,    // The engine has last frame's palette
      OUTCOME_NO_UPLOAD, // Constants not seen
      OUTCOME_UNMATCHED, // New, or too far from last frame's
      OUTCOME_COUNT,
   };
#if DEVELOPMENT
   std::array<std::atomic<uint32_t>, OUTCOME_COUNT> outcomes = {};
   std::array<uint32_t, OUTCOME_COUNT> last_frame_outcomes = {};
   // Draws recorded in a command list started before the last present, which get matched with their own frame
   std::atomic<uint32_t> misplaced = 0;
   uint32_t last_frame_misplaced = 0;
   std::atomic<uint32_t> frame = 1;
   static inline thread_local uint32_t command_list_frame = 0;
#endif

private:
   // An object moving more than this in a frame (meters) is another one, or was teleported
   static constexpr float MAX_MOTION = 2.f;

   static com_ptr<ID3D11Buffer> GetPalettePair(const PalettePairs& pairs, const PalettePairs& previous_pairs, ID3D11Buffer* palette)
   {
      if (const auto it = pairs.find(palette); it != pairs.end())
      {
         const auto& [bound, other] = it->second;
         return other;
      }
      // Not drawn yet this frame: last frame the two were the other way around
      for (const auto& [key, pair] : previous_pairs)
      {
         const auto& [bound, other] = pair;
         if (other.get() == palette)
            return bound;
      }
      return {};
   }

   static bool IsTooFar(const PatchedDraws::ObjectTransform& a, const PatchedDraws::ObjectTransform& b)
   {
      // Rows of a column vector matrix, the translation is the last value of each
      float distance = 0.f;
      for (const size_t i : {3, 7, 11})
      {
         distance += (a[i] - b[i]) * (a[i] - b[i]);
      }
      return !(distance <= MAX_MOTION * MAX_MOTION);
   }

   // Binds last frame's constants if the draw needs them
   Outcome BindPrevious(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const MotionVectorPatches::PreviousPositionPatch& patch, uint64_t key)
   {
      using namespace MotionVectorPatches;
      static_assert(OBJECT_SLOT == WIND_SLOT + 1 && ENGINE_PREVIOUS_SLOT == WIND_SLOT + 2 && FLAGS_SLOT == WIND_SLOT + 4);
      com_ptr<ID3D11Buffer> buffers[5];
      native_device_context->VSGetConstantBuffers(WIND_SLOT, 5, &buffers[0]);
      ID3D11Buffer* const object_buffer = buffers[1].get();

      bool engine_palette = false;
      if (patch.skinned && patch.engine_previous)
      {
         const Copy flags = GetUpload(buffers[4].get(), sizeof(uint32_t));
         if (!flags)
            return OUTCOME_NO_UPLOAD;
         uint32_t value;
         std::memcpy(&value, flags->data(), sizeof(value));
         engine_palette = (value & ENGINE_PREVIOUS_FLAG) != 0;
      }

      Object object;
      com_ptr<ID3D11Buffer> palette;
      if (patch.wind_bytes != 0)
      {
         object.wind = GetUpload(buffers[0].get(), patch.wind_bytes);
         if (!object.wind)
            return OUTCOME_NO_UPLOAD;
      }
      if (engine_palette)
      {
         palette = buffers[2];
      }
      else if (patch.object_bytes != 0)
      {
         object.constants = GetUpload(object_buffer);
         if (object.constants && object.constants->size() >= sizeof(object.transform))
         {
            // A palette's first bone
            std::memcpy(object.transform.data(), object.constants->data(), sizeof(object.transform));
         }
         else
         {
            object.constants.reset();
         }
      }

      Copy previous_object;
      Copy previous_wind;
      PatchedDraws::PreviousConstants* constants;
      {
         const std::unique_lock lock(frame_mutex);
         if (engine_palette && object_buffer)
         {
            palette_pairs.try_emplace(object_buffer, object_buffer, palette.get());
         }
         else if (patch.skinned && !object.constants && object_buffer)
         {
            palette = GetPalettePair(palette_pairs, previous_palette_pairs, object_buffer);
         }
         // The engine has the bones right, only the wind is missing
         if (engine_palette && !object.wind)
            return OUTCOME_ENGINE;
         if (patch.object_bytes != 0 && !object.constants && !palette)
            return OUTCOME_NO_UPLOAD;

         if (object.constants || object.wind)
         {
            const Object* const match = objects.FindNearest(key, object.transform, [&](const Object& other)
               { return (other.constants ? other.constants->size() : 0) == (object.constants ? object.constants->size() : 0) && (other.wind != nullptr) == (object.wind != nullptr); });
            const bool matched = match && !IsTooFar(match->transform, object.transform);
            if (matched)
            {
               previous_object = match->constants;
               previous_wind = match->wind;
            }
            const bool same = matched && (!palette || engine_palette) && PatchedDraws::SameBytes(previous_object, object.constants) && PatchedDraws::SameBytes(previous_wind, object.wind);
            objects.Push(key, std::move(object));
            if (!matched)
               return OUTCOME_UNMATCHED;
            if (same)
               return OUTCOME_STATIC;
         }
         constants = &previous_constants[std::this_thread::get_id()];
      }

      constexpr std::pair<uint32_t, uint32_t> slots[] = {{OBJECT_SLOT, PREVIOUS_OBJECT_SLOT}, {WIND_SLOT, PREVIOUS_WIND_SLOT}};
      const std::vector<uint8_t>* const data[] = {previous_object.get(), previous_wind.get()};
      ID3D11Buffer* const fallbacks[] = {(palette ? palette.get() : object_buffer), buffers[0].get()};
      constants->Bind(native_device, native_device_context, slots, data, fallbacks, "YLAD");
      return palette ? OUTCOME_PALETTE : OUTCOME_REPLACED;
   }

public:
   bool IsActive() const
   {
      return active;
   }

#if DEVELOPMENT
   // The patched vertex shader cache, for "luma_mv_patches"
   void AppendPatchRecords(std::vector<Mcp::MotionVectorPatchRecord>* records)
   {
      const std::shared_lock lock(shaders_mutex);
      for (const auto& [hash, vertex_shader] : shaders)
      {
         records->push_back({.hash = hash, .patch = "VS", .patched = vertex_shader.shader != nullptr, .refusal = vertex_shader.refusal});
      }
   }
#endif

   // The bytes last uploaded to the buffer by this thread's command list, null if not seen yet (the first draw with a buffer registers it)
   static Copy GetUpload(ID3D11Buffer* buffer, size_t size = 0)
   {
      if (!buffer)
         return nullptr;
      auto* entry = uploads.Find(reinterpret_cast<uint64_t>(buffer));
      if (!entry)
      {
         D3D11_BUFFER_DESC desc;
         buffer->GetDesc(&desc);
         if (desc.Usage != D3D11_USAGE_DYNAMIC)
            return nullptr;
         uploads.pooled = false; // Nothing trims a thread's pool
         entry = &uploads.Register(buffer);
      }
      return uploads.Snapshot(*entry, size);
   }

   // The buffer events, on the recording thread. Only buffers asked to "GetUpload" are copied.
   static void OnMap(uint64_t buffer, uint64_t offset, reshade::api::map_access access, void** data)
   {
      const auto* entry = uploads.Find(buffer);
      if (!entry || !data || !*data)
         return;
      // A destroyed buffer's address can come back as another one
      D3D11_BUFFER_DESC desc;
      reinterpret_cast<ID3D11Buffer*>(buffer)->GetDesc(&desc);
      if (desc.ByteWidth != entry->size)
      {
         uploads.Unregister(buffer);
         return;
      }
      entry = uploads.OnMap(buffer, offset, access, data);
      if (!entry->mapped)
      {
         uploads.Unregister(buffer);
      }
   }
   static void OnUnmap(uint64_t buffer)
   {
      uploads.OnUnmap(buffer);
   }
   // The next command list of this thread starts without any upload
   static void OnCloseCommandList()
   {
      uploads.Restart();
#if DEVELOPMENT
      command_list_frame = 0;
#endif
   }

   // Binds the patched vertex shader or the game's one back for every draw of a patchable one, as the last draw of the context may have
   // left either bound. "get_code" returns the bytecode of a shader seen for the first time (empty if unknown). "added_position" is the patch
   // for a shader without a previous clip position, whose patched pixel or geometry shaders need its outputs. That one is always bound while
   // active, with the current constants as last frame's where none were found (no object motion). The grass only draws with last frame's
   // instances when they are bound in "PREVIOUS_GRASS_INSTANCES_SLOT".
   template <typename GetCode>
   Bound OnDraw(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, uint32_t shader_hash, ID3D11VertexShader* game_shader, MotionVectorPatches::AddedPreviousPosition added_position, const DrawDispatchData& draw, GetCode&& get_code)
   {
      const VertexShader* vertex_shader = nullptr;
      {
         const std::shared_lock lock(shaders_mutex);
         if (const auto it = shaders.find(shader_hash); it != shaders.end())
         {
            vertex_shader = &it->second;
         }
      }
      if (!vertex_shader)
      {
         VertexShader added;
         std::string error = "no bytecode";
         if (const std::vector<uint8_t> code = get_code(); !code.empty())
         {
            added.patch = MotionVectorPatches::PatchPreviousPosition(code.data(), code.size(), &error, added_position);
         }
         if (!added.patch.code.empty() && FAILED(native_device->CreateVertexShader(added.patch.code.data(), added.patch.code.size(), nullptr, &added.shader)))
         {
            error = "creation failed";
            reshade::log::message(reshade::log::level::warning, std::format("[YLAD MV] VS 0x{:08X} {}", shader_hash, error).c_str());
         }
         added.patch.code = {};
         if (!added.shader)
         {
            added.refusal = std::move(error);
         }
         const std::unique_lock lock(shaders_mutex);
         vertex_shader = &shaders.try_emplace(shader_hash, std::move(added)).first->second;
      }
      if (!vertex_shader->shader)
         return Bound::NOT_PATCHABLE;

      bool patched = false;
      bool has_previous_instances = true;
      if (vertex_shader->patch.previous_instances)
      {
         com_ptr<ID3D11ShaderResourceView> previous_instances;
         native_device_context->VSGetShaderResources(MotionVectorPatches::PREVIOUS_GRASS_INSTANCES_SLOT, 1, &previous_instances);
         has_previous_instances = previous_instances != nullptr;
      }
      if (active && has_previous_instances)
      {
         com_ptr<ID3D11Buffer> vertex_buffer;
         UINT vertex_stride = 0;
         UINT vertex_offset = 0;
         native_device_context->IAGetVertexBuffers(0, 1, &vertex_buffer, &vertex_stride, &vertex_offset);
         com_ptr<ID3D11Buffer> index_buffer;
         DXGI_FORMAT index_format;
         UINT index_offset = 0;
         native_device_context->IAGetIndexBuffer(&index_buffer, &index_format, &index_offset);
         // Not the instance count: culling changes the grass's every frame
         uint64_t key = shader_hash;
         for (const uint64_t value : {reinterpret_cast<uint64_t>(vertex_buffer.get()), uint64_t(vertex_offset), reinterpret_cast<uint64_t>(index_buffer.get()), uint64_t(index_offset),
                 uint64_t(draw.index_count), uint64_t(draw.first_index), uint64_t(uint32_t(draw.vertex_offset)), uint64_t(draw.vertex_count), uint64_t(draw.first_vertex)})
         {
            HashCombine(key, value);
         }
         const Outcome outcome = BindPrevious(native_device, native_device_context, vertex_shader->patch, key);
         patched = outcome == OUTCOME_REPLACED || outcome == OUTCOME_PALETTE;
         if (!patched && added_position != MotionVectorPatches::AddedPreviousPosition::NONE)
         {
            using namespace MotionVectorPatches;
            com_ptr<ID3D11Buffer> object;
            com_ptr<ID3D11Buffer> wind;
            native_device_context->VSGetConstantBuffers(OBJECT_SLOT, 1, &object);
            native_device_context->VSGetConstantBuffers(WIND_SLOT, 1, &wind);
            ID3D11Buffer* const current[] = {object.get(), wind.get()};
            native_device_context->VSSetConstantBuffers(PREVIOUS_OBJECT_SLOT, 1, &current[0]);
            native_device_context->VSSetConstantBuffers(PREVIOUS_WIND_SLOT, 1, &current[1]);
            patched = true;
         }
#if DEVELOPMENT
         outcomes[outcome]++;
         if (native_device_context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED)
         {
            const uint32_t current_frame = frame;
            if (command_list_frame == 0)
            {
               command_list_frame = current_frame;
            }
            misplaced += command_list_frame != current_frame;
         }
#endif
      }
      native_device_context->VSSetShader(patched ? vertex_shader->shader.get() : game_shader, nullptr, 0);
      return (patched ? Bound::PATCHED : Bound::GAME);
   }

   // "enabled" means the frame had a scene whose motion vectors are read
   void OnPresent(bool enabled)
   {
      const std::unique_lock lock(frame_mutex);
      objects.EndFrame(enabled);
      previous_palette_pairs = std::exchange(palette_pairs, {});
      active = enabled;
#if DEVELOPMENT
      for (size_t i = 0; i < outcomes.size(); i++)
      {
         last_frame_outcomes[i] = outcomes[i].exchange(0);
      }
      last_frame_misplaced = misplaced.exchange(0);
      frame++;
#endif
   }
};
