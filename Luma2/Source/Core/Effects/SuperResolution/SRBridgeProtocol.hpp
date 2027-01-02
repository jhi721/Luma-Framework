#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

// Single outstanding request. The host publishes with the request event, the helper
// replies with the completion event. All handle values refer to the host process.
// Who creates the fence and the textures is settled by Initialize. A D3D11 or D3D12 host gives its fence there, and its textures with each Draw.
// A Vulkan one can't share its own with D3D12: it gives no fence, the helper replies with two, and Command::Create asks for the textures.
// A Create without any texture, which every host may send, gives back what the helper has for its draws: the textures and what the providers made.
// The next Draw needs another Prepare.
// The helper has a D3D12 device: those textures are D3D12's, and all of them are in COMMON between the draws.
// Command::Prepare makes the provider for "settings", and draws with it into textures of the helper's own, of the sizes and formats in "create"
// (without a missing input's). It takes as long as the drivers take to compile, up to half a minute, so that no Draw of the same settings does.
namespace Luma::Effects::SR::Bridge {
inline constexpr uint32_t VERSION = 9;
// The exit codes of the helper's process. The next helper empties the log of the one before, so the game's log says why it ended.
inline constexpr int EXIT_OTHER_VERSION = 2;
inline constexpr int EXIT_DEVICE_LOST = 10;
inline constexpr int EXIT_BAD_DRAW = 11;
inline constexpr size_t TEXTURES = 7; // INPUT_BINDINGS order
inline constexpr size_t PROVIDERS = 5; // SR::Type order
enum class Command : uint32_t
{
   Initialize,
   Draw,
   Shutdown,
   Create,
   Prepare
};

#pragma pack(push, 8)

struct ProviderInfo
{
   uint32_t initialized, supported, automatic, minimum, models;
   char version[44];
};

struct Configuration
{
   uint32_t output_width, output_height, render_width, render_height;
   uint32_t dynamic, hdr, inverted, jittered;
   uint32_t auto_exposure, preset, firefly, model;
};

struct Frame
{
   uint32_t width, height;
   float jitter_x, jitter_y, scale_x, scale_y, fov, near_plane, far_plane, exposure, delta;
   uint32_t reset;
   float sharpness, velocity;
   uint32_t debug, reserved;
};

struct TextureInfo
{
   uint32_t width, height, format, reserved; // DXGI_FORMAT. A width of 0: no such texture.

   bool operator==(const TextureInfo&) const = default;
};

struct alignas(8) Message
{
   uint32_t version;
   Command command;
   uint32_t luid_low;
   int32_t luid_high;
   uint32_t provider, success, phases, generation;
   uint64_t fence, textures[TEXTURES], frame_index, input_value;
   Configuration settings;
   Frame frame;
   ProviderInfo providers[PROVIDERS];
   // Create's and Prepare's. For Create the handles of the new textures are in "textures", those of the previous ones aren't touched. The host closes all of them,
   // also the ones it gets without "success".
   TextureInfo create[TEXTURES];
   // Of a helper that gives the fences: it signals this one, and the host only "fence". A helper that ends leaves its fence at the highest value,
   // which a later signal of the host's would take back.
   uint64_t output_fence;
};

#pragma pack(pop)

static_assert(sizeof(ProviderInfo) == 64 && sizeof(Configuration) == 48 && sizeof(Frame) == 64 && sizeof(TextureInfo) == 16);
static_assert(std::is_trivially_copyable_v<Message> && std::is_standard_layout_v<Message>);
static_assert(sizeof(Message) == 664 && alignof(Message) == 8);
static_assert(offsetof(Message, fence) == 32 && offsetof(Message, settings) == 112 && offsetof(Message, providers) == 224 && offsetof(Message, create) == 544 && offsetof(Message, output_fence) == 656);
} // namespace Luma::Effects::SR::Bridge
