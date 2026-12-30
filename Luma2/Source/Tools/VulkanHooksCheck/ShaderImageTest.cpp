// What the detours of VulkanShaderHooks.cpp and VulkanImageHooks.cpp do in the cases Check.py can't see, without a device: results that aren't VK_SUCCESS, the retries
// down to the game's own version, null handles, Luma's own calls, a device whose objects aren't followed, and the order around the driver.
// They are the real ones with their handlers, the driver and the features are fakes that note each call. Exit code: the failures.

#include <array>
#include <cstdio>
#include <cstring>
#include <deque>
#include <format>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Fakes.hpp"
#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Hooks/Vulkan/VulkanAddressExtension.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanSamplers.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Shaders/ShaderPatching.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#if DEVELOPMENT
#include "Profile/HitchRecorder.hpp"
#include "Trace/Vulkan/VulkanMemoryStats.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#endif

using namespace Luma;
using Hooks::Vulkan::DeviceDispatch;

namespace {
// What the driver answers a call, the next one of the queue or VK_SUCCESS with all it was asked for
struct Answer
{
   VkResult result = VK_SUCCESS;
   uint32_t made = 0; // A bit for each of the pipelines or shaders
};

// Set by each case
struct Fake
{
   std::deque<Answer> answers;
   bool is_known = true; // Luma saw the device
   bool is_luma = false; // Its own call
   bool keeps = false; // The variants and Live keep what the game destroys
   bool upgrades_image = false;
   bool fits = true;
   bool copyable = false; // Images get one more usage
   bool edits = false; // The game's module changes the create infos
   bool scales = false; // PipelineRequest has something to change
   bool patches = false; // The features change the shaders
   bool follows_view = true;
   bool has_pass = true;
   bool records = false; // The hitch recorder
} fake;

std::string told;
std::optional<Hooks::Scope::Guard> luma_scope; // Around a call of Luma's own
const void* recorded_caller = nullptr;

template <typename... Values>
void Tell(std::format_string<Values...> format, Values&&... values)
{
   told += (told.empty() ? "" : " ") + std::format(format, std::forward<Values>(values)...);
}

Answer TakeAnswer(uint32_t count = 1)
{
   if (fake.answers.empty())
      return {VK_SUCCESS, (1u << count) - 1};
   const Answer answer = fake.answers.front();
   fake.answers.pop_front();
   return answer;
}

// `game`: the marks each one adds to the game's flags show whose version the driver got
constexpr uint32_t GAME = 1, EVENT = 2, SCALED = 4, PATCHED_POSITION = 8, PATCHED_INLINE = 16;
constexpr uint32_t SPIRV_MAGIC = 0x07230203;
constexpr size_t EXTENSION_VENDOR = 7 * sizeof(uint32_t); // In the bytes of MakeAddressCode
constexpr VkFormat UPGRADED = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat GAME_FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkImageUsageFlags READABLE = VK_IMAGE_USAGE_TRANSFER_SRC_BIT, COPYABLE = VK_IMAGE_USAGE_TRANSFER_DST_BIT, GAME_USAGE = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

std::string Show(const VkImageCreateInfo& info)
{
   return std::format("{}{}{}{}{}", info.format == UPGRADED ? "upgraded" : "game", info.usage & READABLE ? "+readable" : "", info.usage & COPYABLE ? "+copyable" : "", info.mipLevels > 1 ? "+edited" : "",
      info.usage & GAME_USAGE ? "" : "?");
}

template <typename Made>
VkResult Create(std::string_view name, Made* made, std::string_view with)
{
   const Answer answer = TakeAnswer();
   *made = answer.result == VK_SUCCESS ? Make<Made>(7) : Made(VK_NULL_HANDLE);
   Tell("driver.{}({})", name, with);
   return answer.result;
}

template <typename Made>
VkResult CreateSeveral(std::string_view name, uint32_t count, Made* made, std::string_view with)
{
   const Answer answer = TakeAnswer(count);
   for (uint32_t i = 0; i < count; i++)
      made[i] = answer.made >> i & 1 ? Make<Made>(10 + i) : Made(VK_NULL_HANDLE);
   Tell("driver.{}({})", name, with);
   return answer.result;
}

template <typename Handle>
void Destroy(std::string_view name, Handle handle)
{
   Tell("driver.{}({})", name, Id(handle));
}

// A module that names SPV_EXT_physical_storage_buffer or SPV_KHR_physical_storage_buffer, as shaders with buffer addresses do
std::vector<uint32_t> MakeAddressCode(std::string_view name)
{
   std::vector<uint32_t> code = {SPIRV_MAGIC, 0x10300, 0, 1, 0, 9 << 16 | 10, 0, 0, 0, 0, 0, 0, 0, 0, 3 << 16 | 14, 5348, 1};
   std::memcpy(&code[6], name.data(), name.size());
   return code;
}

// The first number, or whose extension a module of MakeAddressCode names
std::string ShowCode(const uint32_t* code)
{
   return code[0] == SPIRV_MAGIC ? std::string(reinterpret_cast<const char*>(code) + EXTENSION_VENDOR, 3) : std::to_string(code[0]);
}

std::string ShowCode(const Shaders::Spirv::Code& code)
{
   return ShowCode(reinterpret_cast<const uint32_t*>(code.GetBytecode().data()));
}

std::string ShowStage(const VkPipelineShaderStageCreateInfo& stage)
{
   const auto* const code = Utils::Vulkan::FindInChain<VkShaderModuleCreateInfo>(stage.pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
   return std::to_string(stage.flags) + (code && code->pCode[0] == SPIRV_MAGIC ? ":" + ShowCode(code->pCode) : "");
}

std::string ShowMarks(const VkGraphicsPipelineCreateInfo& info)
{
   std::string marks = std::to_string(info.flags);
   for (uint32_t i = 0; i < info.stageCount; i++)
      marks += "/" + ShowStage(info.pStages[i]);
   return info.pDynamicState ? marks + "d" : marks;
}

void SetDriver()
{
   Hooks::Vulkan::DeviceFunctions& functions = device.functions;
   functions.CreateShaderModule = [](VkDevice, const VkShaderModuleCreateInfo* info, const VkAllocationCallbacks*, VkShaderModule* module) {
      return Create("CreateShaderModule", module, std::format("{} of {}", ShowCode(info->pCode), info->codeSize));
   };
   functions.DestroyShaderModule = [](VkDevice, VkShaderModule module, const VkAllocationCallbacks*) { Destroy("DestroyShaderModule", module); };
   functions.GetShaderModuleCreateInfoIdentifierEXT = [](VkDevice, const VkShaderModuleCreateInfo* info, VkShaderModuleIdentifierEXT* identifier) {
      identifier->identifierSize = 2;
      identifier->identifier[0] = 'i';
      identifier->identifier[1] = 'd';
      Tell("driver.GetIdentifier({})", ShowCode(info->pCode));
   };
   functions.CreateGraphicsPipelines = [](VkDevice, VkPipelineCache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks*, VkPipeline* pipelines) {
      std::string marks;
      for (uint32_t i = 0; i < count; i++)
         marks += (i ? "," : "") + ShowMarks(infos[i]);
      return CreateSeveral("CreateGraphicsPipelines", count, pipelines, marks);
   };
   functions.CreateComputePipelines = [](VkDevice, VkPipelineCache, uint32_t count, const VkComputePipelineCreateInfo* infos, const VkAllocationCallbacks*, VkPipeline* pipelines) {
      std::string marks;
      for (uint32_t i = 0; i < count; i++)
         marks += std::format("{}{}/{}", i ? "," : "", infos[i].flags, ShowStage(infos[i].stage));
      return CreateSeveral("CreateComputePipelines", count, pipelines, marks);
   };
   functions.DestroyPipeline = [](VkDevice, VkPipeline pipeline, const VkAllocationCallbacks*) { Destroy("DestroyPipeline", pipeline); };
   functions.CreateDescriptorSetLayout = [](VkDevice, const VkDescriptorSetLayoutCreateInfo* info, const VkAllocationCallbacks*, VkDescriptorSetLayout* layout) {
      return Create("CreateDescriptorSetLayout", layout, std::to_string(info->flags));
   };
   functions.DestroyDescriptorSetLayout = [](VkDevice, VkDescriptorSetLayout layout, const VkAllocationCallbacks*) { Destroy("DestroyDescriptorSetLayout", layout); };
   functions.CreatePipelineLayout = [](VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* layout) { return Create("CreatePipelineLayout", layout, ""); };
   functions.DestroyPipelineLayout = [](VkDevice, VkPipelineLayout layout, const VkAllocationCallbacks*) { Destroy("DestroyPipelineLayout", layout); };
   functions.CreateShadersEXT = [](VkDevice, uint32_t count, const VkShaderCreateInfoEXT* infos, const VkAllocationCallbacks*, VkShaderEXT* shaders) {
      std::string codes;
      for (uint32_t i = 0; i < count; i++)
         codes += std::format("{}{}", i ? "," : "", ShowCode(static_cast<const uint32_t*>(infos[i].pCode)));
      return CreateSeveral("CreateShadersEXT", count, shaders, codes);
   };
   functions.DestroyShaderEXT = [](VkDevice, VkShaderEXT shader, const VkAllocationCallbacks*) { Destroy("DestroyShaderEXT", shader); };
   functions.CreateRayTracingPipelinesKHR = [](VkDevice, VkDeferredOperationKHR, VkPipelineCache, uint32_t count, const VkRayTracingPipelineCreateInfoKHR*, const VkAllocationCallbacks*,
                                               VkPipeline* pipelines) { return CreateSeveral("CreateRayTracingPipelines", count, pipelines, ""); };
   functions.GetDeferredOperationResultKHR = [](VkDevice, VkDeferredOperationKHR) {
      Tell("driver.GetDeferredOperationResult");
      return TakeAnswer().result;
   };
   functions.CreateImage = [](VkDevice, const VkImageCreateInfo* info, const VkAllocationCallbacks*, VkImage* image) { return Create("CreateImage", image, Show(*info)); };
   functions.GetDeviceImageMemoryRequirements = [](VkDevice, const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* requirements) {
      requirements->memoryRequirements.size = 64;
      Tell("driver.GetRequirements({})", Show(*info->pCreateInfo));
   };
   functions.DestroyImage = [](VkDevice, VkImage image, const VkAllocationCallbacks*) { Destroy("DestroyImage", image); };
   functions.CreateImageView = [](VkDevice, const VkImageViewCreateInfo* info, const VkAllocationCallbacks*, VkImageView* view) {
      return Create("CreateImageView", view, info->format == UPGRADED ? "upgraded" : "game");
   };
   functions.DestroyImageView = [](VkDevice, VkImageView view, const VkAllocationCallbacks*) { Destroy("DestroyImageView", view); };
   functions.CreateRenderPass = [](VkDevice, const VkRenderPassCreateInfo*, const VkAllocationCallbacks*, VkRenderPass* pass) { return Create("CreateRenderPass", pass, ""); };
   functions.CreateRenderPass2 = [](VkDevice, const VkRenderPassCreateInfo2*, const VkAllocationCallbacks*, VkRenderPass* pass) { return Create("CreateRenderPass2", pass, ""); };
   functions.DestroyRenderPass = [](VkDevice, VkRenderPass pass, const VkAllocationCallbacks*) { Destroy("DestroyRenderPass", pass); };
   functions.CreateFramebuffer = [](VkDevice, const VkFramebufferCreateInfo* info, const VkAllocationCallbacks*, VkFramebuffer* framebuffer) {
      return Create("CreateFramebuffer", framebuffer, std::format("pass {}, {}", Id(info->renderPass), info->width));
   };
   functions.DestroyFramebuffer = [](VkDevice, VkFramebuffer framebuffer, const VkAllocationCallbacks*) { Destroy("DestroyFramebuffer", framebuffer); };
   functions.CreateSampler = [](VkDevice, const VkSamplerCreateInfo* info, const VkAllocationCallbacks*, VkSampler* sampler) { return Create("CreateSampler", sampler, std::to_string(info->flags)); };
   functions.DestroySampler = [](VkDevice, VkSampler sampler, const VkAllocationCallbacks*) { Destroy("DestroySampler", sampler); };
}

template <typename... Values>
void TellEvent(std::format_string<Values...> format, Values&&... values)
{
   Tell("{}event.{}", GetScopeDepth() == 1 ? "" : "unguarded.", std::format(format, std::forward<Values>(values)...));
}

void SetEvents()
{
   events.on_create_image = [](VkDevice, VkImageCreateInfo& info) {
      TellEvent("create_image");
      info.mipLevels += fake.edits;
   };
   events.on_init_image = [](VkDevice, const VkImageCreateInfo& info, VkImage image) { TellEvent("init_image({}, {})", Show(info), Id(image)); };
   events.on_destroy_image = [](VkDevice, VkImage image) { TellEvent("destroy_image({})", Id(image)); };
   events.on_init_image_view = [](VkDevice, const VkImageViewCreateInfo& info, VkImageView) { TellEvent("init_view({})", info.format == UPGRADED ? "upgraded" : "game"); };
   events.on_destroy_image_view = [](VkDevice, VkImageView view) { TellEvent("destroy_view({})", Id(view)); };
   events.on_create_sampler = [](VkDevice, VkSamplerCreateInfo& info) {
      TellEvent("create_sampler");
      info.flags |= EVENT;
   };
   events.on_create_shader = [](VkDevice, ShaderStage stage, uint32_t hash, std::span<const uint8_t>) { TellEvent("create_shader({}, {})", int(stage), hash); };
   events.on_create_graphics_pipeline = [](VkDevice, VkGraphicsPipelineCreateInfo& info, const auto&, Utils::Vulkan::Arena&) {
      TellEvent("create_graphics");
      info.flags |= fake.edits ? EVENT : 0;
   };
   events.on_init_graphics_pipeline = [](VkDevice, const VkGraphicsPipelineCreateInfo& info, const auto&, VkPipeline pipeline) { TellEvent("init_graphics({}, {})", ShowMarks(info), Id(pipeline)); };
   events.on_init_compute_pipeline = [](VkDevice, const VkComputePipelineCreateInfo& info, uint32_t, VkPipeline pipeline) {
      TellEvent("init_compute({}/{}, {})", info.flags, ShowStage(info.stage), Id(pipeline));
   };
   events.on_destroy_pipeline = [](VkDevice, VkPipeline pipeline) { TellEvent("destroy_pipeline({})", Id(pipeline)); };
   events.on_init_shader_object = [](VkDevice, const VkShaderCreateInfoEXT& info, uint32_t hash, VkShaderEXT shader) {
      TellEvent("init_object({}, {}, {})", ShowCode(static_cast<const uint32_t*>(info.pCode)), hash, Id(shader));
   };
   events.on_destroy_shader_object = [](VkDevice, VkShaderEXT shader) { TellEvent("destroy_object({})", Id(shader)); };
}
} // namespace

// ---- The features. The names are short, a `dev.` one is of Development builds. ----

namespace Luma {
namespace Hooks {
namespace Vulkan {
bool WantsUpscalerFeatures()
{
   return true;
}

std::shared_ptr<DeviceDispatch> FindDevice(const void*)
{
   return {std::shared_ptr<void>(), &device};
}

VkResult VKAPI_CALL DetourAllocateMemory(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory*)
{
   return VK_SUCCESS;
}

VkDeviceAddress VKAPI_CALL DetourGetBufferDeviceAddress(VkDevice, const VkBufferDeviceAddressInfo*)
{
   return 0;
}
} // namespace Vulkan
} // namespace Hooks

namespace Handlers {
namespace Vulkan {
bool ReportsLostDevice()
{
   return false;
}
} // namespace Vulkan
} // namespace Handlers

namespace Log {
void Write(Level level, std::string_view)
{
   Tell("log{}", int(level));
}
} // namespace Log

namespace Utils {
namespace Hash {
uint32_t CRC32(std::span<const uint8_t> data, uint32_t)
{
   // Of a module of MakeAddressCode: tells whose extension was hashed
   const bool names_extension = data.size() > EXTENSION_VENDOR && data[0] == uint8_t(SPIRV_MAGIC);
   return data[names_extension ? EXTENSION_VENDOR : 0] + 1000;
}
} // namespace Hash
} // namespace Utils

namespace Shaders {
namespace Spirv {
std::optional<Module> Reflect(std::span<const uint8_t>, std::optional<ShaderStage>)
{
   Module module;
   module.stages.Set(ShaderStage::Pixel);
   return module;
}
} // namespace Spirv

namespace Patching {
const Options& GetOptions()
{
   static const Options options;
   return options;
}
} // namespace Patching

namespace Variants {
namespace Vulkan {
void OnCreateModule(const DeviceDispatch&, VkShaderModule, Spirv::Code& code)
{
   Tell("variants.module({})", ShowCode(code));
}

bool KeepModule(const DeviceDispatch&, VkShaderModule module, const VkAllocationCallbacks*)
{
   Tell("variants.keep_module({})", Id(module));
   return fake.keeps;
}

void OnIdentifyModule(const DeviceDispatch&, std::string_view name, Spirv::Code& code)
{
   Tell("variants.identify({}, {})", name, ShowCode(code));
}

void OnCreatePipeline(const DeviceDispatch&, VkPipeline pipeline, const VkGraphicsPipelineCreateInfo& info)
{
   Tell("variants.graphics({}, {})", ShowMarks(info), Id(pipeline));
}

void OnCreatePipeline(const DeviceDispatch&, VkPipeline pipeline, const VkComputePipelineCreateInfo& info)
{
   Tell("variants.compute({}/{}, {})", info.flags, ShowStage(info.stage), Id(pipeline));
}

void OnDestroyPipeline(const DeviceDispatch&, VkPipeline)
{
   Tell("variants.forget_pipeline");
}

bool KeepPipeline(const DeviceDispatch&, VkPipeline, const VkAllocationCallbacks*)
{
   Tell("variants.keep_pipeline");
   return fake.keeps;
}

void OnCreateSetLayout(const DeviceDispatch&, VkDescriptorSetLayout, const VkDescriptorSetLayoutCreateInfo& info)
{
   Tell("variants.set_layout({})", info.flags);
}

void OnDestroySetLayout(const DeviceDispatch&, VkDescriptorSetLayout)
{
   Tell("variants.forget_set_layout");
}

bool KeepSetLayout(const DeviceDispatch&, VkDescriptorSetLayout, const VkAllocationCallbacks*)
{
   Tell("variants.keep_set_layout");
   return fake.keeps;
}

void OnCreatePipelineLayout(const DeviceDispatch&, VkPipelineLayout, const VkPipelineLayoutCreateInfo&)
{
   Tell("variants.layout");
}

bool KeepPipelineLayout(const DeviceDispatch&, VkPipelineLayout layout, const VkAllocationCallbacks*)
{
   Tell("variants.keep_layout({})", Id(layout));
   return fake.keeps;
}

template <typename Info>
void OnCreateRenderPass(const DeviceDispatch&, VkRenderPass, const Info&)
{
   Tell("variants.pass");
}

template void OnCreateRenderPass(const DeviceDispatch&, VkRenderPass, const VkRenderPassCreateInfo&);
template void OnCreateRenderPass(const DeviceDispatch&, VkRenderPass, const VkRenderPassCreateInfo2&);

bool KeepRenderPass(const DeviceDispatch&, VkRenderPass pass, const VkAllocationCallbacks*)
{
   Tell("variants.keep_pass({})", Id(pass));
   return fake.keeps;
}

namespace ShaderObjects {
void OnCreate(const DeviceDispatch&, VkShaderEXT shader, const VkShaderCreateInfoEXT& info)
{
   Tell("variants.object({}, {})", ShowCode(static_cast<const uint32_t*>(info.pCode)), Id(shader));
}

void OnDestroy(const DeviceDispatch&, VkShaderEXT)
{
   Tell("variants.forget_object");
}
} // namespace ShaderObjects
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders

namespace Effects {
namespace MotionVectors {
namespace Vulkan {
std::vector<uint32_t> PatchShader(const DeviceDispatch&, Shaders::Spirv::Code& game_code, std::span<const uint32_t> code)
{
   Tell("motion.patch({}, {})", ShowCode(game_code), ShowCode(code.data()));
   return fake.patches ? std::vector<uint32_t>{code[0] + 100, 0, 0} : std::vector<uint32_t>();
}

std::vector<VkGraphicsPipelineCreateInfo> PatchPipelines(State* state, std::span<const VkGraphicsPipelineCreateInfo> infos, Utils::Vulkan::Arena&)
{
   if (!state || !fake.patches)
      return {};
   std::vector<VkGraphicsPipelineCreateInfo> patched(infos.begin(), infos.end());
   for (VkGraphicsPipelineCreateInfo& info : patched)
      info.flags |= PATCHED_POSITION;
   return patched;
}

void OnDestroyPipeline(const DeviceDispatch&, VkPipeline)
{
   Tell("motion.forget_pipeline");
}
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects

namespace Resources {
namespace Samplers {
namespace Vulkan {
const VkDescriptorSetLayoutCreateInfo* Patch::GetSetLayout(const VkDescriptorSetLayoutCreateInfo& info)
{
   if (!dispatch.objects || !fake.patches)
      return &info;
   VkDescriptorSetLayoutCreateInfo& patched = GetCopies().set_layout;
   patched = info;
   patched.flags |= PATCHED_INLINE;
   return &patched;
}
} // namespace Vulkan
} // namespace Samplers

namespace Scaling {
namespace Vulkan {
PipelineRequest::PipelineRequest(bool followed, uint32_t count, const VkGraphicsPipelineCreateInfo* game)
    : game(game)
{
   if (!followed || !fake.scales)
      return;
   infos.assign(game, game + count);
   dynamic.resize(count);
   infos[0].flags |= SCALED; // Only the first has fixed viewports
   infos[0].pDynamicState = &dynamic[0].info;
}

void PipelineRequest::Refuse()
{
   Tell("scaling.refuse");
   infos.clear();
}
} // namespace Vulkan
} // namespace Scaling

namespace Upgrade {
namespace Vulkan {
ImageRequest::ImageRequest(const DeviceDispatch&, const VkImageCreateInfo& game, bool upgrades)
    : info(game), game_format(game.format), game_extent(game.extent)
{
   Tell("upgrades.request({}{})", Show(game), upgrades ? "" : ", none");
   if (!upgrades || !fake.upgrades_image)
      return;
   upgrade.emplace();
   info.format = UPGRADED;
}

bool FitsToldRequirements(const DeviceDispatch&, const VkImageCreateInfo& game, const VkImageCreateInfo& made)
{
   Tell("upgrades.fits({}, {})", Show(game), Show(made));
   return fake.fits;
}

void OnTellRequirements(const DeviceDispatch&, const VkDeviceImageMemoryRequirements& game, const VkMemoryRequirements& requirements)
{
   Tell("upgrades.told({}, {})", Show(*game.pCreateInfo), requirements.size);
}

void AddImage(const DeviceDispatch&, VkImage, const ImageRequest& request, VkImageUsageFlags usage)
{
   Tell("upgrades.image({}, {})", Show(request.Get()), usage);
}

void RemoveImage(DeviceState&, VkImage image)
{
   Tell("upgrades.forget_image({})", Id(image));
}

VkImageViewCreateInfo GetViewInfo(const DeviceDispatch&, const VkImageViewCreateInfo& game)
{
   VkImageViewCreateInfo info = game;
   info.format = UPGRADED;
   return info;
}

void AddImageView(const DeviceDispatch&, VkImageView, const VkImageViewCreateInfo& info)
{
   Tell("upgrades.view({})", info.format == UPGRADED ? "upgraded" : "game");
}

void RemoveImageView(const DeviceDispatch&, VkImageView view)
{
   Tell("upgrades.forget_view({})", Id(view));
}

std::vector<uint32_t> PatchShader(DeviceState&, std::span<const uint32_t> code)
{
   Tell("upgrades.patch({})", ShowCode(code.data()));
   return fake.patches ? std::vector<uint32_t>{code[0] + 10, 0} : std::vector<uint32_t>();
}

std::vector<uint32_t> PatchShader(DeviceState& state, Shaders::Spirv::Code& code)
{
   const std::span<const uint8_t> bytecode = code.GetBytecode();
   return PatchShader(state, {reinterpret_cast<const uint32_t*>(bytecode.data()), bytecode.size() / sizeof(uint32_t)});
}

bool PatchInlineCode(DeviceState&, std::span<VkPipelineShaderStageCreateInfo> stages, Utils::Vulkan::Arena&)
{
   if (!fake.patches || stages.empty() || stages[0].flags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) // Has nothing to patch
      return false;
   stages[0].flags |= PATCHED_INLINE;
   return true;
}

void AddRenderPass(const DeviceDispatch&, VkRenderPass, const VkRenderPassCreateInfo&)
{
   Tell("upgrades.pass");
}

void AddRenderPass(const DeviceDispatch&, VkRenderPass, const VkRenderPassCreateInfo2&)
{
   Tell("upgrades.pass2");
}

void RemoveRenderPass(const DeviceDispatch&, VkRenderPass)
{
   Tell("upgrades.forget_pass");
}

bool PrepareFramebuffer(const DeviceDispatch&, VkFramebufferCreateInfo& info)
{
   Tell("upgrades.prepare");
   info.renderPass = Make<VkRenderPass>(99);
   info.width *= 2;
   return fake.has_pass;
}

void AddFramebuffer(const DeviceDispatch&, VkFramebuffer, const VkFramebufferCreateInfo& info)
{
   Tell("upgrades.framebuffer(pass {}, {})", Id(info.renderPass), info.width);
}

void RemoveFramebuffer(const DeviceDispatch&, VkFramebuffer)
{
   Tell("upgrades.forget_framebuffer");
}

namespace Live {
bool IsRepeating()
{
   return false;
}

VkImageCreateInfo GetCopyableInfo(const DeviceDispatch&, const VkImageCreateInfo& info)
{
   VkImageCreateInfo copyable = info;
   copyable.usage |= fake.copyable ? COPYABLE : 0;
   return copyable;
}

void AddImage(const DeviceDispatch&, VkImage, const VkImageCreateInfo& game, const VkImageCreateInfo& edited, const VkImageCreateInfo& used)
{
   Tell("live.image({}, {}, {})", Show(game), Show(edited), Show(used));
}

bool RemoveImage(const DeviceDispatch&, VkImage image)
{
   Tell("live.forget_image({})", Id(image));
   return !fake.keeps;
}

bool AddImageView(const DeviceDispatch&, VkImageView, const VkImageViewCreateInfo&)
{
   Tell("live.view");
   return fake.follows_view;
}

void RemoveImageView(const DeviceDispatch&, VkImageView)
{
   Tell("live.forget_view");
}

void AddFramebuffer(const DeviceDispatch&, VkFramebuffer, const VkFramebufferCreateInfo& info)
{
   Tell("live.framebuffer(pass {})", Id(info.renderPass));
}

void RemoveFramebuffer(const DeviceDispatch&, VkFramebuffer)
{
   Tell("live.forget_framebuffer");
}
} // namespace Live
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources

namespace Tracking {
namespace Vulkan {
VkImageCreateInfo GetReadableInfo(const DeviceDispatch&, const VkImageCreateInfo& info)
{
   VkImageCreateInfo readable = info;
   readable.usage |= READABLE;
   return readable;
}

std::array<uint32_t, Shaders::STAGE_COUNT> GetShaderHashes(const Objects&, const VkGraphicsPipelineCreateInfo&)
{
   return {};
}

uint32_t GetShaderHash(const Objects&, const VkPipelineShaderStageCreateInfo&)
{
   return 0;
}

std::optional<ShaderStage> GetStage(VkShaderStageFlagBits stage)
{
   return stage == VK_SHADER_STAGE_COMPUTE_BIT ? ShaderStage::Compute : ShaderStage::Vertex;
}

std::span<const VkPipelineShaderStageCreateInfo> GetStages(const VkGraphicsPipelineCreateInfo& info)
{
   return {info.pStages, info.stageCount};
}

const VkShaderModuleCreateInfo* GetInlineCode(const VkPipelineShaderStageCreateInfo& stage)
{
   return static_cast<const VkShaderModuleCreateInfo*>(stage.pNext);
}

Shaders::Spirv::Code GetCode(const VkShaderModuleCreateInfo& info)
{
   return Shaders::Spirv::Code({reinterpret_cast<const uint8_t*>(info.pCode), info.codeSize});
}

void AddModule(Objects&, VkShaderModule, Shaders::Spirv::Code& code)
{
   Tell("track.module({})", ShowCode(code));
}

void RemoveModule(Objects&, VkShaderModule)
{
   Tell("track.forget_module");
}

void AddIdentifier(Objects&, std::string_view name, Shaders::Spirv::Code& code)
{
   Tell("track.identifier({}, {})", name, ShowCode(code));
}

void AddPipeline(Objects& objects, VkPipeline pipeline, const VkGraphicsPipelineCreateInfo& info, bool dynamic_rects)
{
   objects.pipelines.Add(pipeline, std::make_shared<Pipeline>());
   Tell("track.graphics({}{}, {})", ShowMarks(info), dynamic_rects ? ", dynamic" : "", Id(pipeline));
}

void AddPipeline(Objects& objects, VkPipeline pipeline, const VkComputePipelineCreateInfo& info)
{
   objects.pipelines.Add(pipeline, std::make_shared<Pipeline>());
   Tell("track.compute({}/{}, {})", info.flags, ShowStage(info.stage), Id(pipeline));
}

void RemovePipeline(Objects&, VkPipeline)
{
   Tell("track.forget_pipeline");
}

void AddPipelineLayout(Objects&, VkPipelineLayout, const VkPipelineLayoutCreateInfo&)
{
   Tell("track.layout");
}

void AddSetLayout(const DeviceDispatch&, VkDescriptorSetLayout, const VkDescriptorSetLayoutCreateInfo& info, const VkDescriptorSetLayoutCreateInfo& created)
{
   Tell("track.set_layout({}, {})", info.flags, created.flags);
}

void AddShaderObject(Objects&, VkShaderEXT shader, const VkShaderCreateInfoEXT& info)
{
   Tell("track.object({}, {})", ShowCode(static_cast<const uint32_t*>(info.pCode)), Id(shader));
}

void RemoveShaderObject(Objects&, VkShaderEXT)
{
   Tell("track.forget_object");
}

void AddImage(Objects& objects, VkImage image, const VkImageCreateInfo& info, VkFormat game_format, const Resources::Chains::Origin&, VkExtent3D game_extent)
{
   objects.images.Add(image, std::make_shared<Image>());
   Tell("track.image({}, format {}, {})", Show(info), int(game_format), game_extent.width);
}

void AddImageView(Objects& objects, VkImageView view, const VkImageViewCreateInfo& info)
{
   objects.image_views.Add(view, std::make_shared<ImageView>());
   Tell("track.view({})", info.format == UPGRADED ? "upgraded" : "game");
}

void AddRenderPass(Objects&, VkRenderPass, const VkRenderPassCreateInfo&, std::span<const VkFormat>)
{
   Tell("track.pass");
}

void AddRenderPass(Objects&, VkRenderPass, const VkRenderPassCreateInfo2&, std::span<const VkFormat>)
{
   Tell("track.pass2");
}

void RemoveRenderPass(const DeviceDispatch&, VkRenderPass)
{
   Tell("track.forget_pass");
}

void AddFramebuffer(Objects& objects, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& info)
{
   objects.framebuffers.Add(framebuffer, std::make_shared<Framebuffer>());
   Tell("track.framebuffer(pass {}, {})", Id(info.renderPass), info.width);
}

void AddSampler(Objects&, VkSampler, const VkSamplerCreateInfo& info)
{
   Tell("track.sampler({})", info.flags);
}
} // namespace Vulkan
} // namespace Tracking

#if DEVELOPMENT
namespace Profile {
namespace HitchRecorder {
bool IsRecording()
{
   return fake.records;
}

int64_t GetTicks()
{
   return 0;
}

void RecordEvent(const char* kind, const void* caller, int64_t, int64_t, std::string_view, bool)
{
   recorded_caller = caller;
   Tell("dev.{}", kind);
}
} // namespace HitchRecorder
} // namespace Profile

namespace Trace {
namespace Stats {
namespace Vulkan {
int64_t GetTicks()
{
   return 0;
}

int64_t RecordCall(MemoryCall call, int64_t)
{
   Tell("dev.{}", MEMORY_CALL_NAMES[size_t(call)]);
   return 0;
}

void RecordSetLayout(const VkDescriptorSetLayoutCreateInfo&)
{
   Tell("dev.set_layout");
}

void RecordPipelineLayout(const VkPipelineLayoutCreateInfo&)
{
   Tell("dev.layout");
}

void RecordPipeline(const Tracking::Vulkan::Pipeline&, const VkGraphicsPipelineCreateInfo* info)
{
   Tell("dev.{}", info ? "graphics" : "compute");
}
} // namespace Vulkan
} // namespace Stats

namespace Vulkan {
void AddRayTracingPipelines(Objects&, VkDeferredOperationKHR operation, std::span<const VkRayTracingPipelineCreateInfoKHR> infos, const VkPipeline*)
{
   Tell("dev.rays({}_of_{})", infos.size(), Id(operation));
}

void FinishRayTracingPipelines(Objects&, VkDeferredOperationKHR operation)
{
   Tell("dev.finish_rays({})", Id(operation));
}
} // namespace Vulkan
} // namespace Trace
#endif
} // namespace Luma

namespace {
const VkDevice DEVICE = Make<VkDevice>(1);

// A device whose objects are followed, or one with nothing but the variants
void Set(Fake next, bool is_followed = true)
{
   fake = std::move(next);
   found_device = (fake.is_known ? &device : nullptr);
   luma_scope.reset();
   if (fake.is_luma)
      luma_scope.emplace();
   device.device = DEVICE;
   device.objects = is_followed ? std::make_shared<Tracking::Vulkan::Objects>() : nullptr;
   // Only passed on
   static int state = 0;
   device.upgrades = is_followed ? std::shared_ptr<Resources::Upgrade::Vulkan::DeviceState>(std::shared_ptr<void>(), reinterpret_cast<Resources::Upgrade::Vulkan::DeviceState*>(&state)) : nullptr;
   device.motion_vectors = is_followed ? std::shared_ptr<Effects::MotionVectors::Vulkan::State>(std::shared_ptr<void>(), reinterpret_cast<Effects::MotionVectors::Vulkan::State*>(&state)) : nullptr;
   told.clear();
}

void Fail(std::string_view name, std::string_view what)
{
   Expect(std::format("{}: {}", name, what), false);
}

void ExpectCalls(std::string_view name, std::string expected)
{
#if !DEVELOPMENT
   for (size_t at; (at = expected.find("dev.")) != std::string::npos;)
   {
      const size_t end = expected.find(' ', at);
      expected.erase(end == std::string::npos && at > 0 ? at - 1 : at, end == std::string::npos ? end : end + 1 - at);
   }
#endif
   if (told != expected)
      Fail(name, std::format("\n  expected: {}\n  got:      {}", expected, told));
   if (!fake.answers.empty())
      Fail(name, "the driver was asked less often");
}

void ExpectResult(std::string_view name, VkResult result, VkResult expected, std::string calls)
{
   ExpectCalls(name, std::move(calls));
   if (result != expected)
      Fail(name, std::format("returned {}, not {}", int(result), int(expected)));
}

// Kept from being inlined, and with something left to do after the call, so that the address it returns to is in here
__declspec(noinline) VkResult CreateAsGame(PFN_vkCreateGraphicsPipelines create, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, VkPipeline* pipelines)
{
   static volatile int calls = 0;
   const VkResult result = create(DEVICE, VK_NULL_HANDLE, count, infos, nullptr, pipelines);
   calls = calls + 1;
   return result;
}

__declspec(noinline) VkResult CreateAsGame(PFN_vkCreateComputePipelines create, uint32_t count, const VkComputePipelineCreateInfo* infos, VkPipeline* pipelines)
{
   static volatile int calls = 0;
   const VkResult result = create(DEVICE, VK_NULL_HANDLE, count, infos, nullptr, pipelines);
   calls = calls + 2;
   return result;
}

template <typename Create>
void ExpectCaller([[maybe_unused]] std::string_view name, [[maybe_unused]] Create create)
{
#if DEVELOPMENT
   const uintptr_t offset = uintptr_t(recorded_caller) - reinterpret_cast<uintptr_t>(create);
   if (offset >= 256)
      Fail(name, "the caller isn't the game's");
#endif
}

void TestModules()
{
   using namespace Hooks::Vulkan;
   const uint32_t code[] = {1};
   const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(code), .pCode = code};
   VkShaderModule module = VK_NULL_HANDLE;
   const auto create = [&] { return DetourCreateShaderModule(DEVICE, &info, nullptr, &module); };
   Set({.patches = true});
   ExpectResult("module", create(), VK_SUCCESS,
      "upgrades.patch(1) motion.patch(1, 11) driver.CreateShaderModule(111 of 12) track.module(1) variants.module(1) event.create_shader(4, 1001)");
   Set({});
   ExpectResult("module as it is", create(), VK_SUCCESS,
      "upgrades.patch(1) motion.patch(1, 1) driver.CreateShaderModule(1 of 4) track.module(1) variants.module(1) event.create_shader(4, 1001)");
   Set({.patches = true}, false);
   ExpectResult("module, not followed", create(), VK_SUCCESS, "driver.CreateShaderModule(1 of 4) variants.module(1) event.create_shader(4, 1001)");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("module, failed", create(), VK_ERROR_OUT_OF_HOST_MEMORY, "upgrades.patch(1) motion.patch(1, 1) driver.CreateShaderModule(1 of 4)");
   Set({.is_luma = true, .patches = true});
   ExpectResult("module, Luma's", create(), VK_SUCCESS, "driver.CreateShaderModule(1 of 4)");
   Set({.is_known = false});
   ExpectResult("module, unknown device", create(), VK_ERROR_DEVICE_LOST, "");

