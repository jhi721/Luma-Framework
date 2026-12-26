"""Luma's draw events on Vulkan, without a GPU or a driver (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import main

OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
main("LumaVulkanEventsTest", [Program("VulkanEventsTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "VulkanEventsTest.cpp"),), OPTIONS)], [("", "VulkanEventsTest.exe")])
