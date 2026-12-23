#include "Engine.hpp"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <shared_mutex>

#include <Windows.h>
#include <intrin.h>

#include "Log/Log.hpp"
#include "System/MemoryScan.hpp"

using namespace Luma;

namespace OldEngine {
namespace {
// ---- The exes ----

// The UI phase's screen effect nodes. Their vtables have two slots, the destructor then the draw, which records the effect's draws right
// there on this thread (the arguments are unused).
constexpr size_t SCREEN_EFFECT_NODES = 6;

struct ScreenEffectNode
{
   uintptr_t vtable = 0;
   uintptr_t draw = 0;
};

// What differs between the exes, found by TimeDateStamp. Offsets from the module unless noted.
struct ExeLayout
{
   DWORD time_date_stamp = 0;
   uintptr_t set_projection = 0;
   // 4 global cameras' views, then their projections (a matrix each). The second is the planar reflection's, which gets no jitter.
   uintptr_t camera_views = 0;
   uintptr_t camera_projections = 0;
   uintptr_t render_globals = 0; // A pointer to them (GetConstantMirror)
   // In the exe's TLS block
   uintptr_t tls_thread_number = 0; // 0 until the engine numbers the thread
   uintptr_t tls_initialized = 0; // MSVC's on-demand TLS init flag
   // The engine writes the action's id there before it binds the action's camera, the shadow map job too, and nothing else does
   uintptr_t tls_phase = 0;
   std::array<ScreenEffectNode, SCREEN_EFFECT_NODES> screen_effects; // Any order: every node gets the same detour
};

constexpr ExeLayout LAYOUTS[] = {
   // Yakuza Kiwami (yakuzakiwami_r.exe)
   {
      .time_date_stamp = 0x696F498D,
      .set_projection = 0xBABB00,
      .camera_views = 0x15CBAF0,
      .camera_projections = 0x15CBBF0,
      .render_globals = 0x1D39AA0,
      .tls_thread_number = 0x80,
      .tls_initialized = 0xA8,
      .tls_phase = 0x3C,
      .screen_effects = {{
         {0xDEF9A8, 0x2DE100}, // CDrawEffectScreenGradation
         {0xDEF9B8, 0x2DDE40}, // CDrawEffectScreenBlockNoise
         {0xDEF9C8, 0x2DDE20}, // CDrawEffectScreenAnalogNoise
         {0xDEF9D8, 0x2DE1E0}, // CDrawEffectScreenRandomNoise
         {0xDEF9E8, 0x2DE060}, // CDrawEffectScreenFade
         {0xDEF9F8, 0x2DDDC0}, // CDrawEffectScreen2D
      }},
   },
   // Yakuza 0 Director's Cut (yakuza0_dc.exe). It has no RTTI names: its nodes were matched by their registrar and type byte.
   {
      .time_date_stamp = 0x6966097B,
      .set_projection = 0xEB2280,
      .camera_views = 0x20A55F0,
      .camera_projections = 0x20A56F0,
      .render_globals = 0x1745020,
      .tls_thread_number = 0x08,
      .tls_initialized = 0x14,
      .tls_phase = 0x20,
      .screen_effects = {{
         {0x1226398, 0x36A3E0}, // Gradation
         {0x1226388, 0x36A400}, // BlockNoise
         {0x1226338, 0x36A450}, // AnalogNoise
         {0x1226328, 0x36A4A0}, // RandomNoise
         {0x1226358, 0x36A4F0}, // Fade
         {0x1226348, 0x36A540}, // 2D, its draw inlined into the node's
      }},
   },
};

// Set once by InstallHooks, before the hooks that read them run
const ExeLayout* exe_layout = nullptr;
uintptr_t exe_module = 0;
uint32_t exe_tls_index = UINT32_MAX; // The exe's _tls_index

const uint8_t* GetTlsBlock()
{
   if (exe_tls_index == UINT32_MAX)
      return nullptr;
   const auto* const blocks = reinterpret_cast<const uint8_t* const*>(__readgsqword(0x58)); // ThreadLocalStoragePointer
   const uint8_t* const block = blocks ? blocks[exe_tls_index] : nullptr;
   return block && block[exe_layout->tls_initialized] != 0 ? block : nullptr;
}

// A thread finds its D3D12 context through its number, else takes the fallback one. The context's mirror holds the cbuffers the engine
// flushes right before the draw. Plain reads: no lock and no allocation. Null for a thread the engine hasn't numbered.
constexpr uintptr_t THREAD_CONTEXTS = 0x38A228; // From the render globals
constexpr uintptr_t FALLBACK_CONTEXT = 0xC0;
constexpr uintptr_t CONTEXT_MIRROR = 0x12C98;
constexpr uintptr_t MIRROR_DATA = 0x420;
// From MIRROR_DATA, each cbuffer's descriptor's base
constexpr uintptr_t CB9 = 0x3510;
constexpr uintptr_t CB10 = 0x250;
constexpr uintptr_t CB12 = 0x60;

const float* GetConstants(uintptr_t base)
{
   const uint8_t* const tls_block = GetTlsBlock();
   if (!tls_block)
      return nullptr;
   const uint32_t thread_number = *reinterpret_cast<const uint32_t*>(tls_block + exe_layout->tls_thread_number);
   const uint8_t* const globals = *reinterpret_cast<const uint8_t* const*>(exe_module + exe_layout->render_globals);
   if (thread_number == 0 || !globals)
      return nullptr;
   const uint8_t* context = *reinterpret_cast<const uint8_t* const*>(globals + THREAD_CONTEXTS + thread_number * sizeof(void*));
   if (!context)
      context = *reinterpret_cast<const uint8_t* const*>(globals + FALLBACK_CONTEXT);
   const uint8_t* const mirror = context ? *reinterpret_cast<const uint8_t* const*>(context + CONTEXT_MIRROR) : nullptr;
   return mirror ? reinterpret_cast<const float*>(mirror + MIRROR_DATA + base) : nullptr;
}

// ---- The camera ----

struct CameraState
{
   std::shared_mutex mutex; // Guards the rest
   CameraFrame frame;
   std::optional<CameraCapture> capture;
};

CameraState camera_state;

constexpr uintptr_t MATRIX_SIZE = 16 * sizeof(float);
constexpr uint32_t REFLECTION_CAMERA = 1;
constexpr uint32_t OTHER_CAMERA = 4; // Not a global one's matrix

// The engine's projection setter: it copies the matrix (row vectors, clip w = -view z) into the context's cb12, for every pass, on several
// threads. The main camera's passes give it one of the global camera's, the others (shadows, cubemaps, icons, UI) their own.
using SetProjection = void (*)(void* context, const float* projection);
SetProjection set_projection_original = nullptr; // Null without the hook

void SetProjectionDetour(void* context, const float* projection)
{
   const uintptr_t main_projection = exe_module + exe_layout->camera_projections;
   const uintptr_t offset = reinterpret_cast<uintptr_t>(projection) - main_projection;
   const uint32_t camera = offset % MATRIX_SIZE == 0 && offset / MATRIX_SIZE < OTHER_CAMERA ? uint32_t(offset / MATRIX_SIZE) : OTHER_CAMERA;
   // A draw that sets its own copy of the main camera's projection (the main menu's characters' forward pass) depth tests against the
   // prepass, which had the jitter: without it whole triangles fail the test. A copy read while the engine writes the original can tear,
   // that call then goes unjittered.
   const bool is_main_copy = camera == OTHER_CAMERA && std::memcmp(projection, reinterpret_cast<const void*>(main_projection), MATRIX_SIZE) == 0;
   // The phases after the anti-aliasing draw on its output, so their world-space draws (the HUD markers) stay unjittered
   const uint32_t phase = GetPhase();
   if (camera == REFLECTION_CAMERA || (camera == OTHER_CAMERA && !is_main_copy) || (phase >= FXAA_PHASE && phase <= UI_PHASE))
   {
      set_projection_original(context, projection);
      return;
   }
   std::array<float, 16> jittered;
   std::copy_n(projection, 16, jittered.data());
   bool motion_active = false;
   {
      std::scoped_lock lock(camera_state.mutex);
      const CameraFrame& frame = camera_state.frame;
      motion_active = frame.motion_active;
      if (motion_active && camera == 0)
      {
         CameraCapture& capture = camera_state.capture.emplace();
         capture.projection = jittered;
         capture.jitter_pixels = frame.jitter_pixels;
         capture.jitter_ndc = frame.jitter_ndc;
         std::copy_n(reinterpret_cast<const float*>(exe_module + exe_layout->camera_views), 16, capture.view.data());
      }
      // NDC x = clip x / -view z, so _31 and _32 (view z's) move it by minus themselves
      jittered[8] -= frame.jitter_ndc.x;
      jittered[9] -= frame.jitter_ndc.y;
   }
   set_projection_original(context, motion_active ? jittered.data() : projection);
}

// ---- The projection hook ----

// vmovups xmm1, [rdx]; mov rcx, [rcx+0x12C98]; vmovups [rcx+0x3A0], xmm1; vmovups xmm5, [rdx+0x10] (unique)
constexpr uint8_t SET_PROJECTION_PROLOGUE[] = {0xC5, 0xF8, 0x10, 0x0A, 0x48, 0x8B, 0x89, 0x98, 0x2C, 0x01, 0x00, 0xC5, 0xF8, 0x11, 0x89, 0xA0, 0x03, 0x00, 0x00, 0xC5, 0xF8, 0x10, 0x6A, 0x10};
// MinHook can't hook it: its disassembler stops at the VEX instructions around the "mov rcx". So the 7 byte "mov rcx" at +4 becomes "jmp
// rel32" (and 2 nops) to a relay near the exe that jumps to the detour, written with the 16 aligned bytes around it in one atomic
// operation (a thread runs either the old or the new code). The original runs from a stub: the first 11 bytes (no RIP relative operand),
// then a jump to +11.
constexpr size_t PATCH_OFFSET = 4;
constexpr size_t STUB_BYTES = 11;
constexpr uint8_t JMP_ABSOLUTE[] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00}; // jmp [rip+0], then the address

// Replaces the 16 aligned bytes at `code` if they still are the `expected` ones
bool WriteCodeAtomically(uint8_t* code, const uint8_t* expected, const uint8_t* bytes)
{
   DWORD old_protection = 0;
   if (!VirtualProtect(code, 16, PAGE_EXECUTE_READWRITE, &old_protection))
      return false;
   alignas(16) long long comparand[2];
   alignas(16) long long exchange[2];
   std::memcpy(comparand, expected, 16);
   std::memcpy(exchange, bytes, 16);
   const bool written = _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(code), exchange[1], exchange[0], comparand) != 0;
   VirtualProtect(code, 16, old_protection, &old_protection);
   FlushInstructionCache(GetCurrentProcess(), code, 16);
   return written;
}

