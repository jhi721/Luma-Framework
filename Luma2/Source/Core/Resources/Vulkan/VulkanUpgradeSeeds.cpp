#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Display/Swapchain.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/Vulkan/VulkanKnownImages.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

// Upgrades by shader output (Chains::Seed) and by chain (Chains::Mode). An image can't change its format once the game has it, and what is done
// with it is only known later: a seed's draw, or a copy or a draw from an upgraded image, teaches Luma how the game makes that image, and the
// images made like it are upgraded from then on. Kept in a file, so from the next start on it's all of them.
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace {
enum class Kind : uint32_t
{
   Target, // A seed draws to it
   Storage, // A seed writes to it
   Copy, // Of an upgraded image
   Draw, // Or a dispatch, that reads one
};

// What an image to upgrade is made like, as the game asked
struct Output
{
   Kind kind = Kind::Target;
   uint32_t shader_hash = 0;
   uint32_t slot = 0;
   Made made;
};

// Bump when Output's layout changes, or Made's
constexpr uint32_t OUTPUTS_VERSION = 2;

// A game that makes them in ever new sizes
constexpr size_t MAX_OUTPUTS = 256;

// Of the process: a device made again goes on with them. Never held with another lock.
std::mutex outputs_mutex;
std::vector<Output> outputs;
bool outputs_loaded = false;
std::mutex file_mutex; // The jobs that save, `outputs_mutex` can be taken inside

bool AreSame(VkExtent2D a, VkExtent2D b)
{
   return a.width == b.width && a.height == b.height;
}

// `size` is to `swapchain` what the output was to the one then
bool Follows(const Made& output, VkExtent2D size, VkExtent2D swapchain)
{
   if (output.swapchain_size.width == 0 || output.swapchain_size.height == 0 || swapchain.width == 0 || swapchain.height == 0)
      return false;
   const auto is_near = [](uint32_t value, uint32_t then, uint32_t now, uint32_t made) {
      // However the game rounds
      return std::abs(double(made) - double(value) * now / then) <= 1.0;
   };
   return is_near(output.size.width, output.swapchain_size.width, swapchain.width, size.width) && is_near(output.size.height, output.swapchain_size.height, swapchain.height, size.height);
}

// Color only, and only where 16 bit floats hold what the game's format does
bool CanUpgrade(VkFormat format)
{
   using namespace Utils::Format::DXGI;
   const DXGI_FORMAT described = Utils::Format::Vulkan::ToDXGI(format);
   switch (described)
   {
   case DXGI_FORMAT_UNKNOWN:
   case DXGI_FORMAT_R16G16B16A16_FLOAT:
   case DXGI_FORMAT_R32_FLOAT:
   case DXGI_FORMAT_R32G32_FLOAT: return false;
   default: return !IsDepthStencil(described) && !IsInteger(described) && !IsBlockCompressed(described) && GetBitsPerPixel(described) <= 64;
   }
}

std::filesystem::path GetPath()
{
   return System::Paths::GetCache() / L"Vulkan" / L"ShaderOutputs.bin";
}

bool IsChained(Kind kind)
{
   return kind == Kind::Copy || kind == Kind::Draw;
}

// Its chain can be turned off meanwhile
bool IsActive(const Output& output)
{
   return !IsChained(output.kind) || Chains::GetMode() >= (output.kind == Kind::Copy ? Chains::Mode::Direct : Chains::Mode::DirectAndIndirect);
}

bool IsSeeded(const Output& output)
{
   const Chains::Seed* seed = Chains::FindSeed(output.shader_hash);
   return seed && std::ranges::contains(output.kind == Kind::Target ? seed->rtv_slots : seed->uav_slots, output.slot);
}

void Load()
{
   std::scoped_lock lock(outputs_mutex);
   if (std::exchange(outputs_loaded, true))
      return;
   const KnownImages<Output> known = ReadKnownImages<Output>(GetPath(), OUTPUTS_VERSION, MAX_OUTPUTS);
   if (known.header.version == 0)
      return;
   const bool same_rules = known.header.rules == GetRulesHash();
   for (const Output& output : known.entries)
   {
      // The game's seeds may be others now
      if (CanUpgrade(output.made.format) && (IsChained(output.kind) ? same_rules : IsSeeded(output)))
         outputs.push_back(output);
   }
   Log::Info("Upgrades: {} kinds of images are known as the output of the game's shaders or copies", outputs.size());
}

void Save()
{
   std::scoped_lock file_lock(file_mutex);
   std::vector<Output> saved;
   {
      std::scoped_lock lock(outputs_mutex);
      saved = outputs;
   }
   WriteKnownImages(GetPath(), {OUTPUTS_VERSION, GetRulesHash()}, saved);
}

std::string_view GetVerb(Kind kind)
{
   switch (kind)
   {
   case Kind::Target: return "draws to";
   case Kind::Storage: return "writes to";
   case Kind::Copy: return "copies an upgraded image to";
   default: return "reads an upgraded image for";
   }
}

// Whether that was news
bool Learn(DeviceState& state, Kind kind, uint32_t shader_hash, uint32_t slot, const Image& image)
{
   // In place already, or the swapchain's, which has a rule of its own
   if (image.HasOtherFormat() || image.swapchain)
      return false;
   if (!CanUpgrade(image.format.game))
   {
      LogOnce(state, std::format("0x{:08X} {} a {}x{} image of VkFormat {}, which isn't one Luma upgrades", shader_hash, GetVerb(kind), image.game_extent.width, image.game_extent.height, uint32_t(image.format.game)));
      return false;
   }
   const Output output = {
      .kind = kind,
      .shader_hash = shader_hash,
      .slot = slot,
      .made = DescribeMade(state, image),
   };
   {
      std::scoped_lock lock(outputs_mutex);
      const auto is_known = [&](const Output& known) {
         // For a chain it's enough that something upgrades it
         const bool same = IsChained(kind) ? IsActive(known) : known.kind == kind && known.shader_hash == shader_hash && known.slot == slot;
         return same && AreAlike(known.made, output.made) && AreSame(known.made.size, output.made.size);
      };
      if (outputs.size() >= MAX_OUTPUTS || std::ranges::any_of(outputs, is_known))
         return false;
      outputs.push_back(output);
   }
   Log::Info("Upgrades: {} {} a {}x{} image of VkFormat {}. It and those made like it are upgraded when the game makes them again, at the latest with its next start",
      kind == Kind::Copy ? std::string("the game") : std::format("0x{:08X}", shader_hash), GetVerb(kind), output.made.size.width, output.made.size.height, uint32_t(output.made.format));
   System::Jobs::Queue("Saving shader outputs", Save, [] { return System::Jobs::Outcome(); }, System::Jobs::Priority::Low);
   return true;
}

// Whether a chain could still upgrade it
bool IsCandidate(const Image& image)
{
   return !image.HasOtherFormat() && !image.swapchain && image.tiling == VK_IMAGE_TILING_OPTIMAL && !image.learned.load(std::memory_order_relaxed) && CanUpgrade(image.format.game);
}

// As the D3D chains decide it
bool LearnChained(DeviceState& state, Kind kind, uint32_t shader_hash, const Image& source, const Image& target)
{
   if (!IsCandidate(target) || !Chains::CanPropagate(Describe(source, source.format.real), Describe(target, target.format.game), GetRules().aspect_ratio_pixel_threshold))
      return false;
   const bool news = Learn(state, kind, shader_hash, 0, target);
   target.learned.store(true, std::memory_order_relaxed);
   return news;
}

bool Reads(const Shaders::Database::Shader& shader, const Tracking::Vulkan::Visited& visited)
{
   using Shaders::Container::BindingType;
   const BindingType type = visited.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? BindingType::UnorderedAccess : BindingType::ShaderResource;
   return !shader.bindings.found || Shaders::Container::Declares(shader.bindings, type, visited.space, visited.slot);
}

const std::shared_ptr<Learned>& GetLearned(Recording& recording)
{
   if (!recording.learned)
      recording.learned = std::make_shared<Learned>();
   return recording.learned;
}

struct Bound
{
   uint32_t slot = 0;
   bool storage = false;
   VkImage image = VK_NULL_HANDLE;
};

// What a call of the scaling window tells about the sizes: a seed's storage images, or the ones it writes from a scaled one
void LearnScales(const DeviceDispatch& dispatch, DeviceState& state, const LearningCall& call, const Chains::Seed* seed, std::span<const Bound> bound)
{
   const bool compute = call.shader->stage == ShaderStage::Compute;
   std::vector<std::shared_ptr<const Image>> targets = call.scale_targets, sources;
   for (const Bound& descriptor : bound)
   {
      std::shared_ptr<const Image> image = FindImage(state, descriptor.image);
      if (!image)
         continue;
      if (descriptor.storage && compute && seed && seed->scale && std::ranges::contains(seed->uav_slots, descriptor.slot))
         call.learned->seed |= LearnScale(dispatch, state, *image, {Chains::OriginKind::Seed, call.shader->hash});
      else if (descriptor.storage && compute && !seed && MayScale(dispatch, state, *image))
         targets.push_back(image);
      sources.push_back(std::move(image));
   }
   for (const std::shared_ptr<const Image>& source : sources)
   {
      for (const std::shared_ptr<const Image>& target : targets)
      {
         if (source != target)
            call.learned->propagated |= LearnScaleFromCall(dispatch, state, call.shader->hash, *source, *target);
      }
   }
}

void LearnFromCall(const DeviceDispatch& dispatch, DeviceState& state, const LearningCall& call)
{
   const Chains::Seed* seed = Chains::FindSeed(call.shader->hash);
   const bool compute = call.shader->stage == ShaderStage::Compute;
   std::vector<Bound> bound;
   Tracking::Vulkan::VisitDescriptors(*dispatch.objects, call.descriptors, call.shader->stage, std::nullopt, [&](const Tracking::Vulkan::Visited& visited) {
      const std::shared_ptr<const Tracking::Vulkan::ImageView>& view = visited.descriptor.image;
      if (view && view->image && Reads(*call.shader, visited))
         bound.push_back({visited.slot, visited.type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, view->image->handle});
   });
   if (call.scales)
      LearnScales(dispatch, state, call, seed, bound);
   std::vector<std::pair<uint32_t, std::shared_ptr<const Image>>> written;
   std::vector<std::shared_ptr<const Image>> sources;
   for (const Bound& descriptor : bound)
   {
      if (std::shared_ptr<const Image> upgraded = seed ? nullptr : state.images.Find(descriptor.image); upgraded && upgraded->HasOtherFormat())
         sources.push_back(std::move(upgraded));
      else if (descriptor.storage && (seed ? std::ranges::contains(seed->uav_slots, descriptor.slot) : compute))
      {
         if (std::shared_ptr<const Image> plain = FindInGameFormat(state, descriptor.image))
            written.emplace_back(descriptor.slot, std::move(plain));
      }
   }
   if (seed)
   {
      for (const auto& [slot, image] : written)
         call.learned->seed |= Learn(state, Kind::Storage, call.shader->hash, slot, *image);
      return;
   }
   for (const std::shared_ptr<const Image>& source : sources)
   {
      for (const auto& [slot, image] : written)
         call.learned->propagated |= LearnChained(state, Kind::Draw, call.shader->hash, *source, *image);
      for (const std::shared_ptr<const Image>& image : call.targets)
         call.learned->propagated |= LearnChained(state, Kind::Draw, call.shader->hash, *source, *image);
   }
}

// What the pass's draws write that a chain could upgrade
const std::vector<std::shared_ptr<const Image>>& GetCandidates(const DeviceState& state, Recording& recording, const Tracking::Vulkan::CommandBuffer::State& bound)
{
   if (recording.candidates_pass != bound.pass_order)
   {
      recording.candidates_pass = bound.pass_order;
      recording.candidates.clear();
      for (const Tracking::Vulkan::Attachment& target : bound.targets.colors)
      {
         if (std::shared_ptr<const Image> image = FindImage(state, target.view.get()); image && !image->HasOtherFormat())
            recording.candidates.push_back(std::move(image));
      }
   }
   std::erase_if(recording.candidates, [](const std::shared_ptr<const Image>& image) { return !IsCandidate(*image); });
   return recording.candidates;
}

template <typename Info>
uint32_t GetAttachment(const Info& info, uint32_t subpass, uint32_t slot)
{
   return subpass < info.subpassCount && slot < info.pSubpasses[subpass].colorAttachmentCount ? info.pSubpasses[subpass].pColorAttachments[slot].attachment : VK_ATTACHMENT_UNUSED;
}

// The bound pipeline draws in the pass the recording is in
void LearnFromPass(DeviceState& state, Recording& recording)
{
   const std::shared_ptr<const SeedPipeline> seed = state.seed_pipelines.Find(recording.pipeline);
   // Bound ahead of its own pass
   if (!seed || seed->game_pass != (recording.render_pass ? recording.render_pass->game_pass : nullptr) || !Mirrors::AreUpgradesOn())
      return;
   for (const uint8_t slot : seed->slots)
   {
      uint32_t attachment = slot;
      if (recording.render_pass)
      {
         std::scoped_lock lock(recording.render_pass->mutex);
         attachment = recording.render_pass->extended ? GetAttachment(recording.render_pass->info2, seed->subpass, slot) : GetAttachment(recording.render_pass->info, seed->subpass, slot);
      }
      if (attachment < recording.targets.size() && recording.targets[attachment])
         GetLearned(recording)->seed |= Learn(state, Kind::Target, seed->shader_hash, slot, *recording.targets[attachment]->image);
   }
}
} // namespace

