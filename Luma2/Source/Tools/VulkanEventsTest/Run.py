"""Luma's draw events on Vulkan, without a GPU or a driver (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import Program
from SourceTest import CORE_OPTIONS, main

main("LumaVulkanEventsTest", [Program("VulkanEventsTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "VulkanEventsTest.cpp"),), CORE_OPTIONS)], [("", "VulkanEventsTest.exe")])
