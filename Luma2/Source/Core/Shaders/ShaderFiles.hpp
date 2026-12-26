#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Shaders/Shaders.hpp"

namespace Luma {
namespace Shaders {
namespace Files {
enum class Kind : uint8_t
{
   // "Name_0x12345678.ps_5_0.hlsl": replaces the game shaders of its hashes. A shader DXVK translated is named by DXVK's key instead
   // (ShaderDxvkKey.hpp), one per DXVK generation: "Name_fs.<32 digits>_FS_<40 digits>.ps_5_0.hlsl". It has D3D's registers and semantics
   // (ShaderDxvkBindings.hpp), while one named by the hash of the SPIR-V has the bindings of that SPIR-V.
   Replacement,
   // "Luma_Name.ps_5_0.hlsl" (or any file under Core/): Luma's own shaders, the programs found by name or registered with AddCustom
   Custom,
};

struct Hash
{
   uint32_t value = 0; // DxvkKey::GetHash of a DXVK key
   // Compiling for this hash defines "_<text>", with the 8 characters after "0x" as written, or the key with its '.' as '_'
   std::string text;

   friend bool operator==(const Hash&, const Hash&) = default;
};

// A program of one of Luma's files: the "Luma_Name.ps_5_0.hlsl" one, or those registered with AddCustom
struct Declaration
{
   std::string name;
   std::string target; // "ps_5_0"
   std::string entry = "main";
   std::vector<std::pair<std::string, std::string>> defines;

   friend bool operator==(const Declaration&, const Declaration&) = default;
};

struct File
{
   std::string path; // From the Shaders root, '/' separated
   Kind kind = Kind::Replacement;
   std::string name; // Without ".hlsl": "Luma_Copy_PS.ps_5_0", "Output_HDR_0x########.ps_5_0"
   std::string target; // Replacements: "ps_5_0", from the name
   std::string label; // Replacements: the name before the first hash, "Output_HDR"
   std::vector<Hash> hashes; // Replacements
   std::vector<Declaration> declarations; // Custom: none for a file without programs (an include, a sample)
};

struct Redirect
{
   std::string_view name;
   std::span<const uint32_t> hashes;
};

// What `path` (from the Shaders root) is. A "0x########" hash stands for the `redirects` of the name before it.
std::optional<File> Parse(std::string_view path, std::span<const Redirect> redirects);
// Earlier roots override later ones; reports overridden paths. Includes/ files are not compiled on their own.
std::vector<File> Scan(std::span<const std::filesystem::path> roots, std::vector<std::string>* overridden = nullptr);
} // namespace Files
} // namespace Shaders
} // namespace Luma