Made DescribeMade(const DeviceState& state, const Image& image)
{
   return {
      .format = image.format.game,
      .usage = image.game_usage,
      .flags = image.game_flags,
      .type = image.type,
      .mips = image.mips,
      .layers = image.layers,
      .samples = image.samples,
      .size = {image.game_extent.width, image.game_extent.height},
      .swapchain_size = state.swapchain_size.load(std::memory_order_relaxed),
   };
}

Made DescribeMade(const DeviceState& state, const VkImageCreateInfo& info)
{
   return {
      .format = info.format,
      .usage = info.usage,
      .flags = info.flags,
      .type = info.imageType,
      .mips = info.mipLevels,
      .layers = info.arrayLayers,
      .samples = info.samples,
      .size = {info.extent.width, info.extent.height},
      .swapchain_size = state.swapchain_size.load(std::memory_order_relaxed),
   };
}

bool AreAlike(const Made& a, const Made& b)
{
   return a.format == b.format && a.usage == b.usage && a.flags == b.flags && a.type == b.type && a.mips == b.mips && a.layers == b.layers && a.samples == b.samples;
}

bool AreSameSize(const Made& known, const Made& made)
{
   return AreSame(known.size, made.size) || Follows(known, made.size, made.swapchain_size);
}

uint32_t GetRulesHash()
{
   const Rules& rules = GetRules();
   std::vector<uint32_t> values;
   for (const std::vector<DXGI_FORMAT>* formats : {&rules.formats, &rules.depth_formats})
   {
      std::vector<uint32_t> sorted;
      for (const DXGI_FORMAT format : *formats)
         sorted.push_back(uint32_t(format));
      std::ranges::sort(sorted);
      values.push_back(uint32_t(sorted.size()));
      values.append_range(sorted);
   }
   values.insert(values.end(), {uint32_t(rules.srgb_views), uint32_t(rules.size_filters), rules.aspect_ratio_pixel_threshold, rules.lut.size, uint32_t(rules.lut.dimensions), uint32_t(Display::Swapchain::UpgradesBuffer())});
   for (const float ratio : rules.custom_aspect_ratios)
      values.push_back(std::bit_cast<uint32_t>(ratio));
   for (const Math::uint2 size : rules.custom_sizes)
      values.insert(values.end(), {size.x, size.y});
   std::map<uint32_t, const Chains::Seed*> seeds;
   for (const auto& [hash, seed] : Chains::GetOptions().seeds)
      seeds.emplace(hash, &seed);
   for (const auto& [hash, seed] : seeds)
   {
      values.insert(values.end(), {hash, uint32_t(seed->rtv_slots.size())});
      values.append_range(seed->rtv_slots);
      values.append_range(seed->uav_slots);
   }
   return HashValues(values);
}

