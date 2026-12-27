#include "Trace/Stats.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/ShadersModule.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"
#include "Trace/D3D12/D3D12Stats.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"

namespace Luma {
namespace Trace {
namespace Stats {
bool HasData()
{
   return D3D12::HasData() || Vulkan::HasData();
}

std::filesystem::path Write()
{
   // A process can have both: a Vulkan game's frame generation or video is on a D3D12 device
   const std::shared_ptr<Shaders::Store> store = Shaders::GetShownStore();
   const bool vulkan = Vulkan::HasData() && (!D3D12::HasData() || (store && store->api == Api::Vulkan));
   return vulkan ? Vulkan::Write() : D3D12::Write();
}

std::string Quote(std::string_view text)
{
   std::string quoted = "\"";
   for (const char c : text)
   {
      if (c == '"' || c == '\\')
         quoted += '\\';
      quoted += c;
   }
   return quoted + '"';
}

std::string DescribeShaders()
{
   std::string text;
   std::map<std::string, uint32_t> targets;
   uint32_t dxil = 0;
   std::vector<std::string> hashes;
   for (const Shaders::Database::Shader* shader : Shaders::Database::GetShaders())
   {
      hashes.push_back(std::format("\"0x{:08X} {}\"", shader->hash, shader->target));
      targets[shader->target.empty() ? "unknown" : shader->target]++;
      const std::optional<Shaders::Container::Program> program = Shaders::Container::GetProgram(shader->bytecode.Read());
      dxil += program && program->dxil;
   }
   text += std::format("  \"shader_targets\": {},\n  \"dxil_shaders\": {},\n", ToObject(targets), dxil);
   std::ranges::sort(hashes);
   std::string hash_list;
   for (const std::string& hash : hashes)
      hash_list += std::format("{}{}", hash_list.empty() ? "" : ", ", hash);
   text += std::format("  \"shader_hashes\": [{}],\n", hash_list);

   std::string found;
   std::string missing;
   std::set<uint32_t> replaced;
   for (const std::shared_ptr<Shaders::Store>& store : Shaders::GetStores())
   {
      for (const Shaders::Variants::Variant& variant : Shaders::Variants::GetAll(*store))
         replaced.insert(variant.hash);
   }
   std::set<uint32_t> created_keys; // Of DXVK's shaders
   for (const Shaders::Database::Shader* shader : Shaders::Database::GetShaders())
      created_keys.insert(Shaders::GetKeyHash(shader->hash));
   for (const uint32_t hash : replaced)
   {
      std::string& hash_text = Shaders::Database::Find(hash) || created_keys.contains(hash) ? found : missing;
      hash_text += std::format("{}\"0x{:08X}\"", hash_text.empty() ? "" : ", ", hash);
   }
   text += std::format("  \"replaced_hashes_created\": [{}],\n  \"replaced_hashes_not_created\": [{}],\n", found, missing);
   return text;
}

std::filesystem::path WriteReport(std::wstring_view name, std::string report, std::function<std::string()> describe)
{
   const std::filesystem::path path = System::Paths::GetDump() / name;
   System::Jobs::Queue(
      "API stats",
      [path, report = std::move(report), describe = std::move(describe)]() mutable {
         // The shader lists from here (the database and variants are read from any thread)
         if (const size_t at = report.find(SHADERS_MARKER); at != std::string::npos)
            report.replace(at, SHADERS_MARKER.size(), describe());
         std::error_code error;
         std::filesystem::create_directories(path.parent_path(), error);
         std::ofstream file(path, std::ios::binary | std::ios::trunc);
         file << report;
      },
      [] { return System::Jobs::Outcome{}; }, System::Jobs::Priority::Low);
   return path;
}

bool HasNewCapture(uint64_t& written)
{
   const std::shared_ptr<const Capture::Frame> capture = Capture::GetLast();
   return capture && std::exchange(written, capture->id) != capture->id;
}
} // namespace Stats
} // namespace Trace
} // namespace Luma
#endif
