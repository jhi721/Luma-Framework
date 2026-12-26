"""The viewports and scissors a game's events change, from the detours to the driver, without a GPU (see Run.cmd)"""
import os
import sys

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(TOOLS, "VulkanCaptureTest"))
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import main

SOURCES = (os.path.join(TOOLS, "VulkanStateHooksTest", "VulkanStateHooksTest.cpp"), os.path.join(CORE, "Hooks", "Vulkan", "VulkanStateHooks.cpp"),
           os.path.join(CORE, "Handlers", "Vulkan", "VulkanStateHandlers.cpp"))
OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
# Both of Luma's builds and both platforms, in two
main("LumaVulkanStateHooksTest", [Program("VulkanStateHooksTest.exe", SOURCES, OPTIONS)], [("", "VulkanStateHooksTest.exe")],
     {"x64 Development": ("x64", ("/DDEVELOPMENT=1",)), "x86 Publishing": ("x86", ("/DPUBLISHING=1",))})
