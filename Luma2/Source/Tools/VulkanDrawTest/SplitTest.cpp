// The app that splits its own command buffers through the module, where the draw test's runs with LUMA_TEST_SPLIT only do it before draws: what is
// bound before a split and used after it, and the lives of the parts.
// Usage: SplitTest.exe nvidia|amd <the module's vulkan-1.dll>. Exit code: the failures.

#include <array>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"

namespace {
// clang-format off
#define VK_SPLIT_TEST_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdBeginConditionalRenderingEXT) X(vkCmdEndConditionalRenderingEXT) \
   X(vkCmdBindTransformFeedbackBuffersEXT) X(vkCmdBeginTransformFeedbackEXT) X(vkCmdEndTransformFeedbackEXT) X(vkCmdCopyBuffer) X(vkCmdSetEvent) X(vkCmdWaitEvents) \
   X(vkCreateEvent) X(vkDestroyEvent) X(vkQueueSubmit2) X(vkWaitSemaphores) X(vkGetSemaphoreCounterValue) X(vkResetCommandBuffer) X(vkResetCommandPool)
// clang-format on
VK_SPLIT_TEST_FUNCTIONS(DECLARE)

constexpr uint32_t SIZE = 16;
constexpr VkFormat FORMAT = VK_FORMAT_R32_SFLOAT;
constexpr VkBufferUsageFlags COPIED = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
const char* (*split)(VkCommandBuffer) = nullptr; // Why not, empty if it did
bool (*tag)(VkDevice, VkCommandBuffer, const char*) = nullptr;
bool (*is_tagged)(VkDevice, const char*) = nullptr;
VkQueue queue = VK_NULL_HANDLE;
VkCommandPool pool = VK_NULL_HANDLE;
VkFence fence = VK_NULL_HANDLE;

void ExpectSplit(VkCommandBuffer commands, const char* what)
{
   const std::string error = split(commands);
   Report(error.empty(), what, error);
}

void ExpectValue(const std::string& what, float found, float wanted)
{
   Report(found == wanted, what, found == wanted ? "" : std::to_string(found) + " instead of " + std::to_string(wanted));
}

float Read(const Buffer& buffer, size_t index = 0)
{
   float value = 0.f;
   memcpy(&value, buffer.data + index * sizeof(value), sizeof(value));
   return value;
}

// After everything and before everything
void Synchronize(VkCommandBuffer commands)
{
   constexpr VkMemoryBarrier BARRIER = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr);
}

void Fill(VkCommandBuffer commands, const Buffer& buffer, float value)
{
   uint32_t bits = 0;
   memcpy(&bits, &value, sizeof(bits));
   vkCmdFillBuffer(commands, buffer.buffer, 0, VK_WHOLE_SIZE, bits);
}

void CopyValue(VkCommandBuffer commands, const Buffer& from, const Buffer& to, uint32_t index = 0)
{
   const VkBufferCopy copy = {.dstOffset = index * sizeof(float), .size = sizeof(float)};
   vkCmdCopyBuffer(commands, from.buffer, to.buffer, 1, &copy);
}

void SubmitAndWait(VkCommandBuffer commands)
{
   Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
   WaitAndReset(fence);
}

struct Target
{
   Target() : view(CreateView(image, FORMAT)) {}

   void BeginPass(VkCommandBuffer commands, VkRenderingFlags flags = 0) const
   {
      const VkRenderingAttachmentInfo attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = view,
         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      const VkRenderingInfo info = {
         .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .flags = flags, .renderArea = {{0, 0}, {SIZE, SIZE}}, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &attachment};
      vkCmdBeginRendering(commands, &info);
   }

   VkImage image = CreateBoundImage(GetImageInfo(SIZE, SIZE, FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
   VkImageView view = VK_NULL_HANDLE;
};

VkPipeline CreatePipeline(VkPipelineLayout layout, const char* shader, const char* entry, bool with_vertices)
{
   GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader(shader), entry), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("TargetPS"), "TargetPS"));
   constexpr VkVertexInputBindingDescription BINDING = {.stride = 2 * sizeof(float)};
   constexpr VkVertexInputAttributeDescription ATTRIBUTE = {.format = VK_FORMAT_R32G32_SFLOAT};
   if (with_vertices)
   {
      state.vertex_input.vertexBindingDescriptionCount = state.vertex_input.vertexAttributeDescriptionCount = 1;
      state.vertex_input.pVertexBindingDescriptions = &BINDING;
      state.vertex_input.pVertexAttributeDescriptions = &ATTRIBUTE;
   }
   const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &FORMAT};
   state.info.pNext = &rendering;
   return state.Create();
}

