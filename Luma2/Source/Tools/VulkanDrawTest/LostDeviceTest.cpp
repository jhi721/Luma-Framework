// What the report of a lost device says of invented command buffers and addresses. No GPU and no Vulkan call: Run.py runs it ahead of the others.
// Exit code: the failures.
#include <cstdio>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include "Validation/Vulkan/VulkanLostDevice.cpp"

using namespace Luma::Validation::Vulkan::LostDevice;

namespace {
int failures = 0;

void Check(const std::vector<std::string>& lines, const std::vector<std::string>& wanted, const char* what)
{
   const bool passed = lines == wanted;
   failures += !passed;
   printf("  %s %s\n", passed ? "ok  " : "FAIL", what);
   for (const std::string& line : passed ? std::vector<std::string>() : lines)
      printf("       has %s\n", line.c_str());
   for (const std::string& line : passed ? std::vector<std::string>() : wanted)
      printf("    wanted %s\n", line.c_str());
}

void Check(bool passed, const char* what)
{
   Check(passed ? std::vector<std::string>() : std::vector<std::string>{"false"}, {}, what);
}

template <typename Handle>
Handle ToHandle(uintptr_t value)
{
   return reinterpret_cast<Handle>(value);
}

std::shared_ptr<Recording> Record(uintptr_t handle, std::vector<Operation> operations, Progress progress)
{
   auto recording = std::make_shared<Recording>();
   recording->command_buffer = ToHandle<VkCommandBuffer>(handle);
   recording->last_mark = uint32_t(operations.size());
   recording->operations = std::move(operations);
   recording->progress = std::make_shared<Progress>(progress);
   return recording;
}

Operation Do(const char* name, bool is_marked = true)
{
   return {.name = name, .is_marked = is_marked};
}

Queue Submit(std::initializer_list<std::shared_ptr<const Recording>> recordings)
{
   return {.handle = ToHandle<VkQueue>(0x10), .kind = "graphics", .submitted = recordings};
}

std::string NoName(VkObjectType, uint64_t)
{
   return {};
}

const std::vector<Operation> DRAWS(6, Do("Draw"));

void CheckQueues()
{
   Check(Describe(Submit({}), NoName), {}, "a queue with nothing submitted has no line");

   // Ends in a game's dispatch with a replaced shader, after a pass of Luma's
   std::shared_ptr<Recording> stopped = Record(0x20,
      {Do("BeginRendering"), {.name = "Draw", .stage = "ps", .hash = 0xABC}, Do("EndRendering"), {.name = "Dispatch", .is_luma = true, .pass = 1}, {.name = "CopyImage", .is_luma = true},
         {.name = "Dispatch", .stage = "cs", .hash = 0x12345678, .is_replaced = true}, Do("CopyBuffer"), Do("Draw"), Do("Draw"), Do("FillBuffer")},
      {.done = 5, .begun = 8});
   stopped->passes = {"Bloom"};
   const auto get_name = [](VkObjectType type, uint64_t) { return std::string(type == VK_OBJECT_TYPE_QUEUE ? "Main" : "Frame"); };
   Check(Describe(Submit({stopped}), get_name),
      {"queue 0x10 \"Main\" (graphics), command buffer 0x20 \"Frame\" (the game's): 5 of 10 operations done, 3 more begun; around the first not done (>): "
       "EndRendering, Dispatch (Luma's \"Bloom\"), CopyImage (Luma's), >Dispatch cs 0x12345678 luma, CopyBuffer, Draw, Draw"},
      "the shader the queue stopped in, Luma's pass and the names");

   const std::shared_ptr<Recording> finished = Record(0x21, {Do("Draw"), Do("Dispatch")}, {.done = 2, .begun = 2});
   finished->is_luma = true;
   const std::shared_ptr<Recording> waiting = Record(0x22, DRAWS, {});
   Check(Describe(Submit({finished, waiting, waiting}), NoName),
      {"queue 0x10 (graphics), command buffer 0x22 (the game's): 0 of 6 operations done; around the first not done (>): >Draw, Draw, Draw, Draw",
         "queue 0x10 (graphics): the last done before that: Dispatch in command buffer 0x21 (Luma's)", "queue 0x10 (graphics): 1 more command buffers didn't begin"},
      "a command buffer that didn't begin, the last operation before it and one that waits");
   Check(Describe(Submit({finished}), NoName), {"queue 0x10 (graphics): every command buffer finished, the last with Dispatch in command buffer 0x21 (Luma's)"}, "a queue that finished");

   const std::shared_ptr<Recording> begun = Record(0x23, DRAWS, {.done = 6 - 1, .begun = 6});
   const std::vector<std::string> many = Describe(Submit({begun, begun, begun, begun, begun, begun}), NoName);
   Check(many.size() == 5 && many.back() == "queue 0x10 (graphics): 2 more command buffers began and didn't finish", "only the first four are described");

   Queue unfollowed = Submit({});
   unfollowed.unfollowed = 3;
   Check(Describe(unfollowed, NoName), {"queue 0x10 (graphics): 3 command buffers couldn't be followed"}, "those without a progress are told");

   begun->is_simultaneous = true;
   Check(Describe(Submit({begun}), NoName),
      {"queue 0x10 (graphics), command buffer 0x23 (the game's): 5 of 6 operations done, 1 more begun, in one of the times it was submitted; around the first not done (>): Draw, Draw, Draw, >Draw"},
      "a command buffer submitted more than once at a time");
}

void CheckSecondaries()
{
   // In a pass of secondary command buffers nothing is written but in them
   const auto record = [](Progress first, Progress second, uint32_t done) {
      std::shared_ptr<Recording> recording =
         Record(0x30, {Do("Draw"), Do("BeginRenderPass"), Do("ExecuteCommands", false), Do("EndRenderPass", false), Do("Dispatch")}, {.done = done, .begun = 2});
      recording->secondaries[2] = {Record(0x31, DRAWS, first), Record(0x32, DRAWS, second)};
      return recording;
   };
   Check(Describe(Submit({record({.done = 6, .begun = 6}, {.done = 1, .begun = 3}, 1)}), NoName),
      {"queue 0x10 (graphics), command buffer 0x30 (the game's): 2 of 5 operations done; around the first not done (>): Draw, BeginRenderPass, >ExecuteCommands, EndRenderPass, Dispatch",
         "   in its secondary command buffer 0x32 (the game's): 1 of 6 operations done, 2 more begun; around the first not done (>): Draw, >Draw, Draw, Draw, Draw"},
      "the secondary command buffer it stopped in");
   Check(Describe(Submit({record({.done = 6, .begun = 6}, {.done = 6, .begun = 6}, 1)}), NoName),
      {"queue 0x10 (graphics), command buffer 0x30 (the game's): 3 of 5 operations done; around the first not done (>): Draw, BeginRenderPass, ExecuteCommands, >EndRenderPass, Dispatch"},
      "after secondary command buffers that finished");
   Check(Describe(Submit({record({}, {}, 1)}), NoName),
      {"queue 0x10 (graphics), command buffer 0x30 (the game's): 1 of 5 operations done, 1 more begun; around the first not done (>): Draw, >BeginRenderPass, ExecuteCommands, EndRenderPass, Dispatch"},
      "ahead of secondary command buffers that didn't begin");
}

void CheckFinished()
{
   const std::shared_ptr<Recording> finished = Record(0x40, DRAWS, {.done = 6, .begun = 6}), stopped = Record(0x41, DRAWS, {.done = 5, .begun = 6});
   Queue queue = Submit({finished, finished, finished, stopped, finished});
   RemoveFinished(queue);
   Check(queue.submitted.size() == 3 && queue.submitted[1] == stopped, "only the last of the finished ones is kept, and all after one that isn't");
   Check(!IsFinished(*Record(0x42, {}, {})) && IsFinished(*Record(0x42, {}, {.done = 0})), "an empty command buffer is finished once it's reached");
   const std::shared_ptr<Recording> shared = Record(0x44, DRAWS, {.done = 6, .begun = 6}), running = Record(0x45, DRAWS, {.done = 5, .begun = 6});
   Check(CanRestart(*shared) && CanRestart(*running), "a command buffer that is submitted again starts from nothing");
   shared->is_simultaneous = running->is_simultaneous = true;
   Check(CanRestart(*shared) && !CanRestart(*running), "but for one that may run more than once at a time and hasn't finished");
   // Its end can't be marked between two parts of a rendering
   const std::shared_ptr<Recording> suspended = Record(0x43, DRAWS, {.done = 5, .begun = 6});
   suspended->last_mark = 5;
   Check(IsFinished(*suspended), "one that ends in a suspended rendering is finished at its last mark");
}

void CheckAddresses()
{
   Objects objects;
   const std::vector<std::string> nothing = {"no object is there, nor was one lately"};
   Check(objects.Describe(0x1000, 0x1000), nothing, "an address nobody had");
   objects.Bind(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x1, 0x10000, 0x10000);
   objects.Bind(VK_OBJECT_TYPE_BUFFER, 0x2, 0x12000, 0x800);
   objects.Bind(VK_OBJECT_TYPE_IMAGE, 0x3, 0x13000, 0x1000);
   objects.Name(VK_OBJECT_TYPE_BUFFER, 0x2, "Particles");
   const std::string memory = "existing memory 0x1, 0x10000 bytes at 0x10000";
   Check(objects.Describe(0x12400, 1), {"existing buffer 0x2 \"Particles\", 0x800 bytes at 0x12000", memory}, "the objects at an address, the smallest first");
   Check(objects.Describe(0x12800, 1), {memory}, "the byte after a buffer isn't its");
   Check(objects.Describe(0x127FF, 0x1000), {"existing buffer 0x2 \"Particles\", 0x800 bytes at 0x12000", memory}, "an address that is only known to a page");
   Check(objects.Describe(0x12FFF, 0x2000), {"existing buffer 0x2 \"Particles\", 0x800 bytes at 0x12000", "existing image 0x3, 0x1000 bytes at 0x13000", memory}, "and to two");
   Check(objects.Describe(0x1FFFF, 0), {memory}, "without a precision, at the last byte");
   Check(objects.Describe(0x20000, 1), nothing, "past the last byte");

   objects.Unbind(VK_OBJECT_TYPE_BUFFER, 0x2, 0x12000);
   Check(objects.Describe(0x12400, 1), {memory, "recently freed buffer 0x2 \"Particles\", 0x800 bytes at 0x12000"}, "a buffer that was freed, by its name");
   // Its handle is another's now
   objects.Bind(VK_OBJECT_TYPE_BUFFER, 0x2, 0x12000, 0x400);
   Check(objects.Describe(0x12000, 1), {"existing buffer 0x2, 0x400 bytes at 0x12000", memory, "recently freed buffer 0x2 \"Particles\", 0x800 bytes at 0x12000"}, "its handle and place taken by another, without its name");
   objects.Unbind(VK_OBJECT_TYPE_BUFFER, 0x2, 0x99000);
   Check(objects.Describe(0x99000, 1), nothing, "the end of a binding nobody knows");
   for (const uint64_t size : {0x100, 0x200})
      objects.Bind(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x4, 0x30000, size);
   Check(objects.Describe(0x30000, 1), {"existing memory 0x4, 0x200 bytes at 0x30000"}, "a binding that is told twice");
   for (int i = 0; i < 2; i++)
      objects.Unbind(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x4, 0x30000);
   Check(objects.Describe(0x30000, 1), {"recently freed memory 0x4, 0x200 bytes at 0x30000"}, "and its end");
   // As AMD's driver tells of two images in one memory
   objects.Name(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x6, "Textures");
   for (const uint64_t address : {0x40000, 0x41000})
      objects.Bind(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x6, address, 0x1000);
   for (const uint64_t address : {0x41000, 0x40000})
      objects.Unbind(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x6, address);
   Check(objects.Describe(0x40000, 1), {"recently freed memory 0x6 \"Textures\", 0x1000 bytes at 0x40000"}, "a memory that is told of in parts keeps its name for each");
   Check(objects.FindName(VK_OBJECT_TYPE_DEVICE_MEMORY, 0x6).empty(), "until the last one's end");
   objects.Name(VK_OBJECT_TYPE_IMAGE_VIEW, 0x5, "View");
   Check(objects.FindName(VK_OBJECT_TYPE_IMAGE_VIEW, 0x5).empty() && objects.FindName(VK_OBJECT_TYPE_BUFFER, 0x5).empty(), "an object without memory has no name to keep");
   objects.Name(VK_OBJECT_TYPE_COMMAND_BUFFER, 0xFFFFFFFF80000010, "Signed");
   Check((objects.FindName(VK_OBJECT_TYPE_COMMAND_BUFFER, 0x80000010) == "Signed") == (sizeof(void*) == 4), "a 32 bit handle is the same with its sign and without");
   for (uint64_t i = 0; i < 5000; i++)
   {
      objects.Bind(VK_OBJECT_TYPE_BUFFER, 0x100 + i, 0x50000, 0x10);
      objects.Unbind(VK_OBJECT_TYPE_BUFFER, 0x100 + i, 0x50000);
   }
   const std::vector<std::string> freed = objects.Describe(0x50000, 1);
   Check(freed.size() == 16 && freed[0] == "recently freed buffer 0x1487, 0x10 bytes at 0x50000", "the latest sixteen of many");
   Check(objects.Describe(0x12400, 1), {memory}, "the oldest are forgotten");
}
} // namespace

int main()
{
   CheckQueues();
   CheckSecondaries();
   CheckFinished();
   CheckAddresses();
   return failures;
}