void InstallProjectionHook(uint8_t* set_projection)
{
   // The relay at 0 and the stub at 16, within a rel32 jump of the exe
   auto* const code = static_cast<uint8_t*>(System::Memory::VirtualAllocNear(set_projection, 64, PAGE_READWRITE));
   if (!code)
   {
      Log::Warning("Game: no memory near the game's code for the projection hook, so there's no DLAA");
      return;
   }
   const void* const detour = reinterpret_cast<const void*>(&SetProjectionDetour);
   const uint8_t* const resume = set_projection + STUB_BYTES;
   std::memcpy(code, JMP_ABSOLUTE, sizeof(JMP_ABSOLUTE));
   std::memcpy(code + sizeof(JMP_ABSOLUTE), &detour, sizeof(detour));
   uint8_t* const stub = code + 16;
   std::memcpy(stub, SET_PROJECTION_PROLOGUE, STUB_BYTES);
   std::memcpy(stub + STUB_BYTES, JMP_ABSOLUTE, sizeof(JMP_ABSOLUTE));
   std::memcpy(stub + STUB_BYTES + sizeof(JMP_ABSOLUTE), &resume, sizeof(resume));
   DWORD old_protection = 0;
   VirtualProtect(code, 64, PAGE_EXECUTE_READ, &old_protection);
   FlushInstructionCache(GetCurrentProcess(), code, 64);
   // Before the hook runs
   set_projection_original = reinterpret_cast<SetProjection>(stub);

   // The nops never run: no thread can be inside the "mov rcx"
   uint8_t patched[16];
   std::copy_n(SET_PROJECTION_PROLOGUE, 16, patched);
   const int32_t relay = int32_t(intptr_t(code) - intptr_t(set_projection + PATCH_OFFSET + 5));
   patched[PATCH_OFFSET] = 0xE9;
   std::memcpy(patched + PATCH_OFFSET + 1, &relay, sizeof(relay));
   patched[PATCH_OFFSET + 5] = 0x90;
   patched[PATCH_OFFSET + 6] = 0x90;
   if (!WriteCodeAtomically(set_projection, SET_PROJECTION_PROLOGUE, patched))
   {
      set_projection_original = nullptr;
      Log::Warning("Game: couldn't write the projection hook, so there's no DLAA");
   }
}