   VkShaderModuleIdentifierEXT identifier = {};
   Set({.patches = true});
   DetourGetShaderModuleCreateInfoIdentifierEXT(DEVICE, &info, &identifier);
   ExpectCalls("identifier", "upgrades.patch(1) motion.patch(1, 11) driver.GetIdentifier(111) track.identifier(id, 1) variants.identify(id, 1)");
   Set({.is_luma = true, .patches = true});
   DetourGetShaderModuleCreateInfoIdentifierEXT(DEVICE, &info, &identifier);
   ExpectCalls("identifier, Luma's", "driver.GetIdentifier(1)");

   module = Make<VkShaderModule>(7);
   Set({});
   DetourDestroyShaderModule(DEVICE, module, nullptr);
   ExpectCalls("destroyed module", "track.forget_module variants.keep_module(7) driver.DestroyShaderModule(7)");
   Set({.keeps = true});
   DetourDestroyShaderModule(DEVICE, module, nullptr);
   ExpectCalls("kept module", "track.forget_module variants.keep_module(7)");
   Set({});
   DetourDestroyShaderModule(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null module", "variants.keep_module(0) driver.DestroyShaderModule(0)");
   Set({.is_luma = true, .keeps = true});
   DetourDestroyShaderModule(DEVICE, module, nullptr);
   ExpectCalls("destroyed module, Luma's", "driver.DestroyShaderModule(7)");
}

void TestGraphicsPipelines()
{
   using namespace Hooks::Vulkan;
   const uint32_t code[] = {1};
   const VkShaderModuleCreateInfo inline_code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(code), .pCode = code};
   const VkPipelineShaderStageCreateInfo stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &inline_code, .stage = VK_SHADER_STAGE_VERTEX_BIT};
   VkPipelineShaderStageCreateInfo plain_stage = stage;
   plain_stage.pNext = nullptr;
   plain_stage.flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
   std::array<VkGraphicsPipelineCreateInfo, 2> infos;
   infos.fill({.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .flags = GAME, .stageCount = 1, .pStages = &stage});
   infos[1].pStages = &plain_stage;
   std::array<VkPipeline, 2> pipelines;
   const auto create = [&] { return CreateAsGame(&DetourCreateGraphicsPipelines, 2, infos.data(), pipelines.data()); };

