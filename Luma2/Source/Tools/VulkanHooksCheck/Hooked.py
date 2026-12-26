"""Which of Vulkan's functions the features have hooked, without a device (see Hooked.cmd)"""
import os
import sys

FOLDER = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(FOLDER), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import main

OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
VARIANTS = {"Development": ("x64", ("/DDEVELOPMENT=1",)), "Publishing": ("x64", ())}
main("LumaVulkanHookedTest", [Program("HookedTest.exe", (os.path.join(FOLDER, "HookedTest.cpp"),), OPTIONS)], [("", "HookedTest.exe")], VARIANTS)
