#include "Trace/Watches.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <mutex>

#include <Windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/DevValues.hpp"
#include "Trace/FrameCapture.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Trace {
namespace Watches {
namespace {
struct Copy
{
   uint64_t frame = 0;
   ComPtr<ID3D11Buffer> buffer;
   // Compared only: the deferred context recording the copy, then the command list it ended in
   const void* deferred_context = nullptr;
   const void* command_list = nullptr;
   bool executed = true;
};

struct Watch
{
   uint64_t id = 0; // 0 for a free slot
   State state;
   std::deque<Copy> copies;
   std::vector<std::pair<uint64_t, Sample>> samples; // Read since the last present, by frame
};

constexpr size_t MAX_COPIES = 8; // The GPU isn't done with
// A deferred copy whose command list never ran
constexpr uint64_t MAX_COPY_FRAMES = 60;
constexpr size_t TRIGGER = MAX_WATCHES;

// The draws with a shader hash, counted without a lock
struct alignas(64) DrawCounter
{
   std::atomic<uint32_t> hash = 0;
   std::atomic<int64_t> cbuffer_instance = -1; // The draw whose constant buffer is read, none if negative
   std::array<std::byte, 48> padding = {};
   // Its own cache line: every draw of every thread reads the hashes
   std::atomic<uint32_t> count = 0;
   std::array<std::byte, 60> end_padding = {};
};

static_assert(sizeof(DrawCounter) == 128 && offsetof(DrawCounter, count) == 64);

// In `watches`' order, then the trigger's
std::array<DrawCounter, MAX_WATCHES + 1> counters;
std::atomic<uint32_t> armed = 0; // A bit per counter

// DevValues' lock is taken inside it, no other
std::mutex mutex;
std::array<Watch, MAX_WATCHES> watches;
uint64_t next_id = 1;
std::atomic<uint32_t> used = 0;

void Arm(size_t index, uint32_t hash, int64_t cbuffer_instance)
{
   counters[index].hash = hash;
   counters[index].count = 0;
   counters[index].cbuffer_instance = cbuffer_instance;
   armed |= 1u << index;
}

void Free(size_t index)
{
   if (watches[index].id == 0)
      return;
   armed &= ~(1u << index);
   watches[index] = {};
   used--;
}

Watch* Find(uint64_t id)
{
   const auto it = std::ranges::find(watches, id, &Watch::id);
   return id != 0 && it != watches.end() ? &*it : nullptr;
}

Sample ToSample(std::span<const std::byte> bytes)
{
   Sample sample;
   sample.dwords.resize(bytes.size() / sizeof(uint32_t));
   std::memcpy(sample.dwords.data(), bytes.data(), sample.dwords.size() * sizeof(uint32_t));
   for (const uint32_t dword : sample.dwords)
      sample.values.push_back(std::bit_cast<float>(dword));
   return sample;
}

// Takes the values of `frame`, and logs the event they are, if any
void AddSample(State& state, uint64_t frame, Sample sample)
{
   const Definition& definition = state.definition;
   state.frames_sampled++;
   if (state.lowest.size() != sample.values.size())
      state.lowest = state.highest = sample.values;
   for (size_t i = 0; i < sample.values.size(); i++)
   {
      // These skip NaNs
      state.lowest[i] = std::fmin(state.lowest[i], sample.values[i]);
      state.highest[i] = std::fmax(state.highest[i], sample.values[i]);
   }
   std::string_view kind;
   if (definition.condition == Condition::Changed)
   {
      if (state.last && !(*state.last == sample))
         kind = "changed";
   }
   else
   {
      const bool is_met = std::ranges::any_of(sample.values, [&](double value) {
         return definition.condition == Condition::NonFinite ? !std::isfinite(value) : !(value >= definition.min && value <= definition.max);
      });
      if (is_met != state.is_met)
         kind = is_met ? "enter" : "leave";
      state.is_met = is_met;
   }
   if (!kind.empty())
   {
      SYSTEMTIME time = {};
      GetLocalTime(&time);
      Event event = {.frame = frame, .time = std::format("{:02}:{:02}:{:02}.{:03}", time.wHour, time.wMinute, time.wSecond, time.wMilliseconds), .kind = kind, .sample = sample};
      for (const std::string& name : definition.record)
         event.recorded.emplace_back(name, DevValues::Read(name).value_or(std::numeric_limits<double>::quiet_NaN()));
      state.event_count++;
      state.events.push_back(std::move(event));
      if (state.events.size() > MAX_EVENTS)
         state.events.pop_front();
   }
   state.last = std::move(sample);
}

struct ReadCopies
{
   std::vector<std::pair<uint64_t, Sample>> samples;
   std::deque<Copy> waiting;
   uint32_t missed = 0;
};

// Without the lock: the GPU's copies that are done, in order
ReadCopies Read(std::deque<Copy> copies, uint64_t frame, uint32_t count)
{
   ReadCopies read;
   while (!copies.empty())
   {
      Copy& copy = copies.front();
      if (!copy.executed && copy.frame + MAX_COPY_FRAMES < frame)
      {
         read.missed++;
         copies.pop_front();
         continue;
      }
      if (!copy.executed || copy.frame == frame)
         break;
      ComPtr<ID3D11Device> device;
      ComPtr<ID3D11DeviceContext> context;
      copy.buffer->GetDevice(&device);
      device->GetImmediateContext(&context);
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      const HRESULT hr = context->Map(copy.buffer.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
      if (hr == DXGI_ERROR_WAS_STILL_DRAWING)
         break;
      if (SUCCEEDED(hr))
      {
         read.samples.emplace_back(copy.frame, ToSample({static_cast<const std::byte*>(mapped.pData), count * sizeof(uint32_t)}));
         context->Unmap(copy.buffer.Get(), 0);
      }
      else
         read.missed++;
      copies.pop_front();
   }
   read.waiting = std::move(copies);
   return read;
}
} // namespace

std::expected<void, std::string> Set(Definition definition)
{
   std::scoped_lock lock(mutex);
   auto slot = std::ranges::find_if(watches, [&](const Watch& watch) { return watch.id != 0 && watch.state.definition.name == definition.name; });
   if (slot == watches.end())
      slot = std::ranges::find(watches, uint64_t(0), &Watch::id);
   if (slot == watches.end())
      return std::unexpected(std::format("all {} watches are used: clear one", MAX_WATCHES));
   const size_t index = size_t(slot - watches.begin());
   Free(index);
   slot->id = next_id++;
   slot->state.definition = std::move(definition);
   used++;
   const Definition& set = slot->state.definition;
   if (set.source != Source::Value)
      Arm(index, set.hash, set.source == Source::ConstantBuffer ? int64_t(set.instance) : -1);
   return {};
}

uint32_t Clear(const std::optional<std::string>& name)
{
   std::scoped_lock lock(mutex);
   uint32_t cleared = 0;
   for (size_t i = 0; i < watches.size(); i++)
   {
      if (watches[i].id == 0 || (name && watches[i].state.definition.name != *name))
         continue;
      Free(i);
      cleared++;
   }
   return cleared;
}

std::vector<State> GetAll()
{
   std::scoped_lock lock(mutex);
   std::vector<State> states;
   for (const Watch& watch : watches)
   {
      if (watch.id != 0)
         states.push_back(watch.state);
   }
   return states;
}

bool ArmTrigger(uint32_t hash)
{
   std::scoped_lock lock(mutex);
   if (armed & (1u << TRIGGER))
      return false;
   Arm(TRIGGER, hash, -1);
   return true;
}

void DisarmTrigger()
{
   std::scoped_lock lock(mutex);
   armed &= ~(1u << TRIGGER);
}

uint32_t TakeTriggerDraws()
{
   return counters[TRIGGER].count.exchange(0);
}

void Update()
{
   if (used == 0)
      return;
   const uint64_t frame = Shaders::GetFrame();
   std::array<std::pair<uint64_t, std::deque<Copy>>, MAX_WATCHES> copies;
   std::array<uint32_t, MAX_WATCHES> counts = {};
   {
      std::scoped_lock lock(mutex);
      for (size_t i = 0; i < watches.size(); i++)
      {
         copies[i] = {watches[i].id, std::exchange(watches[i].copies, {})};
         counts[i] = watches[i].state.definition.count;
      }
   }
   std::array<ReadCopies, MAX_WATCHES> read;
   for (size_t i = 0; i < copies.size(); i++)
      read[i] = Read(std::move(copies[i].second), frame, counts[i]);

   std::scoped_lock lock(mutex);
   for (size_t i = 0; i < watches.size(); i++)
   {
      Watch& watch = watches[i];
      // Set again meanwhile
      if (watch.id == 0 || watch.id != copies[i].first)
         continue;
      State& state = watch.state;
      state.frames_watched++;
      const uint32_t draws = counters[i].count.exchange(0);
      switch (state.definition.source)
      {
      case Source::Draws: AddSample(state, frame, {.values = {double(draws)}}); break;
      case Source::Value:
         if (const std::optional<double> value = DevValues::Read(state.definition.value_name))
            AddSample(state, frame, {.values = {*value}});
         else
         {
            state.error = "the dev value isn't registered anymore";
            state.frames_missed++;
         }
         break;
      case Source::ConstantBuffer:
         state.frames_missed += read[i].missed;
         // Before the copies draws added since
         watch.copies.insert(watch.copies.begin(), std::make_move_iterator(read[i].waiting.begin()), std::make_move_iterator(read[i].waiting.end()));
         for (auto& [sample_frame, sample] : read[i].samples)
            AddSample(state, sample_frame, std::move(sample));
         for (auto& [sample_frame, sample] : watch.samples)
            AddSample(state, sample_frame, std::move(sample));
         watch.samples.clear();
         break;
      }
      // Another client's capture ends first
      if (state.definition.trace_on_hit && state.event_count != 0 && !Capture::IsCapturing())
      {
         Capture::Request();
         state.definition.trace_on_hit = false;
         state.trace_frame = frame + 1;
      }
   }
}

bool IsArmed()
{
   return armed.load(std::memory_order_relaxed) != 0;
}

std::vector<CbufferRead> CountCall(std::span<const Shaders::Database::Shader* const> shaders, Shaders::StageSet stages)
{
   std::vector<CbufferRead> reads;
   for (uint32_t bits = armed.load(std::memory_order_relaxed); bits != 0; bits &= bits - 1)
   {
      const size_t index = size_t(std::countr_zero(bits));
      DrawCounter& counter = counters[index];
      const uint32_t hash = counter.hash.load(std::memory_order_relaxed);
      for (size_t stage = 0; stage < shaders.size(); stage++)
      {
         if (!stages.Has(ShaderStage(stage)) || !shaders[stage] || shaders[stage]->hash != hash)
            continue;
         const uint32_t instance = counter.count.fetch_add(1, std::memory_order_relaxed);
         if (int64_t(instance) == counter.cbuffer_instance.load(std::memory_order_relaxed))
         {
            // Once a frame
            std::scoped_lock lock(mutex);
            if (const Watch& watch = watches[index]; watch.id != 0 && watch.state.definition.hash == hash)
               reads.push_back({watch.id, ShaderStage(stage), shaders[stage], watch.state.definition.slot, watch.state.definition.space});
         }
         break;
      }
   }
   return reads;
}

void AddCopy(uint64_t id, ID3D11DeviceContext* context, ID3D11Buffer* buffer, uint32_t first_constant)
{
   uint32_t offset = 0;
   uint32_t count = 0;
   {
      std::scoped_lock lock(mutex);
      Watch* watch = Find(id);
      if (!watch)
         return;
      if (watch->copies.size() >= MAX_COPIES)
      {
         // The GPU is that many frames behind
         watch->state.frames_missed++;
         return;
      }
      offset = watch->state.definition.offset;
      count = watch->state.definition.count;
   }
   D3D11_BUFFER_DESC desc = {};
   buffer->GetDesc(&desc);
   const uint64_t first_byte = uint64_t(first_constant) * 16 + uint64_t(offset) * sizeof(uint32_t);
   const uint32_t size = count * uint32_t(sizeof(uint32_t));
   if (first_byte + size > desc.ByteWidth)
      return AddMiss(id, std::format("the bound constant buffer ends before the watched range ({} bytes)", desc.ByteWidth));
   const bool deferred = context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED;
   Copy copy = {.frame = Shaders::GetFrame(), .deferred_context = deferred ? context : nullptr, .executed = !deferred};
   const D3D11_BUFFER_DESC staging_desc = {.ByteWidth = size, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ};
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   if (FAILED(device->CreateBuffer(&staging_desc, nullptr, &copy.buffer)))
      return AddMiss(id, "the staging buffer couldn't be created");
   const D3D11_BOX box = {.left = UINT(first_byte), .top = 0, .front = 0, .right = UINT(first_byte) + size, .bottom = 1, .back = 1};
   context->CopySubresourceRegion(copy.buffer.Get(), 0, 0, 0, 0, buffer, 0, &box);
   std::scoped_lock lock(mutex);
   if (Watch* watch = Find(id))
      watch->copies.push_back(std::move(copy));
}

void AddContents(uint64_t id, std::span<const std::byte> contents)
{
   const uint64_t frame = Shaders::GetFrame();
   std::scoped_lock lock(mutex);
   Watch* watch = Find(id);
   if (!watch)
      return;
   const size_t first = size_t(watch->state.definition.offset) * sizeof(uint32_t);
   const size_t size = size_t(watch->state.definition.count) * sizeof(uint32_t);
   if (first + size > contents.size())
   {
      watch->state.error = std::format("the bound constant buffer ends before the watched range ({} bytes)", contents.size());
      watch->state.frames_missed++;
      return;
   }
   watch->samples.emplace_back(frame, ToSample(contents.subspan(first, size)));
}

void AddMiss(uint64_t id, std::string error)
{
   std::scoped_lock lock(mutex);
   if (Watch* watch = Find(id))
   {
      watch->state.error = std::move(error);
      watch->state.frames_missed++;
   }
}

void FinishCommandList(const ID3D11DeviceContext* context, const ID3D11CommandList* command_list)
{
   std::scoped_lock lock(mutex);
   for (Watch& watch : watches)
   {
      for (Copy& copy : watch.copies)
      {
         if (copy.deferred_context == context && !copy.command_list && !copy.executed)
            copy.command_list = command_list;
      }
   }
}

void MergeCommandList(ID3D11DeviceContext* context, const ID3D11CommandList* command_list)
{
   // A list executed into another deferred context is recorded by that one now
   const bool immediate = context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
   std::scoped_lock lock(mutex);
   for (Watch& watch : watches)
   {
      for (Copy& copy : watch.copies)
      {
         if (copy.executed || copy.command_list != command_list)
            continue;
         copy.executed = immediate;
         copy.deferred_context = immediate ? nullptr : context;
         copy.command_list = nullptr;
      }
   }
}
} // namespace Watches
} // namespace Trace
} // namespace Luma
#endif