// Nothing is bound after the splits but what the module binds
void TestState(VkPipelineLayout layout)
{
   constexpr std::array<float, 8> VERTICES = {9.f, 9.f, -1.f, -1.f, 3.f, -1.f, -1.f, 3.f};
   constexpr std::array<uint16_t, 4> INDICES = {9, 0, 1, 2}; // From the second on, with the vertices from the second on
   constexpr VkDeviceSize VERTICES_OFFSET = 2 * sizeof(float), INDICES_OFFSET = sizeof(uint16_t), START = 0;
   const Buffer vertices = CreateBuffer(sizeof(VERTICES), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT), indices = CreateBuffer(sizeof(INDICES), VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
   memcpy(vertices.data, VERTICES.data(), sizeof(VERTICES));
   memcpy(indices.data, INDICES.data(), sizeof(INDICES));
   const Buffer captured = CreateBuffer(3 * 4 * sizeof(float), VK_BUFFER_USAGE_TRANSFORM_FEEDBACK_BUFFER_BIT_EXT), storage = CreateBuffer(sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   const Buffer value = CreateBuffer(sizeof(float), COPIED), values = CreateBuffer(3 * sizeof(float), COPIED);
   const Buffer pixels = CreateBuffer(2 * SIZE * SIZE * sizeof(float), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const VkPipeline triangle = CreatePipeline(layout, "PositionVS", "PositionVS", true), feedback = CreatePipeline(layout, "TrackingFeedback", "main", false);
   constexpr VkDescriptorSetLayoutBinding BINDING = {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT};
   constexpr VkDescriptorPoolSize POOL_SIZE = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
   const VkDescriptorSetLayout set_layout = CreateSetLayout({&BINDING, 1});
   const VkDescriptorSet set = AllocateSet(CreateSetPool(1, {&POOL_SIZE, 1}), set_layout);
   const VkDescriptorBufferInfo buffer = {.buffer = storage.buffer, .range = VK_WHOLE_SIZE};
   const VkWriteDescriptorSet write = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer};
   vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   const VkPipelineLayout compute_layout = CreatePipelineLayout({&set_layout, 1});
   const VkPipeline compute = CreateComputePipeline(compute_layout, LoadShader("PlainCS"), "PlainCS");
   constexpr VkEventCreateInfo EVENT = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
   const VkEvent event = CREATE(Event, EVENT);
   const Target targets[2];

   const VkCommandBuffer commands = AllocateCommands(pool);
   Begin(commands);
   constexpr VkViewport VIEWPORT = {.width = SIZE, .height = SIZE, .maxDepth = 1.f};
   constexpr VkRect2D AREA = {{0, 0}, {SIZE, SIZE}};
   for (const Target& target : targets)
      Transition(commands, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute);
   vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, compute_layout, 0, 1, &set, 0, nullptr);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, triangle);
   vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
   vkCmdSetScissor(commands, 0, 1, &AREA);
   vkCmdBindVertexBuffers(commands, 0, 1, &vertices.buffer, &VERTICES_OFFSET);
   vkCmdBindIndexBuffer(commands, indices.buffer, INDICES_OFFSET, VK_INDEX_TYPE_UINT16);
   vkCmdBindTransformFeedbackBuffersEXT(commands, 0, 1, &captured.buffer, &START, nullptr);
   Fill(commands, value, 1.f);
   Synchronize(commands);
   CopyValue(commands, value, values, 0);

   ExpectSplit(commands, "a split outside of a pass");
   Synchronize(commands);
   Fill(commands, value, 2.f);
   Synchronize(commands);
   CopyValue(commands, value, values, 1);
   vkCmdDispatch(commands, 1, 1, 1);
   targets[0].BeginPass(commands);
   vkCmdDrawIndexed(commands, 3, 1, 0, 0, 0);
   vkCmdEndRendering(commands);
   vkCmdSetEvent(commands, event, VK_PIPELINE_STAGE_TRANSFER_BIT);

   ExpectSplit(commands, "another one in the same command buffer");
   constexpr VkMemoryBarrier COPIES = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT};
   vkCmdWaitEvents(commands, 1, &event, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 1, &COPIES, 0, nullptr, 0, nullptr);
   Fill(commands, value, 3.f);
   Synchronize(commands);
   CopyValue(commands, value, values, 2);
   targets[1].BeginPass(commands);
   vkCmdDrawIndexed(commands, 3, 1, 0, 0, 0);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, feedback);
   vkCmdBeginTransformFeedbackEXT(commands, 0, 0, nullptr, nullptr);
   vkCmdDraw(commands, 3, 1, 0, 0);
   vkCmdEndTransformFeedbackEXT(commands, 0, 0, nullptr, nullptr);
   vkCmdEndRendering(commands);
   for (size_t i = 0; i < std::size(targets); i++)
   {
      Transition(commands, targets[i].image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      CopyToBuffer(commands, targets[i].image, SIZE, SIZE, pixels, i * SIZE * SIZE * sizeof(float));
   }
   Synchronize(commands);
   End(commands);
   SubmitAndWait(commands);
   for (uint32_t i = 0; i < 3; i++)
      ExpectValue("the commands of part " + std::to_string(i) + ", in their order", Read(values, i), float(i + 1));
   ExpectValue("the draw after a split has its vertices and indices", Read(pixels), 0.5f);
   ExpectValue("so has the one after the second", Read(pixels, SIZE * SIZE), 0.5f);
   uint32_t written = 0;
   memcpy(&written, storage.data, sizeof(written));
   Report(written == 3, "the dispatch has its set", std::to_string(written));
   ExpectValue("transform feedback has its buffer", Read(captured, 11), 1.f);
}