   Set({.records = true});
   ExpectResult("graphics", create(), VK_SUCCESS,
      "event.create_shader(0, 1001) event.create_graphics event.create_graphics driver.CreateGraphicsPipelines(1/0,1/2) dev.pipeline "
      "track.graphics(1/0, 10) dev.graphics variants.graphics(1/0, 10) event.init_graphics(1/0, 10) track.graphics(1/2, 11) dev.graphics variants.graphics(1/2, 11) event.init_graphics(1/2, 11)");
   ExpectCaller("graphics", static_cast<VkResult (*)(PFN_vkCreateGraphicsPipelines, uint32_t, const VkGraphicsPipelineCreateInfo*, VkPipeline*)>(&CreateAsGame));
   Set({}, false);
   ExpectResult("graphics, not followed", create(), VK_SUCCESS,
      "event.create_shader(0, 1001) driver.CreateGraphicsPipelines(1/0,1/2) variants.graphics(1/0, 10) variants.graphics(1/2, 11)");
   Set({.is_luma = true, .edits = true, .scales = true, .patches = true, .records = true});
   ExpectResult("graphics, Luma's", create(), VK_SUCCESS, "driver.CreateGraphicsPipelines(1/0,1/2)");
   Set({.is_known = false});
   ExpectResult("graphics, unknown device", create(), VK_ERROR_DEVICE_LOST, "");

