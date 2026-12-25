// The AMD card that FSR 4's Vulkan library sees on another vendor's: only that library, only during Luma's calls of it, and another for each model.
// And the models each card gets.
// The hooks' originals are fakes, so it needs no device and no GPU lock. Exit code: the failures.

#include <array>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

#include "Compatibility/DXGI/DXGIFidelityFXSpoofing.hpp"
#include "Compatibility/Vulkan/VulkanFidelityFXSpoofing.hpp"
#include "Hooks/HookManager.hpp"
#include "Log/Log.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"

using namespace Luma;
namespace Spoofing = Compatibility::FidelityFX::Spoofing;

namespace {
constexpr uint32_t VENDOR = 0x10DE, FAMILY = 12, REVISION = 13;
constexpr LUID CARD = {0x1234, 5};

// Of gdi32, as the library fills it
struct Query
{
   UINT adapter;
   UINT type;
   void* data;
   UINT size;
};

int failures = 0;
std::map<std::string, void*> detours;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

// As Fsr4Provider::SetAdapter and D3D's auto_selectable have it
void CheckChoices()
{
   using Spoofing::Vulkan::Fsr4Choice;
   constexpr uint32_t INT8 = 1 << 2, INT8_RDNA2 = 1 << 3, INT8_LITE = 1 << 4;

   constexpr struct
   {
      const char* check;
      uint32_t vendor, device;
      const char* name;
      Fsr4Choice choice;
   } CARDS[] = {
      {"a Steam Deck gets INT8 Lite, and Auto takes it", 0x1002, 0x163F, "AMD Custom GPU 0405", {INT8_LITE, true}},
      {"an OLED one too", 0x1002, 0x1435, "AMD Custom GPU 0932 (RADV VANGOGH)", {INT8_LITE, true}},
      {"another Radeon is the library's to judge", 0x1002, 0x744C, "AMD Radeon RX 7900 XTX", {0, true}},
      {"an RTX gets every INT8 model", 0x10DE, 0x2702, "NVIDIA GeForce RTX 4080 SUPER", {INT8 | INT8_RDNA2 | INT8_LITE, false}},
      {"a GTX gets INT8", 0x10DE, 0x2184, "NVIDIA GeForce GTX 1660 Ti", {INT8, false}},
      {"so does an Arc", 0x8086, 0x56A0, "Intel(R) Arc(TM) A770 Graphics", {INT8, false}},
      {"the Deck's number on another vendor's card isn't a Deck", 0x8086, 0x163F, "Intel(R) Graphics", {INT8, false}},
   };

   for (const auto& card : CARDS)
      Check(Spoofing::Vulkan::ChooseFsr4(card.vendor, card.device, card.name) == card.choice, card.check);

   using enum ::FidelityFX::Fsr4Model;
   using Spoofing::Vulkan::ResolveFsr4Model;
   Check(ResolveFsr4Model(INT8_LITE, Auto) == Int8Lite && ResolveFsr4Model(INT8_LITE, Int8) == Int8Lite, "a card with one model runs that one, whatever is chosen");
   constexpr uint32_t ALL = INT8 | INT8_RDNA2 | INT8_LITE;
   Check(ResolveFsr4Model(ALL, Auto) == Int8 && ResolveFsr4Model(ALL, FP8) == Int8, "one with every model runs INT8 for Auto and for FP8");
   Check(ResolveFsr4Model(ALL, Int8Rdna2) == Int8Rdna2 && ResolveFsr4Model(ALL, Int8Lite) == Int8Lite, "and the chosen one otherwise");
   Check(ResolveFsr4Model(0, Int8) == Auto, "nothing is chosen for the library's own card");
}

void VKAPI_CALL GetRealProperties(VkPhysicalDevice, VkPhysicalDeviceProperties2* properties)
{
   properties->properties.vendorID = VENDOR;
   properties->properties.deviceID = 0x2702;
   if (auto* id = const_cast<VkPhysicalDeviceIDProperties*>(Utils::Vulkan::FindInChain<VkPhysicalDeviceIDProperties>(properties->pNext, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES)))
   {
      std::memcpy(id->deviceLUID, &CARD, sizeof(CARD));
      id->deviceLUIDValid = VK_TRUE;
   }
}

LONG APIENTRY QueryRealInfo(const Query*)
{
   return -1;
}

struct Card
{
   uint32_t vendor, device;
   LUID luid;

