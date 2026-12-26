#pragma once

#include <cstdint>
#include <span>
#include <string_view>

#include "Shaders/Shaders.hpp"

// The game's pixel shaders by the keys of DXVK 3.2.1, mapped offline from the game's shader caches (NOTES.md). The options DXVK hashes
// with them are set by its built-in profile for Borderlands2.exe, so NVIDIA and AMD have the same keys. A dxvk.conf that sets them otherwise doesn't.
namespace ShaderKeys {
struct Shader
{
   std::string_view name; // Of its replacement file too: "<name>_0x########.ps_5_0.hlsl"
   uint32_t hash;

   std::span<const uint32_t> GetHashes() const { return std::span(&hash, 1); }
};

consteval Shader Make(std::string_view name, std::string_view key)
{
   return {name, Luma::Shaders::HashKey(key)};
}

// The uber post process, by the digits of its permutation (see "Includes/Tonemap.hlsl"), and the Bink movies
constexpr Shader REPLACED[] = {
   Make("Tonemap0000", "fs.e3a9eea0d5010d736c138de2a633f7a6"),
   Make("Tonemap0001", "fs.3a452dbc302b17f42e59fcc2828a44ec"),
   Make("Tonemap0010", "fs.6749541561e43badfb42a1d9630f78f7"),
   Make("Tonemap0011", "fs.851476abfe54f6be052a994f90cb58e8"),
   Make("Tonemap0100", "fs.493ac1204d25fe8acbd0878ae8231abc"),
   Make("Tonemap0101", "fs.3b3a76ed903061edec08cb56aa7add97"),
   Make("Tonemap0110", "fs.579f5319b0a00bd527e6f7c7b4528365"),
   Make("Tonemap0111", "fs.6583125dadc6f09bf9b889638a61d741"),
   Make("Tonemap0200", "fs.db3daa44cce8538abfe16ffd559c32dc"),
   Make("Tonemap0201", "fs.af26c00e7f015d1c1937715a873595f0"),
   Make("Tonemap0210", "fs.869611c153e998c818c198925c49e649"),
   Make("Tonemap0211", "fs.6b5a9728407f0819c3df4bb58ecc5cfb"),
   Make("Tonemap1000", "fs.725f6e88833f911e2112665907ef1967"),
   Make("Tonemap1001", "fs.53e9a78f8d73098d4a99a9d5337ed59e"),
   Make("Tonemap1010", "fs.ed6f315725dc396295c07b838179a8a4"),
   Make("Tonemap1011", "fs.ed63a43905d43b09916ffd0f4a0a7602"),
   Make("Tonemap1100", "fs.68e87a4beb523478ede848ad1c7df9cc"),
   Make("Tonemap1101", "fs.4755dd980db72aaf41c4bc1d18495d4d"),
   Make("Tonemap1110", "fs.d59fc92eb50c3bace15da6a64d622b40"),
   Make("Tonemap1111", "fs.c27f7f3efdf060175bf9cdd7035871ed"),
   Make("Tonemap1200", "fs.c7add147c6c242f2551e3906ec89b66f"),
   Make("Tonemap1201", "fs.ab8b8dc6d0c7d72339d3d7d01bdbf1a6"),
   Make("Tonemap1210", "fs.13411ac15ee0cee1833b94cf275e203e"),
   Make("Tonemap1211", "fs.dbbe3cd68654cfa8e991cc927e2cbe2f"),
   Make("Tonemap2000", "fs.f6cc75cc8cbcebb60dd5680b8386ebcf"),
   Make("Tonemap2001", "fs.e5b51e3ddb92113f817159999ee6aa82"),
   Make("Tonemap2010", "fs.b6455b8367ab90dcf0e373622d4e8d87"),
   Make("Tonemap2011", "fs.166f6187269e3a20a9cd95e4bdeeaf32"),
   Make("Tonemap2100", "fs.79a6269a5c3d380346a52e76cb12c505"),
   Make("Tonemap2101", "fs.c324cd7ceba3c73319c26761b0b8335f"),
   Make("Tonemap2110", "fs.4caf642dde1c8375bd17ead26823d28f"),
   Make("Tonemap2111", "fs.ef7703066914f6a29373b4424931bf10"),
   Make("Tonemap2200", "fs.9b9a7ebc8cdc8333ff4a24f73fcc896b"),
   Make("Tonemap2201", "fs.9e3966260c61a3830afa4e650823e8cf"),
   Make("Tonemap2210", "fs.a5bf0fad3fa9a97a016863a8d3843c32"),
   Make("Tonemap2211", "fs.b144bc484fb666ca67a0cd2b536bc979"),
   Make("Video", "fs.50955c8846efd78a9f8762a335bc6f16"),
   Make("VideoAlpha", "fs.c89aa9ce5429e7ceabbad9a24e4d9152"),
};

// The autosave icon: up to 4 times white, which its 8 bit target clamped
constexpr Shader UI_EMISSIVE = Make("UI Emissive", "fs.e1c05b97e1b0405506ff72d93264a661");

constexpr Shader FXAA = Make("FXAA", "fs.5d261471d02f298307ebd526fc4082ea");
// Has the threshold of the area's bloom
constexpr Shader BLOOM_BRIGHT_PASS = Make("Bloom Bright Pass", "fs.8dbed04ba2a25d7beedaee1bd5dfc719");

// The passes that read the finished scene first, besides the tonemap, FXAA and the bright pass. Not the DOF's circle of confusion, which comes before the translucents.
constexpr Shader SCENE_POST[] = {
   Make("Light Shafts Downsample (Point)", "fs.d8162858641083486e3b34f8169f85f3"),
   Make("Light Shafts Downsample (Directional)", "fs.bfae61441b9d2f8b1147b4d46942c066"),
   Make("Light Shafts Downsample (Spot)", "fs.ace6abb9856f7f20b3727883634313c5"),
   Make("DOF Low Resolution", "fs.ea01075012c37878b30f790eba1ad6ea"),
   Make("Bloom Downsample", "fs.9f8361b1bf67ae2bcdac679d9c4d41b9"),
};

#if DEVELOPMENT
// Only named in the dev tools
constexpr Shader NAMED[] = {
   Make("Light Shafts Apply", "fs.4213ef4220646796ceacc66c91b7225c"),
   Make("Light Shafts Blur", "fs.1258467ca373a0a058faab598d0ffde2"),
   Make("Outlines", "fs.e589004d1c16ba5ce6b533222995b66c"),
   FXAA,
   Make("Outlines (Foreground)", "fs.8a7d3446ea51ffae141867a585658af6"),
   Make("Gamma Correction", "fs.906d5b7c816e4ddcf6fb14afb4469950"),
   BLOOM_BRIGHT_PASS,
   Make("Bloom Blur", "fs.292cd5f3513d38f1a6318d9bda6541b5"),
   Make("DOF Circle Of Confusion", "fs.f957029439ee55fec981288ca1cd792b"),
   Make("Ambient Occlusion", "fs.cadd67d993ef616feb17b0138d8d7a45"),
   Make("UI Solid Color", "fs.fdfacfdf13c971dc69006f6e0b624ed0"),
   Make("UI Text", "fs.84292c3281705893dc084fbbe700fae5"),
   Make("UI Texture", "fs.239ae352b8bbcfd68c43a9c02b8fd9cb"),
   Make("Simple Element", "fs.6c8ef16e8a8ca258d22e644819f59175"),
};
#endif
} // namespace ShaderKeys