   const std::string events_before = "event.create_shader(0, 1001) event.create_graphics event.create_graphics ";
   const std::string changed = events_before + "driver.CreateGraphicsPipelines(15/16d,11/2) ";
   Set({.edits = true, .scales = true, .patches = true});
   ExpectResult("changed graphics", create(), VK_SUCCESS,
      changed + "track.graphics(3/0, dynamic, 10) dev.graphics variants.graphics(7/0d, 10) event.init_graphics(3/0, 10) track.graphics(3/2, 11) dev.graphics variants.graphics(3/2, 11) event.init_graphics(3/2, 11)");
   // Not a failure to retry: the game asked for it, with the ones it got
   Set({.answers = {{VK_PIPELINE_COMPILE_REQUIRED, 2}}, .edits = true, .scales = true, .patches = true});
   ExpectResult("graphics that need a compile", create(), VK_PIPELINE_COMPILE_REQUIRED, changed + "track.graphics(3/2, 11) dev.graphics variants.graphics(3/2, 11) event.init_graphics(3/2, 11)");
   if (pipelines[0] != VK_NULL_HANDLE)
      Fail("graphics that need a compile", "a pipeline that wasn't made has a handle");
   Set({.answers = {{VK_ERROR_OUT_OF_DEVICE_MEMORY, 2}}});
   ExpectResult("failed graphics", create(), VK_ERROR_OUT_OF_DEVICE_MEMORY,
      events_before + "driver.CreateGraphicsPipelines(1/0,1/2) track.graphics(1/2, 11) dev.graphics variants.graphics(1/2, 11) event.init_graphics(1/2, 11)");
   Set({.answers = {{VK_ERROR_UNKNOWN, 2}, {VK_SUCCESS, 3}}, .edits = true, .scales = true, .patches = true, .records = true});
   ExpectResult("graphics refused with dynamic viewports", create(), VK_SUCCESS,
      changed + "dev.pipeline driver.DestroyPipeline(0) driver.DestroyPipeline(11) scaling.refuse driver.CreateGraphicsPipelines(11/16,11/2) "
                "track.graphics(3/0, 10) dev.graphics variants.graphics(3/0, 10) event.init_graphics(3/0, 10) track.graphics(3/2, 11) dev.graphics variants.graphics(3/2, 11) event.init_graphics(3/2, 11)");
   Set({.answers = {{VK_ERROR_UNKNOWN, 1}, {VK_ERROR_UNKNOWN, 2}, {VK_ERROR_UNKNOWN, 2}}, .edits = true, .scales = true, .patches = true});
   ExpectResult("graphics refused as the module changed them", create(), VK_ERROR_UNKNOWN,
      changed + "driver.DestroyPipeline(10) driver.DestroyPipeline(0) scaling.refuse driver.CreateGraphicsPipelines(11/16,11/2) log2 driver.DestroyPipeline(0) driver.DestroyPipeline(11) "
                "driver.CreateGraphicsPipelines(9/16,9/2) track.graphics(1/2, 11) dev.graphics variants.graphics(1/2, 11) event.init_graphics(1/2, 11)");
}

void TestOtherPipelines()
{
   using namespace Hooks::Vulkan;
   const uint32_t code[] = {1};
   const VkShaderModuleCreateInfo inline_code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(code), .pCode = code};
   std::array<VkComputePipelineCreateInfo, 2> infos;
   infos.fill({.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .flags = GAME,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &inline_code, .stage = VK_SHADER_STAGE_COMPUTE_BIT}});
   infos[1].stage.pNext = nullptr;
   infos[1].stage.flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
   std::array<VkPipeline, 2> pipelines;
   const auto create = [&] { return CreateAsGame(&DetourCreateComputePipelines, 2, infos.data(), pipelines.data()); };
   Set({.answers = {{VK_PIPELINE_COMPILE_REQUIRED, 1}}, .patches = true, .records = true});
   ExpectResult("compute", create(), VK_PIPELINE_COMPILE_REQUIRED,
      "event.create_shader(5, 1001) driver.CreateComputePipelines(1/16,1/2) dev.pipeline track.compute(1/0, 10) dev.compute variants.compute(1/0, 10) event.init_compute(1/0, 10)");
   ExpectCaller("compute", static_cast<VkResult (*)(PFN_vkCreateComputePipelines, uint32_t, const VkComputePipelineCreateInfo*, VkPipeline*)>(&CreateAsGame));
   Set({}, false);
   ExpectResult("compute, not followed", create(), VK_SUCCESS, "event.create_shader(5, 1001) driver.CreateComputePipelines(1/0,1/2) variants.compute(1/0, 10) variants.compute(1/2, 11)");
   Set({.is_luma = true, .patches = true, .records = true});
   ExpectResult("compute, Luma's", create(), VK_SUCCESS, "driver.CreateComputePipelines(1/0,1/2)");

