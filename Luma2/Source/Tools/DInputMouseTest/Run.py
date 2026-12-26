"""Core's DirectInput hooks with a fake DirectInput (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, Program
from SourceTest import main

OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
SOURCES = ("DInputDevices", "DInput7InputHooks", "DInput8InputHooks")
main("LumaDInputMouseTest", [Program("DInputMouseTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "DInputMouseTest.cpp"),
                                                            *(os.path.join(CORE, "Hooks", "DInput", source + ".cpp") for source in SOURCES)), OPTIONS)], [("", "DInputMouseTest.exe")])
