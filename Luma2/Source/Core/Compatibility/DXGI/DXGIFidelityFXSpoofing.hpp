#pragma once

#include <cstdint>

#include <Windows.h>
#include <dxgi.h>

namespace Luma {
namespace Compatibility {
namespace FidelityFX {
namespace Spoofing {
// As AMD's kernel driver names a GPU
struct Asic
{
   uint32_t family;
   uint32_t revision;
};

inline constexpr uint32_t VENDOR_ID_AMD = 0x1002;
inline constexpr Asic RDNA3 = {145, 1};

struct Scope
{
   // RDNA3 spoofing lets FidelityFX offer FSR 4 INT8 on non-AMD GPUs.
   // A null module keeps the adapter queries unmodified.
   explicit Scope(HMODULE ffx_module, const Asic& asic = RDNA3);
   ~Scope();

   Scope(const Scope&) = delete;
   Scope& operator=(const Scope&) = delete;

private:
   bool active = false;
};

bool Init(IDXGIAdapter* adapter);

// What Vulkan's needs of it: the kernel driver's answer alone
bool InitAsicQuery();
// Inside a Scope, whether its module calls, and the card it gets
bool IsTargetCaller(const void* caller);
Asic GetAsic();
} // namespace Spoofing
} // namespace FidelityFX
} // namespace Compatibility
} // namespace Luma