   const VkPipeline pipeline = Make<VkPipeline>(10);
   Set({});
   DetourDestroyPipeline(DEVICE, pipeline, nullptr);
   ExpectCalls("destroyed pipeline", "event.destroy_pipeline(10) track.forget_pipeline motion.forget_pipeline variants.forget_pipeline variants.keep_pipeline driver.DestroyPipeline(10)");
   Set({.keeps = true}, false);
   DetourDestroyPipeline(DEVICE, pipeline, nullptr);
   ExpectCalls("kept pipeline, not followed", "event.destroy_pipeline(10) motion.forget_pipeline variants.forget_pipeline variants.keep_pipeline");
   Set({.keeps = true});
   DetourDestroyPipeline(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null pipeline", "driver.DestroyPipeline(0)");
   Set({.is_luma = true, .keeps = true});
   DetourDestroyPipeline(DEVICE, pipeline, nullptr);
   ExpectCalls("destroyed pipeline, Luma's", "driver.DestroyPipeline(10)");

   const VkRayTracingPipelineCreateInfoKHR rays = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR};
   const VkDeferredOperationKHR operation = Make<VkDeferredOperationKHR>(5);
   const auto create_rays = [&] { return DetourCreateRayTracingPipelinesKHR(DEVICE, operation, VK_NULL_HANDLE, 1, &rays, nullptr, pipelines.data()); };
   Set({});
   ExpectResult("rays", create_rays(), VK_SUCCESS, "driver.CreateRayTracingPipelines() dev.rays(1_of_0)");
   Set({.answers = {{VK_OPERATION_DEFERRED_KHR}}});
   ExpectResult("deferred rays", create_rays(), VK_OPERATION_DEFERRED_KHR, "driver.CreateRayTracingPipelines() dev.rays(1_of_5)");
   Set({.answers = {{VK_OPERATION_NOT_DEFERRED_KHR}}});
   ExpectResult("rays that weren't deferred", create_rays(), VK_OPERATION_NOT_DEFERRED_KHR, "driver.CreateRayTracingPipelines() dev.rays(1_of_0)");
   Set({.answers = {{VK_PIPELINE_COMPILE_REQUIRED}}});
   ExpectResult("rays that need a compile", create_rays(), VK_PIPELINE_COMPILE_REQUIRED, "driver.CreateRayTracingPipelines() dev.rays(1_of_0)");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("failed rays", create_rays(), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.CreateRayTracingPipelines()");
   Set({}, false);
   ExpectResult("rays, not followed", create_rays(), VK_SUCCESS, "driver.CreateRayTracingPipelines()");
   const auto finish = [&] { return DetourGetDeferredOperationResultKHR(DEVICE, operation); };
   Set({.answers = {{VK_NOT_READY}}});
   ExpectResult("rays that aren't ready", finish(), VK_NOT_READY, "driver.GetDeferredOperationResult");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("finished rays, failed", finish(), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.GetDeferredOperationResult dev.finish_rays(5)");
   Set({.is_luma = true});
   ExpectResult("finished rays, Luma's", finish(), VK_SUCCESS, "driver.GetDeferredOperationResult");
}

void TestLayouts()
{
   using namespace Hooks::Vulkan;
   const VkDescriptorSetLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .flags = GAME};
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   const auto create = [&] { return DetourCreateDescriptorSetLayout(DEVICE, &info, nullptr, &set_layout); };
   Set({.patches = true});
   ExpectResult("set layout", create(), VK_SUCCESS, "driver.CreateDescriptorSetLayout(17) dev.set_layout track.set_layout(1, 17) variants.set_layout(1)");
   Set({.patches = true}, false);
   ExpectResult("set layout, not followed", create(), VK_SUCCESS, "driver.CreateDescriptorSetLayout(1) variants.set_layout(1)");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("failed set layout", create(), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.CreateDescriptorSetLayout(1)");
   Set({.is_luma = true, .patches = true});
   ExpectResult("set layout, Luma's", create(), VK_SUCCESS, "driver.CreateDescriptorSetLayout(1)");

   set_layout = Make<VkDescriptorSetLayout>(7);
   Set({});
   device.objects->set_layouts.Add(set_layout, std::make_shared<Tracking::Vulkan::SetLayout>());
   DetourDestroyDescriptorSetLayout(DEVICE, set_layout, nullptr);
   ExpectCalls("destroyed set layout", "variants.forget_set_layout variants.keep_set_layout driver.DestroyDescriptorSetLayout(7)");
   if (device.objects->set_layouts.Find(set_layout))
      Fail("destroyed set layout", "it is still known");
   Set({.keeps = true}, false);
   DetourDestroyDescriptorSetLayout(DEVICE, set_layout, nullptr);
   ExpectCalls("kept set layout, not followed", "variants.forget_set_layout variants.keep_set_layout");
   Set({.keeps = true});
   DetourDestroyDescriptorSetLayout(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null set layout", "driver.DestroyDescriptorSetLayout(0)");

   const VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
   VkPipelineLayout layout = VK_NULL_HANDLE;
   Set({});
   ExpectResult("layout", DetourCreatePipelineLayout(DEVICE, &layout_info, nullptr, &layout), VK_SUCCESS, "driver.CreatePipelineLayout() dev.layout track.layout variants.layout");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("failed layout", DetourCreatePipelineLayout(DEVICE, &layout_info, nullptr, &layout), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.CreatePipelineLayout()");
   Set({.keeps = true});
   DetourDestroyPipelineLayout(DEVICE, Make<VkPipelineLayout>(7), nullptr);
   ExpectCalls("kept layout", "variants.keep_layout(7)");
   Set({});
   DetourDestroyPipelineLayout(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null layout", "variants.keep_layout(0) driver.DestroyPipelineLayout(0)");
}

void TestShaderObjects()
{
   using namespace Hooks::Vulkan;
   const uint32_t first[] = {1}, second[] = {2};
   std::array<VkShaderCreateInfoEXT, 2> infos;
   infos.fill({.sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT, .stage = VK_SHADER_STAGE_VERTEX_BIT, .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT, .codeSize = sizeof(first), .pCode = first});
   infos[1].codeType = VK_SHADER_CODE_TYPE_BINARY_EXT;
   infos[1].pCode = second;
   std::array<VkShaderEXT, 2> shaders;
   const auto create = [&] { return DetourCreateShadersEXT(DEVICE, 2, infos.data(), nullptr, shaders.data()); };
   Set({.patches = true});
   ExpectResult("shader objects", create(), VK_SUCCESS,
      "upgrades.patch(1) driver.CreateShadersEXT(11,2) track.object(1, 10) variants.object(1, 10) event.create_shader(0, 1001) event.init_object(1, 1001, 10) "
      "track.object(2, 11) variants.object(2, 11) event.init_object(2, 0, 11)");
   Set({.answers = {{VK_INCOMPATIBLE_SHADER_BINARY_EXT, 1}}});
   ExpectResult("shader objects of another driver", create(), VK_INCOMPATIBLE_SHADER_BINARY_EXT,
      "upgrades.patch(1) driver.CreateShadersEXT(1,2) track.object(1, 10) variants.object(1, 10) event.create_shader(0, 1001) event.init_object(1, 1001, 10)");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY, 2}}, .patches = true}, false);
   ExpectResult("shader objects, not followed", create(), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.CreateShadersEXT(1,2) variants.object(2, 11) event.init_object(2, 0, 11)");
   Set({.is_luma = true, .patches = true});
   ExpectResult("shader objects, Luma's", create(), VK_SUCCESS, "driver.CreateShadersEXT(1,2)");
   Set({});
   DetourDestroyShaderEXT(DEVICE, Make<VkShaderEXT>(7), nullptr);
   ExpectCalls("destroyed shader object", "event.destroy_object(7) track.forget_object variants.forget_object driver.DestroyShaderEXT(7)");
   Set({});
   DetourDestroyShaderEXT(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null shader object", "driver.DestroyShaderEXT(0)");
   Set({.is_luma = true});
   DetourDestroyShaderEXT(DEVICE, Make<VkShaderEXT>(7), nullptr);
   ExpectCalls("destroyed shader object, Luma's", "driver.DestroyShaderEXT(7)");
}

// The driver has the KHR version of the buffer addresses where the game turned the EXT one on. Only the driver gets the shaders with its name: all that
// hashes, dumps or replaces them gets the game's.
void TestRenamedShaders()
{
   using namespace Hooks::Vulkan;
   const std::vector<uint32_t> game = MakeAddressCode("SPV_EXT_physical_storage_buffer"), code = game;
   const VkShaderModuleCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size() * sizeof(uint32_t), .pCode = code.data()};
   VkShaderModule module = VK_NULL_HANDLE;
   Set({});
   RenameShaderExtensions(DEVICE);
   ExpectResult("module, the device has the game's extension", DetourCreateShaderModule(DEVICE, &info, nullptr, &module), VK_SUCCESS,
      "upgrades.patch(EXT) motion.patch(EXT, EXT) driver.CreateShaderModule(EXT of 68) track.module(EXT) variants.module(EXT) event.create_shader(4, 1069)");

   device.creation.replaces_address_extension = true;
   RenameShaderExtensions(DEVICE);
   Set({});
   ExpectResult("renamed module", DetourCreateShaderModule(DEVICE, &info, nullptr, &module), VK_SUCCESS,
      "upgrades.patch(EXT) motion.patch(EXT, EXT) driver.CreateShaderModule(KHR of 68) track.module(EXT) variants.module(EXT) event.create_shader(4, 1069)");
   Set({.is_luma = true});
   ExpectResult("renamed module, Luma's", DetourCreateShaderModule(DEVICE, &info, nullptr, &module), VK_SUCCESS, "driver.CreateShaderModule(KHR of 68)");
   const uint32_t plain_code[] = {1};
   const VkShaderModuleCreateInfo plain = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(plain_code), .pCode = plain_code};
   Set({}, false);
   ExpectResult("module without the extension", DetourCreateShaderModule(DEVICE, &plain, nullptr, &module), VK_SUCCESS,
      "driver.CreateShaderModule(1 of 4) variants.module(1) event.create_shader(4, 1001)");
   VkShaderModuleIdentifierEXT identifier = {};
   Set({});
   DetourGetShaderModuleCreateInfoIdentifierEXT(DEVICE, &info, &identifier);
   ExpectCalls("renamed identifier", "upgrades.patch(EXT) motion.patch(EXT, EXT) driver.GetIdentifier(KHR) track.identifier(id, EXT) variants.identify(id, EXT)");

   const VkShaderCreateInfoEXT object = {
      .sType = VK_STRUCTURE_TYPE_SHADER_CREATE_INFO_EXT, .stage = VK_SHADER_STAGE_VERTEX_BIT, .codeType = VK_SHADER_CODE_TYPE_SPIRV_EXT, .codeSize = info.codeSize, .pCode = code.data()};
   VkShaderEXT shader = VK_NULL_HANDLE;
   Set({});
   ExpectResult("renamed shader object", DetourCreateShadersEXT(DEVICE, 1, &object, nullptr, &shader), VK_SUCCESS,
      "upgrades.patch(EXT) driver.CreateShadersEXT(KHR) track.object(EXT, 10) variants.object(EXT, 10) event.create_shader(0, 1069) event.init_object(EXT, 1069, 10)");

   // Code in the stages, not followed: with the changes of this device alone
   VkPipelineShaderStageCreateInfo stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .pNext = &info, .stage = VK_SHADER_STAGE_VERTEX_BIT};
   const VkGraphicsPipelineCreateInfo graphics = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .flags = GAME, .stageCount = 1, .pStages = &stage};
   VkPipeline pipeline = VK_NULL_HANDLE;
   Set({}, false);
   ExpectResult("graphics with renamed code", CreateAsGame(&DetourCreateGraphicsPipelines, 1, &graphics, &pipeline), VK_SUCCESS,
      "event.create_shader(0, 1069) driver.CreateGraphicsPipelines(1/0:KHR) variants.graphics(1/0:EXT, 10)");
   VkComputePipelineCreateInfo compute = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .flags = GAME, .stage = stage};
   compute.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
   Set({}, false);
   ExpectResult("compute with renamed code", CreateAsGame(&DetourCreateComputePipelines, 1, &compute, &pipeline), VK_SUCCESS,
      "event.create_shader(5, 1069) driver.CreateComputePipelines(1/0:KHR) variants.compute(1/0:EXT, 10)");
   if (code != game || stage.pNext != &info)
      Fail("renamed shaders", "the game's own changed");

