"""The parts of Luma's super resolution that need no card (see Compatibility.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program
from SourceTest import X64, main

SOURCE = os.path.dirname(os.path.abspath(__file__))
OPTIONS = ("/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", EXTERNAL, "/external:I", os.path.join(EXTERNAL, "XeSS", "inc"),
           "/external:I", os.path.join(LUMA2, "External"), "/I", SHARED, "/I", CORE, "/I", SHADERS)


def in_core(*sources):
    return [os.path.join(CORE, *source.split("/")) + ".cpp" for source in sources]


PROGRAMS = [Program("CompatibilityTest.exe", (os.path.join(SOURCE, "CompatibilityTest.cpp"), *in_core(
                "Compatibility/Compatibility", "Compatibility/Ngx", "Compatibility/XeSS", "Compatibility/FidelityFX", "Compatibility/FidelityFXFrameGeneration", "Compatibility/Streamline",
                "Compatibility/Vulkan/VulkanCompatibility", "Effects/FrameGeneration/D3D12/D3D12Streamline", "Effects/SuperResolution/Vulkan/VulkanNgxSession", "Utils/Strings")),
                (*OPTIONS, "/external:I", os.path.join(LUMA2, "External", "Streamline", "include"), "/external:I", os.path.join(EXTERNAL, "FidelityFX", "FG", "Kits", "FidelityFX"), "/DLUMA_USE_STREAMLINE=1")),
            Program("libxess.dll", (os.path.join(SOURCE, "FakeXess.cpp"),), (*OPTIONS, "/LD")),
            Program("ProvidersTest.exe", (os.path.join(SOURCE, "ProvidersTest.cpp"), *in_core(
                "Effects/SuperResolution/XeSSCommon", "Effects/SuperResolution/SuperResolutionFallback", "Effects/SuperResolution/Vulkan/VulkanXeSS",
                "Hooks/HookScope", "Hooks/Vulkan/VulkanDispatch", "Hooks/Vulkan/VulkanQueues", "Utils/Strings")), (*OPTIONS, "/DLUMA_USE_XESS=1")),
            Program("amd_fidelityfx_upscaler_vk.dll", (os.path.join(SOURCE, "FakeFsr.cpp"),), (*OPTIONS, "/LD")),
            # Only the command buffers of the tracking are used: what needs the rest of Core isn't linked
            Program("FirstUseTest.exe", (os.path.join(SOURCE, "FirstUseTest.cpp"), *in_core(
                "Compatibility/DXGI/DXGIFidelityFXSpoofing", "Compatibility/Vulkan/VulkanFidelityFXSpoofing",
                "Effects/SuperResolution/XeSSCommon", "Effects/SuperResolution/FfxCommon", "Effects/SuperResolution/Vulkan/VulkanDlss", "Effects/SuperResolution/Vulkan/VulkanFfxFsr",
                "Effects/SuperResolution/Vulkan/VulkanNgxSession", "Effects/SuperResolution/Vulkan/VulkanXeSS", "Hooks/HookScope", "Hooks/Vulkan/VulkanDispatch", "Hooks/Vulkan/VulkanQueues",
                "Tracking/Vulkan/VulkanCommands", "Tracking/Vulkan/VulkanObjects", "Utils/Strings", "Utils/Vulkan/VulkanFormat")),
                (*OPTIONS, "/external:I", os.path.join(EXTERNAL, "NGX"), "/external:I", os.path.join(EXTERNAL, "FidelityFX"), "/DLUMA_USE_XESS=1", "/DLUMA_USE_NGX=1", "/DLUMA_USE_FSR4=1"),
                ("/FORCE:UNRESOLVED", "/IGNORE:4006,4088")),
            Program("SpoofingTest.exe", (os.path.join(SOURCE, "SpoofingTest.cpp"), *in_core("Compatibility/DXGI/DXGIFidelityFXSpoofing", "Compatibility/Vulkan/VulkanFidelityFXSpoofing")), OPTIONS),
            # The parts of the database that need the game's shaders and commands aren't linked: the test never gets there
            Program("ReleaseTest.exe", (os.path.join(SOURCE, "ReleaseTest.cpp"), *in_core(
                "Resources/ResourceAllocator", "Resources/ResourceDatabase", "Resources/Vulkan/VulkanResourceAllocator", "Resources/Vulkan/VulkanResourceDatabase", "Resources/Vulkan/VulkanCommandArena",
                "Resources/Vulkan/VulkanLumaCBuffers", "Hooks/Vulkan/VulkanQueues", "Utils/DXGI/DXGIFormat", "Utils/Vulkan/VulkanFormat")), OPTIONS, ("/FORCE:UNRESOLVED", "/IGNORE:4006,4088"))]
D3D_SOURCES = (os.path.join(SOURCE, "D3DFallbackTest.cpp"), *in_core("Effects/SuperResolution/SuperResolution", "Effects/SuperResolution/SuperResolutionFallback", "Effects/SuperResolution/D3D11/D3D11SuperResolution", "Effects/SuperResolution/D3D12/D3D12SuperResolution",
                                                                     "Hooks/HookScope", "Hooks/ObjectLifetime", "Hooks/D3D12/D3D12Lifetime", "Utils/DXGI/DXGIFormat"))
D3D_LIBRARIES = ("d3d11.lib", "d3d12.lib", "dxgi.lib")
PROGRAMS += [Program("D3DFallbackTest.exe", D3D_SOURCES, OPTIONS, D3D_LIBRARIES),
             Program("D3DHelperFallbackTest.exe", D3D_SOURCES, (*OPTIONS, "/DLUMA_USE_SR_BRIDGE=1"), D3D_LIBRARIES),
             Program("D3D12ProvidersTest.exe", (os.path.join(SOURCE, "D3D12ProvidersTest.cpp"), *in_core("Effects/SuperResolution/LumaTaa", "Effects/SuperResolution/D3D12/D3D12Dlss", "Effects/SuperResolution/D3D12/D3D12LumaTaa",
                                                                                                         "Hooks/HookScope", "Hooks/ObjectLifetime", "Hooks/D3D12/D3D12Lifetime", "Utils/DXGI/DXGIFormat")),
                     (*OPTIONS, "/external:I", os.path.join(EXTERNAL, "NGX"), "/DLUMA_USE_NGX=1"), ("d3d12.lib", "dxgi.lib", "d3dcompiler.lib"))]
main("LumaCompatibilityTest", PROGRAMS, [("the game's own upscalers", "CompatibilityTest.exe"), ("Luma's upscalers", "ProvidersTest.exe"), ("a command buffer that is dropped", "FirstUseTest.exe"), ("the card of FSR 4", "SpoofingTest.exe"), ("what isn't used any more", "ReleaseTest.exe"),
                                           ("who draws on D3D11 and D3D12", "D3DFallbackTest.exe"), ("who draws in a 32 bit game on D3D11 and D3D12", "D3DHelperFallbackTest.exe"), ("DLSS and Luma TAA on D3D12", "D3D12ProvidersTest.exe")], X64)
