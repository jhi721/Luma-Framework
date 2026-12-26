#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

#include "Common/ShaderStage.hpp"

struct ID3D11DeviceContext;
struct ID3D12GraphicsCommandList;

namespace Luma {
namespace Trace {
namespace Capture {
#if DEVELOPMENT
// Right after the fullscreen draw, with its state still bound; no-op outside a Development capture.
// `pixel_shader` is the pass's Luma shader ("name"_h): its reflection names the bindings read back
void RecordLumaPass(ID3D11DeviceContext* context, std::string_view name, uint64_t pixel_shader, ShaderStage stage = ShaderStage::Pixel);
void RecordLumaPass(ID3D12GraphicsCommandList* command_list, std::string_view name, ShaderStage stage = ShaderStage::Pixel);
#else
inline void RecordLumaPass(ID3D11DeviceContext*, std::string_view, uint64_t, ShaderStage = ShaderStage::Pixel) {}

inline void RecordLumaPass(ID3D12GraphicsCommandList*, std::string_view, ShaderStage = ShaderStage::Pixel) {}

#endif
} // namespace Capture

// ---- The game's own numbers ----

// From Game::Init, a unique name each: listed by luma_dev_values and followed by luma_watch. No-op outside Development.
#if DEVELOPMENT
// Something the game's code counts up. `value` is a global: read at presents, for as long as the process runs.
void RegisterCounter(std::string_view name, const uint32_t* value);
// Counted from several threads
void RegisterCounter(std::string_view name, const std::atomic<uint32_t>* value);
// A state now (a pass's resolution, whether a cutscene plays): `read` runs at presents on the presenting thread, and must be cheap
void RegisterValue(std::string_view name, double (*read)());
#else
inline void RegisterCounter(std::string_view, const uint32_t*) {}

inline void RegisterCounter(std::string_view, const std::atomic<uint32_t>*) {}

inline void RegisterValue(std::string_view, double (*)()) {}
#endif
} // namespace Trace
} // namespace Luma