   // Where it stays, told once
   const VkRayTracingPipelineCreateInfoKHR rays = {.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR, .stageCount = 1, .pStages = &stage};
   const auto create_rays = [&] { return DetourCreateRayTracingPipelinesKHR(DEVICE, VK_NULL_HANDLE, VK_NULL_HANDLE, 1, &rays, nullptr, &pipeline); };
   Set({}, false);
   ExpectResult("rays with code in the stages", create_rays(), VK_SUCCESS, std::format("log{} driver.CreateRayTracingPipelines()", int(Log::Level::Warning)));
   Set({}, false);
   ExpectResult("rays with code in the stages, again", create_rays(), VK_SUCCESS, "driver.CreateRayTracingPipelines()");

   device.creation.replaces_address_extension = false;
   SetDriver();
}

void TestImages()
{
   using namespace Hooks::Vulkan;
   const VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .format = GAME_FORMAT, .extent = {4, 4, 1}, .mipLevels = 1, .arrayLayers = 1, .usage = GAME_USAGE};
   VkImage image = VK_NULL_HANDLE;
   const auto create = [&] { return DetourCreateImage(DEVICE, &info, nullptr, &image); };
   const std::string failed = " dev.create_image ";
   Set({.upgrades_image = true, .copyable = true, .edits = true});
   ExpectResult("image", create(), VK_SUCCESS,
      "event.create_image upgrades.request(game+edited) upgrades.fits(game, upgraded+readable+copyable+edited) driver.CreateImage(upgraded+readable+copyable+edited) dev.create_image "
      "upgrades.image(upgraded+edited, 19) track.image(upgraded+readable+copyable+edited, format 37, 4) live.image(game, game+edited, upgraded+readable+copyable+edited) "
      "event.init_image(game+edited, 7)");
   Set({.upgrades_image = true, .fits = false});
   ExpectResult("image that doesn't fit", create(), VK_SUCCESS,
      "event.create_image upgrades.request(game) upgrades.fits(game, upgraded+readable) upgrades.request(game, none) driver.CreateImage(game+readable) dev.create_image "
      "upgrades.image(game, 17) track.image(game+readable, format 0, 4) live.image(game, game, game+readable) event.init_image(game, 7)");
   Set({.answers = {{VK_ERROR_UNKNOWN}, {VK_SUCCESS}}, .upgrades_image = true});
   ExpectResult("image refused with Luma's usages", create(), VK_SUCCESS,
      "event.create_image upgrades.request(game) upgrades.fits(game, upgraded+readable) driver.CreateImage(upgraded+readable)" + failed +
         "driver.CreateImage(upgraded) dev.create_image upgrades.image(upgraded, 16) track.image(upgraded, format 37, 4) live.image(game, game, upgraded) event.init_image(game, 7)");
   Set({.answers = {{VK_ERROR_UNKNOWN}, {VK_ERROR_UNKNOWN}, {VK_SUCCESS}}, .upgrades_image = true, .edits = true});
   ExpectResult("image refused as upgraded", create(), VK_SUCCESS,
      "event.create_image upgrades.request(game+edited) upgrades.fits(game, upgraded+readable+edited) driver.CreateImage(upgraded+readable+edited)" + failed +
         "driver.CreateImage(upgraded+edited)" + failed +
         "driver.CreateImage(game+edited) dev.create_image track.image(game+edited, format 0, 4) live.image(game, game+edited, game+edited) event.init_image(game+edited, 7)");
   Set({.answers = {{VK_ERROR_UNKNOWN}, {VK_ERROR_UNKNOWN}, {VK_ERROR_UNKNOWN}, {VK_SUCCESS}}, .upgrades_image = true, .edits = true});
   ExpectResult("image refused as the module changed it", create(), VK_SUCCESS,
      "event.create_image upgrades.request(game+edited) upgrades.fits(game, upgraded+readable+edited) driver.CreateImage(upgraded+readable+edited)" + failed +
         "driver.CreateImage(upgraded+edited)" + failed + "driver.CreateImage(game+edited)" + failed +
         "driver.CreateImage(game) dev.create_image track.image(game, format 0, 4) live.image(game, game, game) event.init_image(game, 7)");
   Set({.answers = {{VK_ERROR_UNKNOWN}, {VK_ERROR_OUT_OF_HOST_MEMORY}}}, false);
   ExpectResult("failed image, not followed", create(), VK_ERROR_OUT_OF_HOST_MEMORY,
      "event.create_image upgrades.request(game) driver.CreateImage(game)" + failed + "driver.CreateImage(game) dev.create_image");
   Set({.is_luma = true, .upgrades_image = true, .edits = true});
   ExpectResult("image, Luma's", create(), VK_SUCCESS, "driver.CreateImage(game)");