std::shared_ptr<const Image> FindImage(const DeviceState& state, VkImage image)
{
   std::shared_ptr<const Image> found = state.plain_images.Find(image);
   return found ? found : state.images.Find(image);
}

std::shared_ptr<const Image> FindImage(const DeviceState& state, const Tracking::Vulkan::ImageView* view)
{
   return view && view->image ? FindImage(state, view->image->handle) : nullptr;
}

std::shared_ptr<const Image> FindInGameFormat(const DeviceState& state, VkImage image)
{
   std::shared_ptr<const Image> found = FindImage(state, image);
   return found && !found->HasOtherFormat() ? found : nullptr;
}

void PrepareSeeds(DeviceState& state)
{
   const Chains::Options& options = Chains::GetOptions();
   const auto have = [&](std::vector<uint8_t> Chains::Seed::* slots) { return std::ranges::any_of(options.seeds, [&](const auto& seed) { return !(seed.second.*slots).empty(); }); };
   state.has_seeds = have(&Chains::Seed::rtv_slots);
   state.follows_calls = Chains::NeedsVulkanCalls() || state.scales;
   if (state.has_seeds || options.mode >= Chains::Mode::DirectAndIndirect)
      state.learned_usages |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
   if (state.follows_calls)
      state.learned_usages |= VK_IMAGE_USAGE_STORAGE_BIT;
   if (options.mode >= Chains::Mode::Direct)
      state.learned_usages |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   if (state.scales)
      state.learned_usages |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   if (state.learned_usages == 0)
      return;
   Load();
   // The passes are followed from the start
   state.active = true;
}

