"""Luma's frame pacing and Reflex, without a GPU or a driver (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import main

SOURCE = os.path.dirname(os.path.abspath(__file__))
OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE)
VULKAN = ("/DDEVELOPMENT=1", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/I", SHADERS)


def in_core(*sources):
    return (os.path.join(CORE, *source.split("/")) + ".cpp" for source in sources)


PROGRAMS = [Program("LowLatencyTest.exe", (os.path.join(SOURCE, "LowLatencyTest.cpp"), *in_core("Effects/LowLatency/FramePacer", "Effects/LowLatency/GameFrames", "Effects/LowLatency/ReflexSession")), OPTIONS),
            Program("VulkanLowLatencyTest.exe", (os.path.join(SOURCE, "VulkanLowLatencyTest.cpp"), *in_core(
                "Effects/LowLatency/LowLatency", "Effects/LowLatency/FramePacer", "Effects/LowLatency/GameFrames", "Effects/LowLatency/ReflexSession", "Effects/LowLatency/PresentPacer", "Effects/LowLatency/PclStats",
                "Effects/LowLatency/Vulkan/VulkanReflex", "Effects/LowLatency/Vulkan/VulkanFrameEnds", "Hooks/Vulkan/VulkanQueues", "Display/Vulkan/VulkanPresentSemaphores", "Settings/SettingsCompatibility")),
                    OPTIONS + VULKAN, ("user32.lib", "d3d11.lib", "dxgi.lib", "dxguid.lib"))]
# They measure time: one after another
main("LumaLowLatencyTest", PROGRAMS, [("", "LowLatencyTest.exe"), ("Vulkan", "VulkanLowLatencyTest.exe")], at_once=False)
