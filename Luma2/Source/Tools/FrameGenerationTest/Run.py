"""Luma's frame generation on Vulkan with fakes of the driver and AMD's library (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program
from SourceTest import X64, main

SOURCE = os.path.dirname(os.path.abspath(__file__))
OPTIONS = ("/Zc:preprocessor", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(LUMA2, "External"),
           "/external:I", os.path.join(LUMA2, "External", "Streamline", "include"), "/external:I", EXTERNAL, "/external:I", os.path.join(EXTERNAL, "FidelityFX", "FG", "Kits", "FidelityFX"),
           "/I", SHARED, "/I", CORE, "/I", SHADERS, "/FIPch.hpp")


def in_source(*files):
    return [os.path.join(SOURCE, file) for file in files]


def in_core(*sources):
    return [os.path.join(CORE, "Effects", *source.split("/")) + ".cpp" for source in sources]


QUEUES = os.path.join(CORE, "Hooks", "Vulkan", "VulkanQueues.cpp")
PROGRAMS = [Program("SwapchainTest.exe", (*in_source("SwapchainTest.cpp"), *in_core("FrameGeneration/Vulkan/VulkanFrameGeneration", "FrameGeneration/FrameGeneration", "SMAA/Smaa"), QUEUES),
                    (*OPTIONS, "/DLUMA_USE_XESS_FG=1", "/DLUMA_USE_FSR_FG=1")),
            Program("vulkan-1.dll", tuple(in_source("FakeVulkan.cpp")), (*OPTIONS, "/LD")),
            Program("amd_fidelityfx_framegeneration_vk.dll", tuple(in_source("FakeFfx.cpp", "FakeFfx.rc")), (*OPTIONS, "/LD"), ("vulkan-1.lib",)),
            Program("FakeDxgi.dll", tuple(in_source("FakeDxgi.rc")), ("/LD",), ("/NOENTRY",)),
            Program("ProvidersTest.exe", (*in_source("ProvidersTest.cpp"), *in_core("FrameGeneration/Vulkan/VulkanDlssG", "FrameGeneration/Vulkan/VulkanFfxFg", "FrameGeneration/DlssG", "FrameGeneration/Ffx"),
                                          QUEUES),
                    (*OPTIONS, "/DLUMA_USE_STREAMLINE=1", "/DLUMA_USE_FSR_FG=1"))]
main("LumaFrameGenerationTest", PROGRAMS, [("the swapchain and the settings", "SwapchainTest.exe"), ("the providers", "ProvidersTest.exe")], X64)