VkSemaphore CreateTimeline()
{
   constexpr VkSemaphoreTypeCreateInfo TYPE = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   return CreateSemaphoreObject(&TYPE);
}

// Each with a wait and a signal, by the old submit and the new one
void TestSubmits()
{
   const Buffer value = CreateBuffer(sizeof(float), COPIED), middle = CreateBuffer(sizeof(float), COPIED), last = CreateBuffer(sizeof(float), COPIED);
   const VkCommandBuffer first = AllocateCommands(pool), second = AllocateCommands(pool);
   Begin(first);
   Fill(first, value, 4.f);
   Synchronize(first);
   ExpectSplit(first, "a split in the first of two submits");
   CopyValue(first, value, middle);
   End(first);
   Begin(second);
   Fill(second, value, 5.f); // After the first one's last part
   Synchronize(second);
   ExpectSplit(second, "one in the second");
   CopyValue(second, middle, last);
   Synchronize(second);
   End(second);

   const VkSemaphore timeline = CreateTimeline();
   constexpr uint64_t DONE = 1, ALL_DONE = 2;
   const VkTimelineSemaphoreSubmitInfo values = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .signalSemaphoreValueCount = 1, .pSignalSemaphoreValues = &DONE};
   const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values, .commandBufferCount = 1, .pCommandBuffers = &first, .signalSemaphoreCount = 1, .pSignalSemaphores = &timeline};
   Check(vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");
   const VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = timeline, .value = DONE, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT},
                               signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = timeline, .value = ALL_DONE, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
   const VkCommandBufferSubmitInfo submitted = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = second};
   const VkSubmitInfo2 info2 = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
      .waitSemaphoreInfoCount = 1,
      .pWaitSemaphoreInfos = &wait,
      .commandBufferInfoCount = 1,
      .pCommandBufferInfos = &submitted,
      .signalSemaphoreInfoCount = 1,
      .pSignalSemaphoreInfos = &signal};
   Check(vkQueueSubmit2(queue, 1, &info2, fence), "vkQueueSubmit2");
   WaitAndReset(fence);
   uint64_t reached = 0;
   Check(vkGetSemaphoreCounterValue(device, timeline, &reached), "vkGetSemaphoreCounterValue");
   Report(reached == ALL_DONE, "both submits signaled", std::to_string(reached));
   ExpectValue("the second submit has what the first one's last part wrote", Read(last), 4.f);
}