// ---- The screen effects ----

using ScreenEffectDraw = void (*)(void* node, void* a, void* b, void* c);
std::array<ScreenEffectDraw, SCREEN_EFFECT_NODES> screen_effect_originals = {};
thread_local uint32_t screen_effect_depth = 0;

template <size_t I>
void ScreenEffectDetour(void* node, void* a, void* b, void* c)
{
   screen_effect_depth++;
   screen_effect_originals[I](node, a, b, c);
   screen_effect_depth--;
}

constexpr std::array<ScreenEffectDraw, SCREEN_EFFECT_NODES> SCREEN_EFFECT_DETOURS = {&ScreenEffectDetour<0>, &ScreenEffectDetour<1>, &ScreenEffectDetour<2>,
   &ScreenEffectDetour<3>, &ScreenEffectDetour<4>, &ScreenEffectDetour<5>};

void** GetDrawSlot(size_t node)
{
   return reinterpret_cast<void**>(exe_module + exe_layout->screen_effects[node].vtable + sizeof(void*));
}

// One aligned pointer write, safe while another thread calls it
bool WriteDrawSlot(size_t node, ScreenEffectDraw draw)
{
   void** const slot = GetDrawSlot(node);
   DWORD old_protection = 0;
   if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protection))
      return false;
   InterlockedExchangePointer(slot, reinterpret_cast<void*>(draw));
   VirtualProtect(slot, sizeof(void*), old_protection, &old_protection);
   return true;
}

