#pragma once

#if DEVELOPMENT
#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderStages.hpp"

struct ID3D11Buffer;
struct ID3D11CommandList;
struct ID3D11DeviceContext;

namespace Luma {
namespace Shaders {
namespace Database {
struct Shader;
}
} // namespace Shaders

namespace Trace {
// Conditions followed at every present, across MCP calls and clients, which log an event when they are met. They wait for something
// rare while the user plays: a draw is only compared with their hashes, and the GPU is never waited for.
namespace Watches {
inline constexpr size_t MAX_WATCHES = 8;
inline constexpr size_t MAX_EVENTS = 256;
inline constexpr uint32_t MAX_VALUES = 64;

enum class Source : uint8_t
{
   Draws, // How many times the shader drew in the frame
   Value, // A DevValues name
   ConstantBuffer, // A range of a constant buffer at a draw of the shader, as the game bound it
};

enum class Condition : uint8_t
{
   Changed, // An event per frame whose values aren't the last ones
   NonFinite, // Any value is a NaN or infinite: an event when it starts, and one when it ends
   Outside, // Any value is out of [min, max], or a NaN: same
};

struct Definition
{
   std::string name;
   Source source = Source::Draws;
   Condition condition = Condition::Changed;
   uint32_t hash = 0;
   std::string value_name;
   // Constant buffers: the draw of the frame, its register, and the range in 32 bit values
   uint32_t instance = 0;
   uint32_t slot = 0;
   uint32_t space = 0;
   uint32_t offset = 0;
   uint32_t count = 4;
   double min = -DBL_MAX;
   double max = DBL_MAX;
   std::vector<std::string> record; // DevValues names written with every event
   bool trace_on_hit = false; // Reset once the capture is asked for
};

struct Sample
{
   std::vector<double> values;
   std::vector<uint32_t> dwords; // Constant buffers, also as bits: a NaN isn't equal to itself

   bool operator==(const Sample& other) const { return dwords.empty() ? values == other.values : dwords == other.dwords; }
};

struct Event
{
   uint64_t frame = 0;
   std::string time;
   std::string_view kind;
   Sample sample;
   std::vector<std::pair<std::string, double>> recorded;
};

struct State
{
   Definition definition;
   std::deque<Event> events;
   uint64_t event_count = 0;
   uint32_t frames_watched = 0;
   uint32_t frames_sampled = 0;
   uint32_t frames_missed = 0; // Drawn, but the values weren't read
   uint64_t trace_frame = 0;
   std::string error; // Of the last frame that couldn't be sampled
   std::optional<Sample> last;
   std::vector<double> lowest;
   std::vector<double> highest;
   bool is_met = false;
};

// ---- Any thread ----

// Replaces the watch of the same name. Its error when all are used.
std::expected<void, std::string> Set(Definition definition);
// All of them without a name. How many there were.
uint32_t Clear(const std::optional<std::string>& name);
std::vector<State> GetAll();

// Counts the draws of one more shader: what waits for a pass without capturing frames. False when another client does.
bool ArmTrigger(uint32_t hash);
void DisarmTrigger();
// Since they were last taken
uint32_t TakeTriggerDraws();

// ---- Presents ----

// Presenting thread, at every present
void Update();

// ---- Draw path, any thread ----

// A shader's draws are counted, relaxed load
bool IsArmed();

// A constant buffer to read at the call, for the watch `id`
struct CbufferRead
{
   uint64_t id = 0;
   ShaderStage stage = ShaderStage::Pixel;
   const Shaders::Database::Shader* shader = nullptr;
   uint32_t slot = 0;
   uint32_t space = 0;
};

// While armed, before the game's draw callbacks. The caller answers each read with one of the next three.
std::vector<CbufferRead> CountCall(std::span<const Shaders::Database::Shader* const> shaders, Shaders::StageSet stages);
// D3D11: copies the watched range on the GPU, read a few presents later
void AddCopy(uint64_t id, ID3D11DeviceContext* context, ID3D11Buffer* buffer, uint32_t first_constant);
// D3D12: what the bound range holds while the draw is recorded
void AddContents(uint64_t id, std::span<const std::byte> contents);
void AddMiss(uint64_t id, std::string error);
// While armed: a deferred context's copy is made once the command list it ended in runs on the immediate context
void FinishCommandList(const ID3D11DeviceContext* context, const ID3D11CommandList* command_list);
void MergeCommandList(ID3D11DeviceContext* context, const ID3D11CommandList* command_list);
} // namespace Watches
} // namespace Trace
} // namespace Luma
#endif
