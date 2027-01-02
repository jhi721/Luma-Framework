#pragma once

#if DEVELOPMENT
#include "Luma.hpp"
#include "TaaShaders.hpp"
#include "Trace/Trace.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// Watches the game's TAA without changing it: what its draws have bound, and whether the CPU can read their constants when they're recorded. Luma's
// upscaler will depend on both. A kind of TAA frame that is new, or back after a while, goes to the log; the counts are in the dev values.
namespace Valhalla::TaaProbe {
namespace Database = Luma::Resources::Database;
using Luma::ShaderStage;
using Luma::Game::DrawResult;
using Luma::Game::D3D12::Call;

constexpr uint32_t SPACE = 2;
constexpr uint32_t VIEW_SPACE = 1;
constexpr uint32_t TAA_ROWS = 7; // `b0,space2`
constexpr uint32_t VIEW_ROWS = 73; // `b0,space1`, up to the inverse projection
constexpr uint32_t JITTER_PHASES = 8;
constexpr uint64_t FORGET_AFTER = 300; // TAA frames until a kind of frame is logged again
constexpr size_t RING_SIZE = 2048;
constexpr uint32_t MAX_LOGS = 3000;

constexpr std::array<std::string_view, 7> INPUTS = {"acv_probe_t0", "acv_probe_t1", "acv_probe_t2", "acv_probe_t3", "acv_probe_t4", "acv_probe_t5", "acv_probe_t6"};
constexpr std::array<std::string_view, 3> TARGETS = {"acv_probe_rtv0", "acv_probe_rtv1", "acv_probe_rtv2"};
constexpr std::string_view BLEND_TARGET = "acv_probe_blend";

using Row = std::array<float, 4>;

struct Constants
{
   std::array<Row, TAA_ROWS> taa = {};
   std::array<Row, VIEW_ROWS> view = {};
   uint32_t has_taa = 0;
   uint32_t has_view = 0;
};

// One of the dump file, in its layout
struct Record
{
   uint64_t index = 0;
   uint64_t frame = 0;
   Constants constants;
};

struct TaaFrame
{
   ID3D12GraphicsCommandList* list = nullptr;
   ID3D12Resource* output = nullptr;
   Row jitter = {};
   uint32_t draws = 0;
   std::string kind;
   Constants constants;
   uint64_t frame = 0;
};

struct State
{
   std::mutex mutex;
   TaaFrame current;
   uint64_t index = 0;
   uint32_t logs = 0;
   std::optional<uint32_t> phase;
   std::unordered_map<std::string, uint64_t> seen; // Kind to the index it was last seen at
   std::vector<Record> ring;
   ID3D12Resource* blend_target = nullptr;
   ID3D12GraphicsCommandList* blend_list = nullptr;
};

inline State state;
inline std::atomic<uint32_t> frames = 0;
inline std::atomic<uint32_t> unreadable_taa = 0;
inline std::atomic<uint32_t> unreadable_view = 0;
inline std::atomic<uint32_t> unknown_jitter = 0;
inline std::atomic<uint32_t> broken_sequence = 0;
inline std::atomic<uint32_t> resets = 0;
inline std::atomic<uint32_t> placeholders = 0;
inline std::atomic<uint32_t> last_frames = 0;
inline std::atomic<uint32_t> disabled_draws = 0;
inline std::atomic<uint32_t> compute_draws = 0;
inline std::atomic<uint32_t> upsample_draws = 0;
inline int32_t dump = 0; // The setting

inline float Halton(uint32_t index, uint32_t base)
{
   float result = 0.f;
   for (float fraction = 1.f / float(base); index > 0; index /= base, fraction /= float(base))
      result += float(index % base) * fraction;
   return result;
}

inline std::optional<uint32_t> FindPhase(const Row& jitter)
{
   for (uint32_t i = 0; i < JITTER_PHASES; i++)
   {
      if (std::abs(jitter[0] - (Halton(i + 1, 2) - 0.5f)) < 0.001f && std::abs(jitter[1] - (Halton(i + 1, 3) - 0.5f)) < 0.001f)
         return i;
   }
   return std::nullopt;
}

inline std::string Describe(ID3D12Resource* resource)
{
   if (!resource)
      return "none";
   const D3D12_RESOURCE_DESC desc = resource->GetDesc();
   return std::format("{}x{} f{}", desc.Width, desc.Height, uint32_t(desc.Format));
}

// With the mutex locked
inline void FinishFrame()
{
   TaaFrame& current = state.current;
   if (current.draws == 0)
      return;
   state.index++;
   frames++;
   const Constants& constants = current.constants;
   if (!constants.has_taa)
      unreadable_taa++;
   if (!constants.has_view)
      unreadable_view++;
   if (constants.has_taa)
   {
      const std::optional<uint32_t> phase = FindPhase(constants.taa[3]);
      if (!phase)
         unknown_jitter++;
      else if (state.phase && *phase != (*state.phase + 1) % JITTER_PHASES)
         broken_sequence++;
      state.phase = phase;
      if (constants.taa[4][3] >= 1.f && constants.taa[5][0] >= 1.f)
         resets++;
   }

   if (state.seen.size() > 1000)
      state.seen.clear();
   const auto [seen, added] = state.seen.try_emplace(current.kind, state.index);
   if ((added || state.index - seen->second > FORGET_AFTER) && state.logs < MAX_LOGS)
   {
      state.logs++;
      const Row& jitter = constants.taa[3];
      Luma::Log::Info("[Valhalla TAA] Frame {} ({}), {} draws, {}: jitter {:.4f} {:.4f}, seed {}, view c0.x {}\n{}", state.index, current.frame, current.draws,
         added ? "new kind" : "seen before", jitter[0], jitter[1], jitter[2], constants.view[0][0], current.kind);
   }
   seen->second = state.index;

   if (state.ring.empty())
      state.ring.resize(RING_SIZE);
   state.ring[state.index % RING_SIZE] = {state.index, current.frame, constants};
   current = {};
}

inline Constants ReadConstants(const Call& call, ShaderStage stage)
{
   Constants constants;
   constants.has_taa = Database::ReadBoundCBuffer(call.command_list, stage, 0, std::as_writable_bytes(std::span(constants.taa)), SPACE);
   constants.has_view = Database::ReadBoundCBuffer(call.command_list, stage, 0, std::as_writable_bytes(std::span(constants.view)), VIEW_SPACE);
   return constants;
}

inline DrawResult OnTaa(const Call& call)
{
   if (!call.device_data)
      return DrawResult::None;
   const ShaderStage stage = call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel;
   const uint32_t hash = call.hashes[size_t(stage)];
   const Constants constants = ReadConstants(call, stage);
   std::array<ID3D12Resource*, INPUTS.size()> inputs = {};
   for (size_t i = 0; i < inputs.size(); i++)
      inputs[i] = Database::TagBoundSRV(call.command_list, stage, UINT(i), Luma::Utils::Hash::Name(INPUTS[i]), Database::Tag::Reference, std::nullopt, SPACE);
   std::array<ID3D12Resource*, TARGETS.size()> targets = {};
   for (size_t i = 0; i < targets.size() && !call.dispatch; i++)
      targets[i] = Database::TagBoundRTV(call.command_list, UINT(i), Luma::Utils::Hash::Name(TARGETS[i]));

   const bool upsample = std::ranges::contains(TAA_UPSAMPLE_PS, hash) || std::ranges::contains(TAA_UPSAMPLE_CS, hash);
   if (call.dispatch)
      compute_draws++;
   if (upsample)
      upsample_draws++;
   if (hash == LAST_FRAME[0])
      last_frames++;
   if (std::ranges::contains(DISABLED, hash))
      disabled_draws++;
   if (inputs[0] && inputs[1])
   {
      const D3D12_RESOURCE_DESC color = inputs[0]->GetDesc();
      const D3D12_RESOURCE_DESC motion = inputs[1]->GetDesc();
      if (color.Width != motion.Width || color.Height != motion.Height)
         placeholders++;
   }

   std::scoped_lock lock(state.mutex);
   TaaFrame& current = state.current;
   const uint64_t frame = call.device_data->GetFrameInfo().timing.frame_index;
   // The noise seed next to the jitter changes every frame. Without the constants only the present tells frames apart.
   if (current.draws > 0 && (current.output != targets[0] || current.jitter != constants.taa[3] || (!constants.has_taa && current.frame != frame)))
      FinishFrame();
   const bool first = current.draws == 0;
   if (first)
   {
      current.list = call.command_list;
      current.output = targets[0];
      current.jitter = constants.taa[3];
      current.constants = constants;
      current.frame = frame;
   }
   current.draws++;

   std::string& kind = current.kind;
   kind += std::format("   {} 0x{:08X}{}{}", call.dispatch ? "CS" : "PS", hash, upsample ? " upsample" : "", first ? "" : current.list == call.command_list ? ", same list"
                                                                                                                                                            : ", OTHER LIST");
   kind += std::format(", {}", call.draw && call.draw->function == Luma::Game::D3D12::DrawFunction::ExecuteIndirect ? "indirect" : "direct");
   for (size_t i = 0; i < inputs.size(); i++)
      kind += std::format(", t{} {}", i, Describe(inputs[i]));
   if (inputs[6])
      kind += inputs[6] == state.blend_target ? std::format(" (the blend's, {} list)", state.blend_list == call.command_list ? "same" : "other") : " (NOT the blend's)";
   for (size_t i = 0; i < targets.size(); i++)
      kind += std::format(", o{} {}", i, Describe(targets[i]));
   if (constants.has_taa)
   {
      const auto& c = constants.taa;
      kind += std::format(", c1 {:.0f}x{:.0f}, c2 {:.0f}x{:.0f}, c4.x {:.4f}, c4.w {:.4f}, c5.x {:.4f}", c[1][0], c[1][1], c[2][0], c[2][1], c[4][0], c[4][3], c[5][0]);
   }
   else
      kind += ", b0 space2 UNREADABLE";
   kind += constants.has_view ? std::format(", mip bias {:.3f}\n", constants.view[1][1]) : ", b0 space1 UNREADABLE\n";
   return DrawResult::None;
}

inline DrawResult OnDitherBlend(const Call& call)
{
   ID3D12Resource* const target = Database::TagBoundRTV(call.command_list, 0, Luma::Utils::Hash::Name(BLEND_TARGET));
   std::scoped_lock lock(state.mutex);
   state.blend_target = target;
   state.blend_list = call.command_list;
   return DrawResult::None;
}

// For a comparison with what the GPU read: a Record each, from the oldest
inline void OnPresent(Luma::DeviceData&, IDXGISwapChain*)
{
   static bool dumped = false;
   if (dump == 0 || dumped)
   {
      dumped = dump != 0;
      return;
   }
   dumped = true;
   std::vector<Record> records;
   {
      std::scoped_lock lock(state.mutex);
      records = state.ring;
   }
   std::erase_if(records, [](const Record& record) { return record.index == 0; });
   std::ranges::sort(records, {}, &Record::index);
   std::error_code error;
   const std::filesystem::path folder = std::filesystem::temp_directory_path(error) / "luma-mcp";
   std::filesystem::create_directories(folder, error);
   std::ofstream file(folder / "acv_taa_constants.bin", std::ios::binary);
   file.write(reinterpret_cast<const char*>(records.data()), std::streamsize(records.size() * sizeof(Record)));
   Luma::Log::Info("[Valhalla TAA] {} the constants of {} frames, {} bytes each", file ? "Wrote" : "Couldn't write", records.size(), sizeof(Record));
}

inline void Register()
{
   for (const std::string_view name : INPUTS)
      Database::RegisterRuntimeTexture(name);
   for (const std::string_view name : TARGETS)
      Database::RegisterRuntimeTexture(name);
   Database::RegisterRuntimeTexture(BLEND_TARGET);
   Luma::Trace::RegisterCounter("taa.frames", &frames);
   Luma::Trace::RegisterCounter("taa.unreadable_taa_constants", &unreadable_taa);
   Luma::Trace::RegisterCounter("taa.unreadable_view_constants", &unreadable_view);
   Luma::Trace::RegisterCounter("taa.unknown_jitter", &unknown_jitter);
   Luma::Trace::RegisterCounter("taa.broken_jitter_sequence", &broken_sequence);
   Luma::Trace::RegisterCounter("taa.resets", &resets);
   Luma::Trace::RegisterCounter("taa.motion_placeholder_draws", &placeholders);
   Luma::Trace::RegisterCounter("taa.last_frame_draws", &last_frames);
   Luma::Trace::RegisterCounter("taa.disabled_draws", &disabled_draws);
   Luma::Trace::RegisterCounter("taa.compute_draws", &compute_draws);
   Luma::Trace::RegisterCounter("taa.upsample_draws", &upsample_draws);
}
} // namespace Valhalla::TaaProbe
#endif