   const VkDeviceImageMemoryRequirements asked = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &info};
   VkMemoryRequirements2 requirements = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
   Set({.upgrades_image = true, .edits = true});
   DetourGetDeviceImageMemoryRequirements(DEVICE, &asked, &requirements);
   ExpectCalls("image requirements", "event.create_image upgrades.request(game+edited) driver.GetRequirements(upgraded+readable+edited) upgrades.told(game, 64)");
   Set({.is_luma = true, .upgrades_image = true});
   DetourGetDeviceImageMemoryRequirements(DEVICE, &asked, &requirements);
   ExpectCalls("image requirements, Luma's", "driver.GetRequirements(game)");

   image = Make<VkImage>(7);
   Set({});
   device.objects->images.Add(image, std::make_shared<Tracking::Vulkan::Image>());
   DetourDestroyImage(DEVICE, image, nullptr);
   ExpectCalls("destroyed image", "event.destroy_image(7) live.forget_image(7) upgrades.forget_image(7) driver.DestroyImage(7) dev.destroy_image");
   if (device.objects->images.Find(image))
      Fail("destroyed image", "it is still known");
   Set({.keeps = true});
   DetourDestroyImage(DEVICE, image, nullptr);
   ExpectCalls("destroyed image in use", "event.destroy_image(7) live.forget_image(7) upgrades.forget_image(7)");
   Set({}, false);
   DetourDestroyImage(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null image, not followed", "live.forget_image(0) driver.DestroyImage(0) dev.destroy_image");
   Set({.is_luma = true, .keeps = true});
   DetourDestroyImage(DEVICE, image, nullptr);
   ExpectCalls("destroyed image, Luma's", "driver.DestroyImage(7)");
}

void TestViews()
{
   using namespace Hooks::Vulkan;
   const VkImageViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .format = GAME_FORMAT};
   VkImageView view = VK_NULL_HANDLE;
   const auto create = [&] { return DetourCreateImageView(DEVICE, &info, nullptr, &view); };
   Set({});
   ExpectResult("view", create(), VK_SUCCESS, "driver.CreateImageView(upgraded) live.view upgrades.view(game) track.view(upgraded) event.init_view(game)");
   Set({.follows_view = false});
   ExpectResult("view that can't be followed", create(), VK_ERROR_OUT_OF_DEVICE_MEMORY, "driver.CreateImageView(upgraded) live.view driver.DestroyImageView(7)");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("failed view", create(), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.CreateImageView(upgraded)");
   Set({.is_luma = true});
   ExpectResult("view, Luma's", create(), VK_SUCCESS, "driver.CreateImageView(game)");
   view = Make<VkImageView>(7);
   Set({});
   device.objects->image_views.Add(view, std::make_shared<Tracking::Vulkan::ImageView>());
   DetourDestroyImageView(DEVICE, view, nullptr);
   ExpectCalls("destroyed view", "event.destroy_view(7) live.forget_view upgrades.forget_view(7) driver.DestroyImageView(7)");
   if (device.objects->image_views.Find(view))
      Fail("destroyed view", "it is still known");
   Set({}, false);
   DetourDestroyImageView(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null view, not followed", "live.forget_view upgrades.forget_view(0) driver.DestroyImageView(0)");

   VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .flags = GAME};
   VkSampler sampler = VK_NULL_HANDLE;
   Set({});
   ExpectResult("sampler", DetourCreateSampler(DEVICE, &sampler_info, nullptr, &sampler), VK_SUCCESS, "event.create_sampler driver.CreateSampler(3) track.sampler(3)");
   Set({.is_luma = true});
   ExpectResult("sampler, Luma's", DetourCreateSampler(DEVICE, &sampler_info, nullptr, &sampler), VK_SUCCESS, "driver.CreateSampler(1)");
   Set({});
   DetourDestroySampler(DEVICE, VK_NULL_HANDLE, nullptr);
   ExpectCalls("destroyed null sampler", "driver.DestroySampler(0)");
}

void TestPasses()
{
   using namespace Hooks::Vulkan;
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
   const VkRenderPassCreateInfo2 info2 = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2};
   VkRenderPass pass = VK_NULL_HANDLE;
   Set({});
   ExpectResult("pass", DetourCreateRenderPass(DEVICE, &info, nullptr, &pass), VK_SUCCESS, "driver.CreateRenderPass() track.pass upgrades.pass variants.pass");
   Set({}, false);
   ExpectResult("pass 2, not followed", DetourCreateRenderPass2(DEVICE, &info2, nullptr, &pass), VK_SUCCESS, "driver.CreateRenderPass2() upgrades.pass2 variants.pass");
   Set({.answers = {{VK_ERROR_OUT_OF_HOST_MEMORY}}});
   ExpectResult("failed pass 2", DetourCreateRenderPass2(DEVICE, &info2, nullptr, &pass), VK_ERROR_OUT_OF_HOST_MEMORY, "driver.CreateRenderPass2()");
   Set({.is_luma = true});
   ExpectResult("pass, Luma's", DetourCreateRenderPass(DEVICE, &info, nullptr, &pass), VK_SUCCESS, "driver.CreateRenderPass()");
   Set({});
   DetourDestroyRenderPass(DEVICE, Make<VkRenderPass>(7), nullptr);
   ExpectCalls("destroyed pass", "track.forget_pass upgrades.forget_pass variants.keep_pass(7) driver.DestroyRenderPass(7)");
   Set({.keeps = true}, false);
   DetourDestroyRenderPass(DEVICE, Make<VkRenderPass>(7), nullptr);
   ExpectCalls("kept pass, not followed", "upgrades.forget_pass variants.keep_pass(7)");
   Set({.is_luma = true, .keeps = true});
   DetourDestroyRenderPass(DEVICE, Make<VkRenderPass>(7), nullptr);
   ExpectCalls("destroyed pass, Luma's", "driver.DestroyRenderPass(7)");

