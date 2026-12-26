#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <d3d11_1.h>
#include <wrl/client.h>

#include "Effects/MotionVectors/MotionVectorObjects.hpp"

// Game draws redone with patched shaders (the motion vector ones, MotionVectorPatch.hpp): swapping the shaders in and out, uploading
// the extra constants they read, and finding last frame's draw of the same object. The caller is inside a Luma scope.
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace D3D11 {
using MotionVectors::Matrix44D; // The games'

using Microsoft::WRL::ComPtr;

// A patched shader left bound after its draw, with the game's shader it replaced
template <typename T>
struct BoundShader
{
   ComPtr<T> patched;
   ComPtr<T> game;
};

// Binds a patched shader and leaves it bound after the draw. If the game hasn't bound another since, the next draw has the same
// original shader: it binds it again (a no-op) or puts the game's back first.
void BindPatchedShader(ID3D11DeviceContext* context, ID3D11VertexShader* patched, BoundShader<ID3D11VertexShader>* bound);
void BindPatchedShader(ID3D11DeviceContext* context, ID3D11PixelShader* patched, BoundShader<ID3D11PixelShader>* bound);
// Puts the game's shader (or its variant) back where a patched one is still bound, before a draw that must not use it
void RestoreGameShader(ID3D11DeviceContext* context, BoundShader<ID3D11VertexShader>* bound);
void RestoreGameShader(ID3D11DeviceContext* context, BoundShader<ID3D11PixelShader>* bound);

// A dynamic constant buffer holding `data`, (re)created at its size; `copy_size` (non zero): only that much of it is written, the
// buffer only grows (uploads of varying size to one slot)
bool WriteDynamicConstants(ID3D11Device* device, ID3D11DeviceContext* context, ComPtr<ID3D11Buffer>& buffer, const void* data, UINT size, UINT copy_size = 0);

// The previous frame's per-draw constants a patched draw reads: in a ring when the device supports constant buffer offsets (one map
// for all of a draw's buffers, no renaming), else in a dynamic buffer per slot, renamed at every upload
struct PreviousConstants
{
   static constexpr UINT RING_SIZE = 4 << 20;
   ComPtr<ID3D11Buffer> ring;
   // The immediate context (not referenced: it lives as long as the device). Only its binds use the ring: a deferred one would get
   // its constant buffers bound on this one, and must DISCARD its first Map of a buffer in each command list.
   ID3D11DeviceContext1* ring_context = nullptr;
   UINT ring_offset = 0;
   bool checked = false;
   std::vector<ComPtr<ID3D11Buffer>> buffers; // Without the ring, one per slot

   // Binds each `slots` pair's previous slot: its upload, or where there is none (null), its current buffer (zero motion).
   // `read_sizes` (optional, 0 = all): the bytes of each upload the shader reads (Dxbc::ConstantBufferBytes), the ring gets only those.
   void Bind(ID3D11Device* device, ID3D11DeviceContext* context, std::span<const std::pair<uint32_t, uint32_t>> slots,
      std::span<const std::vector<uint8_t>* const> uploads, std::span<ID3D11Buffer* const> current, std::span<const UINT> read_sizes = {});
};

// CPU copies of the constant buffers the patched draws read their object and camera from (dgVoodoo's vc4), by buffer: a draw
// registers its buffer (`Register`, empty until its first upload), the buffer hooks copy every upload (a Map(WRITE_DISCARD) at its
// Unmap, an UpdateSubresource), and a draw's constants are its buffer's latest upload (`Snapshot`). Unlocked: the buffer hooks and
// the draws are all calls on the immediate context, which D3D11 requires its caller to serialize (dgVoodoo has no deferred
// contexts); only `Restart` and `MayBeRegistered` may come from another thread.
struct ObjectConstants
{
   using Copy = std::shared_ptr<const std::vector<uint8_t>>;

   struct Entry
   {
      // The last upload, rewritten in place: dgVoodoo maps a vc4 buffer for most draws, patched ones or not
      std::vector<uint8_t> latest;
      Copy copy; // `latest` whole, for the draws since that upload reading all of it (skinned: shared; made by the first)
      Copy trimmed_copy; // The same for the last trimmed size asked: a game's draws mostly outnumber its uploads
      void* mapped = nullptr; // The real pointer of a Map redirected to `latest`, until its Unmap
      UINT size = 0; // The buffer's
      uint32_t generation = 0; // `generation` at the upload: an older one predates a pause of the hooks
   };

   std::unordered_map<uint64_t, Entry, KeyHash> entries;
   // Raised when the hooks restart (`Restart`): the uploads they missed make every older `latest` stale. A counter rather than
   // emptying the entries, which the frame's thread owns (dgVoodoo may present from another thread).
   std::atomic<uint32_t> generation = 1;
   uint32_t open_maps = 0; // Maps redirected to `latest` and not unmapped yet: most Unmaps skip the lookup
   // The first registered buffers and their entries (a node's address stays while the map grows), so a buffer hook finds them
   // without a lookup. With more registered, every buffer takes the map lookup. The handles are read lock free
   // (`MayBeRegistered`); an unregistered buffer's slot holds `FREE_SLOT` until the next registration takes it.
   static constexpr uint32_t MAX_FILTERED = 32;
   static constexpr uint64_t FREE_SLOT = 1; // Never a handle
   std::array<std::atomic<uint64_t>, MAX_FILTERED> filtered_handles = {};
   std::array<Entry*, MAX_FILTERED> filtered_entries = {};
   std::atomic<uint32_t> filtered_count = 0;
   std::atomic<bool> filter_overflow = false;
   // Every pooled copy, and by size those nobody held anymore at the last `TrimPool` (taken by the next copies of that size)
   std::vector<std::shared_ptr<std::vector<uint8_t>>> pool;
   std::unordered_map<size_t, std::vector<uint32_t>> pool_free;
   size_t made = 0; // Copies asked for since the last `TrimPool`

   // False if the buffer surely isn't registered. Lock free, from any thread: a game's buffer hooks skip the game's other buffers
   // before taking its lock.
   bool MayBeRegistered(uint64_t handle) const;

   // The registered buffer's entry, null if the buffer isn't one
   Entry* Find(uint64_t handle);

   // The buffer's entry, registered (and filtered while there is room) on its first draw
   Entry& Register(ID3D11Buffer* buffer);

   // A destroyed buffer leaves the entries and the filter (its address can come back as another buffer, of another size); the
   // copies the draws took stay theirs
   void Unregister(uint64_t handle);

   // The entry's last upload, null if there was none since the last `Restart`
   const std::vector<uint8_t>* Latest(const Entry& entry) const;

   // A copy of `size` bytes from `bytes`: one nobody held anymore at the last `TrimPool`, else a new one
   Copy NewCopy(const uint8_t* bytes, size_t size);

   // What a draw keeps of its buffer's latest upload: the bytes its vertex shader reads (`read_size`, Dxbc::ConstantBufferBytes;
   // at least `min_size`; 0: all), a copy of its own, or the entry's one copy for the draws reading all of it. Null without an
   // upload since the last `Restart`.
   Copy Snapshot(Entry& entry, size_t read_size = 0, size_t min_size = 0);

   // After the Map: a registered buffer mapped for a whole rewrite is written to its `latest` instead until its Unmap (`mapped`'s
   // pointer). A mapped pointer must not be read back: AMD's is write-combined, a 4 KB copy took 28 us per draw there. A
   // partial or appending write (the copies would miss it) leaves the entry's `mapped` null. Null if the buffer isn't registered.
   Entry* OnMap(uint64_t handle, D3D11_MAP type, D3D11_MAPPED_SUBRESOURCE& mapped);

   // Before the Unmap: a redirected Map's write reaches the buffer. True if there was one. Must run even with motion vectors just
   // turned off (the game wrote only to `latest`), so hooks don't gate it on that.
   bool OnUnmap(uint64_t handle);

   // Before the UpdateSubresource: a partial update is merged into the last upload, else into zeros. True if copied.
   bool OnUpdate(uint64_t handle, const void* data, uint64_t offset, uint64_t size);

   // The hooks restart after a pause (motion vectors off, the hooks unregistered): every upload so far is stale. Any thread.
   void Restart();

   // At present: the pooled copies only the pool holds (superseded, no object or camera keeps them) are free for the next ones, as
   // many as were asked for since the last call (`active`, else none): frames without a scene (loading, videos, menus) would keep
   // their peak otherwise
   void TrimPool(bool active);

   void ReleasePool();

   // Frees the uploads (the buffers stay registered and filtered, their draws uncopied until the next upload). Only from the thread
   // of the buffer hooks.
   void ReleaseUploads();
};

// The immediate context's blend and depth stencil states, the vertex shader's per-draw constant buffer, vertex buffer 0
// and the index buffer as the game last bound them (the bind events), so the draws don't query them (an AddRef and a
// Release each, several per draw). Not referenced: an object lives while bound. Luma's own passes put the game's back.
struct BoundStates
{
   ID3D11BlendState* blend_state = nullptr;
   ID3D11DepthStencilState* depth_stencil_state = nullptr;
   ID3D11Buffer* object_buffer = nullptr;
   ID3D11Buffer* vertex_buffer = nullptr;
   UINT vertex_offset = 0;
   UINT vertex_stride = 0;
   ID3D11Buffer* index_buffer = nullptr;
   UINT index_offset = 0;
   // The patched draws' jitter buffer is still bound at its slot (a game bind over it resets it)
   bool jitter_bound = false;
   // The same for the last previous constants: a draw with the same ones skips their upload
   bool previous_bound = false;
   // DepthTested's last state and its result (see ResetDepthTest)
   ID3D11DepthStencilState* depth_test_state = nullptr;
   bool depth_test = true;
   bool stencil_test = false;
   bool depth_write = true;

   // The bound depth stencil state tests depth (meshes do; full screen passes and composites don't), cached by state
   bool DepthTested();
   bool StencilTested();
   bool DepthWritten();
   // Forgets DepthTested's cached state (when the scene opens: a released state's address comes back for another)
   void ResetDepthTest();
};

struct BlendStateOptions
{
   // Bound only by the motion vector draws, unblended. UINT32_MAX: none.
   uint32_t target_slot = 0;
   // FSR's masks (x reactive, y transparency & composition), max blended: the strongest alpha blended draw per pixel (max never
   // exceeds what one wrote). UINT32_MAX: none.
   uint32_t reactive_slot = UINT32_MAX;
   // dgVoodoo sometimes leaves blending on for a secondary target while RT0 has it off. D3D9 has one global blend state and only
   // per-target write masks (D3DRS_COLORWRITEENABLE1/2/3), so the game never asked for it and that target is corrupted. RT0's blend
   // goes to the game's other targets, their write masks stay (legal per target in D3D9). An unbound target's blend does nothing, so
   // repairing every state equals repairing the bound targets of each draw.
   bool repair_per_target_blend = false;
   // A state alpha blending RT0 (SRC_ALPHA / INV_SRC_ALPHA, add) blends the motion vector target the same way, by the alpha the
   // patched pixel shader writes there (Patch::ReactiveMode::AlphaMotionVectors); every draw with such a state and that target bound
   // must then write it.
   bool blend_alpha_blended_target = false;
};

// For on_create_blend_state: gives a blend state Luma's extra targets, so no draw needs its own copy of the game's state. False,
// untouched, for dual source blending (SRC1 factors), which allows RT0 only: a state given more targets fails or loses its blending
// (Dead Island's fog/lighting combine then dropped the specular buffer); and for logic operations, which rule out independent blending.
bool AddTargetsToBlendState(D3D11_BLEND_DESC1& desc, const BlendStateOptions& options);
} // namespace D3D11
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