void InstallScreenEffectHooks()
{
   bool hooked = true;
   for (size_t i = 0; i < SCREEN_EFFECT_NODES; i++)
      hooked = hooked && reinterpret_cast<uintptr_t>(*GetDrawSlot(i)) == exe_module + exe_layout->screen_effects[i].draw;
   for (size_t i = 0; hooked && i < SCREEN_EFFECT_NODES; i++)
   {
      // Before its detour runs
      screen_effect_originals[i] = reinterpret_cast<ScreenEffectDraw>(exe_module + exe_layout->screen_effects[i].draw);
      hooked = WriteDrawSlot(i, SCREEN_EFFECT_DETOURS[i]);
   }
   if (!hooked)
      Log::Warning("Game: the screen effects' vtables aren't as expected. Hide Gameplay UI hides them too, and they follow the UI brightness.");
}
} // namespace

void InstallHooks()
{
   auto* const module = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
   const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module + reinterpret_cast<const IMAGE_DOS_HEADER*>(module)->e_lfanew);
   const auto layout = std::ranges::find(LAYOUTS, headers->FileHeader.TimeDateStamp, &ExeLayout::time_date_stamp);
   uint8_t* const set_projection = layout != std::end(LAYOUTS) ? module + layout->set_projection : nullptr;
   if (!set_projection || std::memcmp(set_projection, SET_PROJECTION_PROLOGUE, sizeof(SET_PROJECTION_PROLOGUE)) != 0)
   {
      Log::Warning("Game: unknown build (its projection code isn't where expected), so there's no DLAA nor XeGTAO");
      return;
   }
   exe_layout = layout;
   exe_module = reinterpret_cast<uintptr_t>(module);
   // The index' address is a VA of the loaded image, and the loader already numbered it
   if (const DWORD directory = headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress)
      exe_tls_index = *reinterpret_cast<const DWORD*>(reinterpret_cast<const IMAGE_TLS_DIRECTORY64*>(module + directory)->AddressOfIndex);
   InstallScreenEffectHooks();
   InstallProjectionHook(set_projection);
}

void RemoveHooks()
{
   if (!exe_layout)
      return;
   for (size_t i = 0; i < SCREEN_EFFECT_NODES; i++)
   {
      // Not if something else hooked it after
      if (*GetDrawSlot(i) == reinterpret_cast<void*>(SCREEN_EFFECT_DETOURS[i]))
         WriteDrawSlot(i, screen_effect_originals[i]);
   }
   if (!set_projection_original)
      return;
   // The relay and the stub stay (64 bytes): a thread may still be in them
   auto* const set_projection = reinterpret_cast<uint8_t*>(exe_module + exe_layout->set_projection);
   uint8_t patched[16];
   std::copy_n(set_projection, 16, patched);
   WriteCodeAtomically(set_projection, patched, SET_PROJECTION_PROLOGUE);
}

bool IsKnownBuild()
{
   return exe_layout != nullptr;
}

bool HasProjectionHook()
{
   return set_projection_original != nullptr;
}

void SetCameraFrame(const CameraFrame& frame)
{
   std::scoped_lock lock(camera_state.mutex);
   camera_state.frame = frame;
   if (!frame.motion_active)
      camera_state.capture.reset();
}

CameraFrame GetCameraFrame()
{
   std::shared_lock lock(camera_state.mutex);
   return camera_state.frame;
}

std::optional<CameraCapture> GetCameraCapture()
{
   std::shared_lock lock(camera_state.mutex);
   return camera_state.capture;
}

const float* GetMainProjection()
{
   return exe_layout ? reinterpret_cast<const float*>(exe_module + exe_layout->camera_projections) : nullptr;
}

uint32_t GetPhase()
{
   const uint8_t* const tls_block = GetTlsBlock();
   return tls_block ? *reinterpret_cast<const uint32_t*>(tls_block + exe_layout->tls_phase) : UNKNOWN_PHASE;
}

bool IsInScreenEffect()
{
   return screen_effect_depth > 0;
}

const float* GetPixelConstants()
{
   return GetConstants(CB9);
}

const float* GetWorldConstants()
{
   return GetConstants(CB10);
}

const float* GetCameraConstants()
{
   return GetConstants(CB12);
}
} // namespace OldEngine