// The frame has the textures of both parts once they are submitted, and not before
void TestTags()
{
   const auto expect = [](const char* what, bool wanted) {
      const bool head = is_tagged(device, "split_head"), tail = is_tagged(device, "split_tail");
      Report(head == wanted && tail == wanted, what, std::to_string(head) + ", " + std::to_string(tail));
   };
   const VkCommandBuffer commands = AllocateCommands(pool);
   for (const bool submitted : {false, true})
   {
      Begin(commands);
      Report(tag(device, commands, "split_head"), "a tag before a split");
      ExpectSplit(commands, "the split after it");
      Report(tag(device, commands, "split_tail"), "a tag after the split");
      End(commands);
      expect("neither is the frame's before the submit", false);
      if (!submitted)
         continue;
      SubmitAndWait(commands);
      expect("both are after it", true);
   }
}

// The parts of a recording that is given up, and those of one that is submitted again
void TestLives()
{
   const Buffer value = CreateBuffer(sizeof(float), COPIED);
   const VkCommandBuffer commands = AllocateCommands(pool);
   for (const bool reset : {false, true}) // By the next vkBeginCommandBuffer, or before it
   {
      Begin(commands);
      Fill(commands, value, 6.f);
      ExpectSplit(commands, "a split in a command buffer that isn't submitted");
      Fill(commands, value, 7.f);
      End(commands);
      if (reset)
         Check(vkResetCommandBuffer(commands, 0), "vkResetCommandBuffer");
   }
   Begin(commands);
   Fill(commands, value, 8.f);
   Synchronize(commands);
   End(commands);
   SubmitAndWait(commands);
   ExpectValue("only the last recording runs", Read(value), 8.f);

   // Each submit moves the values on by one
   const Buffer from = CreateBuffer(4 * sizeof(float), COPIED), to = CreateBuffer(4 * sizeof(float), COPIED);
   constexpr std::array<float, 4> START = {9.f};
   memcpy(from.data, START.data(), sizeof(START));
   memcpy(to.data, START.data(), sizeof(START));
   constexpr VkCommandBufferBeginInfo AGAIN = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   Check(vkBeginCommandBuffer(commands, &AGAIN), "vkBeginCommandBuffer");
   constexpr VkBufferCopy MOVE = {.dstOffset = sizeof(float), .size = 3 * sizeof(float)}, BACK = {.size = 4 * sizeof(float)};
   Synchronize(commands);
   vkCmdCopyBuffer(commands, from.buffer, to.buffer, 1, &MOVE);
   ExpectSplit(commands, "a split in a command buffer that is submitted twice");
   Synchronize(commands);
   vkCmdCopyBuffer(commands, to.buffer, from.buffer, 1, &BACK);
   Synchronize(commands);
   End(commands);
   for (uint32_t i = 1; i <= 2; i++)
   {
      SubmitAndWait(commands);
      Report(Read(from, i) == 9.f && Read(from, i + 1) == 0.f, "both parts run in submit " + std::to_string(i), std::to_string(Read(from, i)) + ", " + std::to_string(Read(from, i + 1)));
   }

   // With the pool and with the command buffer, as the parts are
   const VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = FindGraphicsFamily()};
   VkCommandPool other = VK_NULL_HANDLE;
   Check(vkCreateCommandPool(device, &info, nullptr, &other), "vkCreateCommandPool");
   VkCommandBuffer freed = AllocateCommands(other);
   const VkCommandBuffer kept = AllocateCommands(other);
   for (const char* const what : {"a split before the pool's reset", "one after it"})
   {
      for (const VkCommandBuffer recorded : {freed, kept})
      {
         Begin(recorded);
         Fill(recorded, value, 10.f);
         ExpectSplit(recorded, what);
         Synchronize(recorded);
         Fill(recorded, value, 11.f);
         Synchronize(recorded);
         End(recorded);
         SubmitAndWait(recorded);
      }
      ExpectValue("its last part ran", Read(value), 11.f);
      memset(value.data, 0, sizeof(float));
      if (std::string_view(what) != "one after it")
         Check(vkResetCommandPool(device, other, 0), "vkResetCommandPool");
   }
   vkFreeCommandBuffers(device, other, 1, &freed);
   vkDestroyCommandPool(device, other, nullptr);
}

