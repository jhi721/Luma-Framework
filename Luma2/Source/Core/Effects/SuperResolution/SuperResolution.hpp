#pragma once

#include <cstdint>
#include <optional>

#include "Common/Math.hpp"

struct ID3D11DeviceContext;
struct ID3D12GraphicsCommandList;
struct VkCommandBuffer_T;

namespace Luma {
namespace Effects {
namespace SR {
// Matches CB::LumaGlobalSettings::SRType in shaders (do not reorder)
enum class Type : int32_t
{
   None = -1,
   Dlss = 0,
   Fsr3 = 1,
   Fsr4 = 2,
   XeSS = 3,
   LumaTaa = 4,
   Count = 5,
};

struct Options
{
   bool enable = false;
   bool hdr = true;
   bool inverted_depth = false;
   bool mvs_jittered = false;
   bool auto_exposure = false;
   bool firefly_swatter = false;
   // Whether players can pick Luma TAA. Auto only does when no other provider works.
   bool luma_taa = true;
   // The game can tag the guides of DLSS Ray Reconstruction (Resources::Database::Sr) and give the camera's matrices. Vulkan only.
   bool ray_reconstruction = false;
};

struct DrawOverrides
{
   std::optional<Math::uint2> output_size;
   std::optional<Math::uint2> render_size;
   std::optional<bool> reset;
   std::optional<float> pre_exposure;
   std::optional<float> user_sharpness;
   std::optional<bool> auto_exposure;
   bool ignores_alpha = false; // Nothing reads the output's: FSR 4, which leaves anything in it, writes the output itself then. Vulkan only.
};

// Whether SR replaces the game's TAA now (a game's settings hide what it makes useless, such as its own sharpening)
bool IsActive();

// Whether the next SR draw denoises with DLSS Ray Reconstruction: the game tags its guides then, and leaves out its own denoisers. The same from one
// present to the next, so for all the passes of a frame. A draw without all of the guides, or that fails, is plain DLSS's.
bool IsRayReconstructionActive();

// At the game's TAA draw, once it tagged the Scene and Sr inputs: FG copies the scene's depth and motion vectors (when it runs), then SR
// replaces the draw (true) when it's active, with the device's camera and resolutions. The state it changes is restored.
bool Draw(ID3D11DeviceContext* context, const DrawOverrides& overrides = {});
bool Draw(ID3D12GraphicsCommandList* command_list, const DrawOverrides& overrides = {});
// On the command buffer of a draw event. The game's render pass is left, as for Draw::Vulkan's passes: false, with a log, where it can't be.
bool Draw(VkCommandBuffer_T* command_buffer, const DrawOverrides& overrides = {});
} // namespace SR
} // namespace Effects
} // namespace Luma