   const VkFramebufferCreateInfo framebuffer_info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = Make<VkRenderPass>(7), .width = 4};
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   const auto create = [&] { return DetourCreateFramebuffer(DEVICE, &framebuffer_info, nullptr, &framebuffer); };
   Set({});
   ExpectResult("framebuffer", create(), VK_SUCCESS, "upgrades.prepare driver.CreateFramebuffer(pass 99, 8) upgrades.framebuffer(pass 7, 4) live.framebuffer(pass 7) track.framebuffer(pass 7, 8)");
   Set({.has_pass = false});
   ExpectResult("framebuffer without its pass", create(), VK_ERROR_OUT_OF_HOST_MEMORY, "upgrades.prepare");
   Set({.answers = {{VK_ERROR_OUT_OF_DEVICE_MEMORY}}});
   ExpectResult("failed framebuffer", create(), VK_ERROR_OUT_OF_DEVICE_MEMORY, "upgrades.prepare driver.CreateFramebuffer(pass 99, 8)");
   Set({.is_luma = true});
   ExpectResult("framebuffer, Luma's", create(), VK_SUCCESS, "driver.CreateFramebuffer(pass 7, 4)");
   framebuffer = Make<VkFramebuffer>(7);
   Set({});
   device.objects->framebuffers.Add(framebuffer, std::make_shared<Tracking::Vulkan::Framebuffer>());
   DetourDestroyFramebuffer(DEVICE, framebuffer, nullptr);
   ExpectCalls("destroyed framebuffer", "live.forget_framebuffer upgrades.forget_framebuffer driver.DestroyFramebuffer(7)");
   if (device.objects->framebuffers.Find(framebuffer))
      Fail("destroyed framebuffer", "it is still known");
   Set({.is_luma = true});
   DetourDestroyFramebuffer(DEVICE, framebuffer, nullptr);
   ExpectCalls("destroyed framebuffer, Luma's", "driver.DestroyFramebuffer(7)");
}
} // namespace

int main()
{
   SetDriver();
   SetEvents();
   TestModules();
   TestGraphicsPipelines();
   TestOtherPipelines();
   TestLayouts();
   TestShaderObjects();
   TestRenamedShaders();
   TestImages();
   TestViews();
   TestPasses();
   std::printf("%d failures\n", failures);
   return failures;
}