std::vector<VkFormat> GetLearnedFormats()
{
   std::vector<VkFormat> formats;
   std::scoped_lock lock(outputs_mutex);
   for (const Output& output : outputs)
      formats.push_back(output.made.format);
   return formats;
}

uint32_t GetLearnedCount()
{
   std::scoped_lock lock(outputs_mutex);
   return uint32_t(outputs.size());
}

bool MayLearn(const DeviceState& state, VkFormat format, VkImageUsageFlags game_usage)
{
   const VkImageUsageFlags usages = game_usage & state.learned_usages;
   // A target of any format: the log says why a seed's isn't upgraded
   return usages != 0 && (state.scales || (usages & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) || CanUpgrade(format));
}

std::optional<Chains::Origin> FindLearned(const DeviceState& state, const VkImageCreateInfo& info)
{
   if (!(info.usage & state.learned_usages) || info.tiling != VK_IMAGE_TILING_OPTIMAL)
      return std::nullopt;
   const Made made = DescribeMade(state, info);
   std::scoped_lock lock(outputs_mutex);
   const auto it = std::ranges::find_if(outputs, [&](const Output& output) {
      return IsActive(output) && AreAlike(output.made, made) && AreSameSize(output.made, made);
   });
   if (it == outputs.end())
      return std::nullopt;
   const Chains::OriginKind kind = it->kind == Kind::Copy ? Chains::OriginKind::DirectChain : (it->kind == Kind::Draw ? Chains::OriginKind::IndirectChain : Chains::OriginKind::Seed);
   return Chains::Origin{kind, it->shader_hash};
}

