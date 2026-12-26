"""What Luma adds to a game's Vulkan device, without a device (see Requirements.cmd)"""
import os

from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import X64, main

OPTIONS = ("/O2", "/DLUMA_USE_XESS=1", "/DLUMA_USE_FSR4=1", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/I", CORE, "/I", SHADERS)
TEST = Program("RequirementsTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "RequirementsTest.cpp"),), OPTIONS)
main("LumaRequirementsTest", [TEST], [("device requirements", "RequirementsTest.exe")], X64)
