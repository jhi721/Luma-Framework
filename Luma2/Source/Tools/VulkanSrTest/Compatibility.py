"""The parts of Luma's super resolution on Vulkan that need no device (see Compatibility.cmd)"""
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
                "Compatibility/Vulkan/VulkanCompatibility", "Effects/SuperResolution/Vulkan/VulkanNgxSession", "Utils/Strings")), OPTIONS),
            Program("libxess.dll", (os.path.join(SOURCE, "FakeXess.cpp"),), (*OPTIONS, "/LD")),
            Program("ProvidersTest.exe", (os.path.join(SOURCE, "ProvidersTest.cpp"), *in_core(
                "Effects/SuperResolution/XeSSCommon", "Effects/SuperResolution/Vulkan/VulkanRefusals", "Effects/SuperResolution/Vulkan/VulkanXeSS",
                "Hooks/HookScope", "Hooks/Vulkan/VulkanDispatch", "Hooks/Vulkan/VulkanQueues", "Utils/Strings")), (*OPTIONS, "/DLUMA_USE_XESS=1")),
            # The parts of the database that need the game's shaders and commands aren't linked: the test never gets there
            Program("ReleaseTest.exe", (os.path.join(SOURCE, "ReleaseTest.cpp"), *in_core(
                "Resources/ResourceAllocator", "Resources/ResourceDatabase", "Resources/Vulkan/VulkanResourceAllocator", "Resources/Vulkan/VulkanResourceDatabase", "Resources/Vulkan/VulkanCommandArena",
                "Resources/Vulkan/VulkanLumaCBuffers", "Hooks/Vulkan/VulkanQueues", "Utils/DXGI/DXGIFormat", "Utils/Vulkan/VulkanFormat")), OPTIONS, ("/FORCE:UNRESOLVED", "/IGNORE:4006,4088"))]
main("LumaCompatibilityTest", PROGRAMS, [("the game's own upscalers", "CompatibilityTest.exe"), ("Luma's upscalers", "ProvidersTest.exe"), ("what isn't used any more", "ReleaseTest.exe")], X64)