void LearnFromCopy(DeviceState& state, const Image& source, VkImage target)
{
   if (const std::shared_ptr<const Image> plain = Mirrors::AreUpgradesOn() ? FindInGameFormat(state, target) : nullptr)
      LearnChained(state, Kind::Copy, 0, source, *plain);
}

bool FollowsCalls(const DeviceDispatch& dispatch)
{
   return dispatch.upgrades && dispatch.upgrades->follows_calls;
}

void OnCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute)
{
   DeviceState& state = *dispatch.upgrades;
   Recording* recording = Mirrors::AreUpgradesOn() ? FindRecording(state, command_buffer) : nullptr;
   const Tracking::Vulkan::CommandBuffer* followed = recording ? Tracking::Vulkan::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   const Tracking::Vulkan::Pipeline* pipeline = followed ? followed->state.pipelines[compute].get() : nullptr;
   const Shaders::Database::Shader* shader = pipeline ? pipeline->shaders[size_t(compute ? ShaderStage::Compute : ShaderStage::Pixel)] : nullptr;
   if (!shader)
      return;
   const Tracking::Vulkan::CommandBuffer::State& bound = followed->state;
   const bool scales = state.scales && IsScaling(dispatch, state);
   Recording::Call call = {bound.pipelines[compute], bound.set_order, bound.pass_order, scales};
   // With descriptor heaps the push data chooses them too
   if (recording->calls[compute] == call && !pipeline->uses_heaps)
      return;
   recording->calls[compute] = std::move(call);
   const Chains::Seed* seed = Chains::FindSeed(shader->hash);
   if (scales && seed && seed->scale && !compute)
   {
      for (const uint8_t slot : seed->rtv_slots)
      {
         const Tracking::Vulkan::ImageView* view = slot < bound.targets.colors.size() ? bound.targets.colors[slot].view.get() : nullptr;
         if (const std::shared_ptr<const Image> image = FindImage(state, view))
            GetLearned(*recording)->seed |= LearnScale(dispatch, state, *image, {Chains::OriginKind::Seed, shader->hash});
      }
   }
   if (seed ? seed->uav_slots.empty() : Chains::GetMode() < Chains::Mode::DirectAndIndirect)
      return;
   LearningCall learning = {.shader = shader, .scales = scales};
   if (!seed && !compute)
   {
      learning.targets = GetCandidates(state, *recording, bound);
      for (const Tracking::Vulkan::Attachment& target : std::span(bound.targets.colors).first(scales ? bound.targets.colors.size() : 0))
      {
         if (std::shared_ptr<const Image> image = FindImage(state, target.view.get()); image && MayScale(dispatch, state, *image))
            learning.scale_targets.push_back(std::move(image));
      }
      if (learning.targets.empty() && learning.scale_targets.empty())
         return;
   }
   learning.descriptors = Tracking::Vulkan::GetBound(bound, compute);
   learning.learned = GetLearned(*recording);
   if (Tracking::Vulkan::AreInMemory(learning.descriptors))
      recording->calls_in_memory.push_back(std::move(learning));
   else
      LearnFromCall(dispatch, state, learning);
}

