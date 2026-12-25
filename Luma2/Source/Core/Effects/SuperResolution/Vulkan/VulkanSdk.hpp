#pragma once

#include <expected>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <Windows.h>

#include "Hooks/HookScope.hpp"
#include "Resources/Resources.hpp"
#include "System/Paths.hpp"
#include "Utils/Strings.hpp"

// What Luma does for each of the upscaler SDKs
namespace Luma::Effects::SR::Vulkan::Sdk {
// A library next to Luma, whose calls aren't the game's. Each SDK's adds the functions it needs.
struct Library
{
   Library(const wchar_t* folder, const wchar_t* dll)
       : name(Utils::Strings::ToUtf8(dll)), module(LoadLibraryExW((System::Paths::GetRuntimeDirectory(folder, dll) / dll).c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
   {
      if (!module)
      {
         error = std::format("no {} next to Luma", name);
         return;
      }
      std::scoped_lock lock(users_mutex);
      if (users[module]++ == 0)
         Hooks::Scope::AddIgnoredModule(module);
   }

   Library(const Library&) = delete;
   Library& operator=(const Library&) = delete;

   ~Library()
   {
      if (!module)
         return;
      {
         std::scoped_lock lock(users_mutex);
         if (--users[module] == 0)
         {
            users.erase(module);
            Hooks::Scope::RemoveIgnoredModule(module);
         }
      }
      FreeLibrary(module);
   }

   template <typename Function>
   void Find(Function& function, const char* function_name)
   {
      if (!module)
         return;
      function = reinterpret_cast<Function>(GetProcAddress(module, function_name));
      if (!function)
         error = std::format("{} has no {}", name, function_name);
   }

   const std::string name;
   const HMODULE module;
   std::string error; // What is missing

private:
   // The last one of a module can go while another thread makes the next: the module must stay ignored then
   static inline std::mutex users_mutex;
   static inline std::map<HMODULE, int> users;
};

// One for all who use it
template <typename SdkLibrary>
std::expected<std::shared_ptr<const SdkLibrary>, std::string> Load()
{
   static std::mutex mutex;
   static std::weak_ptr<const SdkLibrary> loaded;
   std::scoped_lock lock(mutex);
   std::shared_ptr<const SdkLibrary> library = loaded.lock();
   if (!library)
      library = std::make_shared<const SdkLibrary>();
   if (!library->error.empty())
      return std::unexpected(library->error);
   loaded = library;
   return library;
}

// NGX's and XeSS's descriptions of a view have the same fields
template <typename ViewInfo>
ViewInfo GetViewInfo(const Resources::Database::Vulkan::Image& image)
{
   const VkExtent3D size = image.GetSize();
   VkImageSubresourceRange range = image.range;
   if (range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) // The view's, without the stencil
      range.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
   return {image.view, image.image, range, image.format, size.width, size.height};
}
} // namespace Luma::Effects::SR::Vulkan::Sdk
