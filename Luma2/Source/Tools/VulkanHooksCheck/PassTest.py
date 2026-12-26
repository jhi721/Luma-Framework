"""What the hooks of render passes and dynamic rendering give the driver: the event's changes, Luma's, and the order of the features. No GPU, driver or build of Luma, a few
seconds, x64 and Win32. Check.py can't see an argument that is lost on the way. Only what changed is compiled again (..\\VulkanCaptureTest\\Builds.py). Exit code: the failed runs.
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import main

OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
SOURCES = (os.path.join(HERE, "VulkanPassTest.cpp"), os.path.join(CORE, "Hooks", "Vulkan", "VulkanPassHooks.cpp"), os.path.join(CORE, "Handlers", "Vulkan", "VulkanPassHandlers.cpp"))
main("LumaVulkanPassTest", [Program("VulkanPassTest.exe", SOURCES, OPTIONS)], [("", "VulkanPassTest.exe")])