std::shared_ptr<const Learned> TakeLearned(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Recording* recording = dispatch.upgrades && dispatch.upgrades->learned_usages != 0 ? FindRecording(*dispatch.upgrades, command_buffer) : nullptr;
   return recording ? std::exchange(recording->learned, nullptr) : nullptr;
}

void OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers)
{
   DeviceState& state = *dispatch.upgrades;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      Recording* recording = FindRecording(state, command_buffer);
      if (!recording || recording->calls_in_memory.empty())
         continue;
      for (const LearningCall& call : std::exchange(recording->calls_in_memory, {}))
         LearnFromCall(dispatch, state, call);
   }
}

void AddSeedPipeline(DeviceState& state, VkPipeline pipeline, uint32_t shader_hash, uint32_t subpass, const std::string* game_pass)
{
   const Chains::Seed* seed = state.has_seeds ? Chains::FindSeed(shader_hash) : nullptr;
   if (seed && !seed->rtv_slots.empty())
      state.seed_pipelines.Add(pipeline, std::make_shared<SeedPipeline>(shader_hash, seed->rtv_slots, subpass, game_pass));
}

void RemoveSeedPipeline(DeviceState& state, VkPipeline pipeline)
{
   if (state.has_seeds)
      state.seed_pipelines.Remove(pipeline);
}

void EnterPass(DeviceState& state, Recording& recording, std::shared_ptr<RenderPass> render_pass, std::vector<std::shared_ptr<const ImageView>> targets)
{
   if (!state.has_seeds)
      return;
   recording.in_pass = true;
   recording.render_pass = std::move(render_pass);
   recording.targets = std::move(targets);
   // One bound in the last pass was for that: most games bind again what they draw with
   if (recording.pipeline != VK_NULL_HANDLE && !std::exchange(recording.used_in_pass, true))
      LearnFromPass(state, recording);
}

void LeavePass(Recording& recording)
{
   recording.in_pass = false;
   recording.render_pass = nullptr;
   recording.targets.clear();
}

void OnBindSeed(DeviceState& state, Recording& recording)
{
   if (!state.has_seeds)
      return;
   // Luma's own, for the formats of the pass: the game's bind was before it
   if (std::exchange(recording.rebinds, false))
      return;
   recording.used_in_pass = recording.in_pass;
   if (recording.in_pass)
      LearnFromPass(state, recording);
}
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