void TestRefusals()
{
   const Target target;
   const auto expect_refusal = [](VkCommandBuffer commands, const char* wanted) {
      const std::string error = split(commands);
      Report(error == wanted, std::string("no split, ") + wanted, error);
   };
   const VkCommandBuffer secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY), commands = AllocateCommands(pool);
   constexpr VkCommandBufferInheritanceInfo INHERITANCE = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
   Begin(secondary, &INHERITANCE, false);
   expect_refusal(secondary, "it's a secondary command buffer");
   End(secondary);
   constexpr VkCommandBufferBeginInfo SIMULTANEOUS = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
   Check(vkBeginCommandBuffer(commands, &SIMULTANEOUS), "vkBeginCommandBuffer");
   expect_refusal(commands, "the game may submit it again while it runs");
   End(commands);

   const Buffer condition = CreateBuffer(sizeof(uint32_t), VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT);
   const VkConditionalRenderingBeginInfoEXT conditional = {.sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = condition.buffer};
   constexpr VkQueryPoolCreateInfo POOL = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
   const VkQueryPool queries = CREATE(QueryPool, POOL);
   Begin(commands);
   Transition(commands, target.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   target.BeginPass(commands);
   expect_refusal(commands, "it's in a render pass");
   vkCmdEndRendering(commands);
   vkCmdBeginConditionalRenderingEXT(commands, &conditional);
   expect_refusal(commands, "conditional rendering is on");
   vkCmdEndConditionalRenderingEXT(commands);
   vkCmdResetQueryPool(commands, queries, 0, 1);
   vkCmdBeginQuery(commands, queries, 0, 0);
   expect_refusal(commands, "a query is active");
   vkCmdEndQuery(commands, queries, 0);
   ExpectSplit(commands, "a split once none of it is on");
   Synchronize(commands);
   target.BeginPass(commands, VK_RENDERING_SUSPENDING_BIT);
   vkCmdEndRendering(commands);
   expect_refusal(commands, "it's between two parts of a suspended dynamic rendering");
   target.BeginPass(commands, VK_RENDERING_RESUMING_BIT);
   vkCmdEndRendering(commands);
   ExpectSplit(commands, "a split after the last of them");
   End(commands);
   SubmitAndWait(commands);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>", argc);
   SetEnvironmentVariableA("LUMA_TEST_SPLIT", "calls");
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   split = reinterpret_cast<const char* (*)(VkCommandBuffer)>(GetProcAddress(luma, "LumaSplit"));
   const auto check = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaSplitCheck"));
   tag = reinterpret_cast<decltype(tag)>(GetProcAddress(luma, "LumaSplitTag"));
   is_tagged = reinterpret_cast<decltype(is_tagged)>(GetProcAddress(luma, "LumaSplitIsTagged"));
   if (!split || !check || !tag || !is_tagged)
      Fail("the module isn't this test's", 0);

   CreateInstance("Luma split test", VK_API_VERSION_1_3, &OnMessage);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME};
   VkPhysicalDeviceConditionalRenderingFeaturesEXT conditional = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT, .conditionalRendering = VK_TRUE};
   VkPhysicalDeviceTransformFeedbackFeaturesEXT feedback = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT, .pNext = &conditional, .transformFeedback = VK_TRUE};
   VkPhysicalDeviceVulkan12Features features12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &feedback, .timelineSemaphore = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(std::size(EXTENSIONS)),
      .ppEnabledExtensionNames = EXTENSIONS});
   VK_SPLIT_TEST_FUNCTIONS(LOAD_DEVICE)
   queue = GetQueue(family);
   pool = CreateCommandPool(family);
   fence = CreateFence();
   const VkPipelineLayout layout = CreatePipelineLayout({});

   TestState(layout);
   TestSubmits();
   TestTags();
   TestLives();
   TestRefusals();
   DestroyDevice();
   // Without a device beside its own: it leaves names of commands that no split may be made with
   const std::string failed = check();
   Report(failed.empty(), "the order of the driver's calls", failed);
   EndApp();
}