   bool IsReal() const { return vendor == VENDOR && std::memcmp(&luid, &CARD, sizeof(luid)) == 0; }
};

Card GetCard(bool with_id = true)
{
   VkPhysicalDeviceIDProperties id = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
   VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = with_id ? &id : nullptr};
   reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(detours.at("vkGetPhysicalDeviceProperties2"))(nullptr, &properties);
   Card card = {properties.properties.vendorID, properties.properties.deviceID};
   std::memcpy(&card.luid, id.deviceLUID, sizeof(card.luid));
   return card;
}

// Zeros where the driver's answer is the real one
Spoofing::Asic GetAsic(UINT type = 0)
{
   std::array<UINT, 152> data = {};
   const Query query = {.type = type, .data = data.data(), .size = sizeof(data)};
   reinterpret_cast<decltype(&QueryRealInfo)>(detours.at("D3DKMTQueryAdapterInfo"))(&query);
   return {data[FAMILY], data[REVISION]};
}
} // namespace

namespace Luma {
void Log::Write(Level, std::string_view) {}

void Hooks::Declare(std::span<const Hook> hooks)
{
   for (const Hook& hook : hooks)
   {
      const auto* const address = std::get_if<AddressTarget>(&hook.target);
      const std::string name = address ? address->name : std::get<ExportTarget>(hook.target).name;
      const bool is_vulkan = name.starts_with("vk");
      detours[name.substr(0, name.find(' '))] = hook.detour;
      *hook.original = is_vulkan ? reinterpret_cast<void*>(&GetRealProperties) : reinterpret_cast<void*>(&QueryRealInfo);
   }
}

void Hooks::InstallPending() {}
} // namespace Luma

int main()
{
   const HMODULE caller = GetModuleHandleW(nullptr);
   LoadLibraryW(L"gdi32.dll");
   CheckChoices();
   Check(Spoofing::Vulkan::Init() && Spoofing::Vulkan::Init() && detours.size() == 2, "it hooks the two functions, and nothing of DXGI");
   Check(GetCard().IsReal() && GetAsic().family == 0, "the card is the real one");
   LUID first = {};
   {
      const Spoofing::Scope scope(caller);
      const Card card = GetCard();
      const Spoofing::Asic asic = GetAsic();
      first = card.luid;
      Check(card.vendor == 0x1002 && card.device == 0x2702 && !card.IsReal(), "an AMD one for the library, with the rest of the real one");
      Check(asic.family == 145 && asic.revision == 1, "of RDNA 3, as in D3D");
      Check(GetAsic(1).family == 0, "only where the kernel driver is asked for it");
      Check(GetCard(false).vendor == VENDOR, "not where the library asks for something else");
   }
   Check(GetCard().IsReal() && GetAsic().family == 0, "the real one again after its call");
   {
      const Spoofing::Scope scope(caller, {143, 0x28});
      const Card card = GetCard();
      const Spoofing::Asic asic = GetAsic();
      Check(asic.family == 143 && asic.revision == 0x28, "another model's card");
      Check(std::memcmp(&card.luid, &first, sizeof(first)) != 0 && !card.IsReal(), "which the library doesn't take for the last");
   }
   {
      const Spoofing::Scope scope(GetModuleHandleW(L"ntdll.dll"));
      Check(GetCard().IsReal() && GetAsic().family == 0, "who else asks meanwhile gets the real one");
   }
   {
      const Spoofing::Scope scope(nullptr);
      Check(GetCard().IsReal(), "so does the library without a module to pretend for");
   }
   std::printf("%d failures\n", failures);
   return failures;
}
