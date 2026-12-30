"""What Luma adds to a game's Vulkan device, and which patched shaders one can't have, without a device (see Requirements.cmd)"""
import os

from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import X64, main

OPTIONS = ("/O2", "/DLUMA_USE_XESS=1", "/DLUMA_USE_FSR4=1", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/I", CORE, "/I", SHADERS)
FOLDER = os.path.dirname(os.path.abspath(__file__))
TESTS = [
    Program("RequirementsTest.exe", (os.path.join(FOLDER, "RequirementsTest.cpp"),), OPTIONS),
    Program("PatchCheckTest.exe", (os.path.join(FOLDER, "PatchCheckTest.cpp"), *(os.path.join(CORE, name) for name in ("Hooks/Vulkan/VulkanShaderSupport.cpp", "Shaders/ShaderSpirv.cpp", "Shaders/Vulkan/VulkanPatchCheck.cpp"))), OPTIONS),
]
main("LumaRequirementsTest", TESTS, [("device requirements", "RequirementsTest.exe"), ("patched shaders", "PatchCheckTest.exe")], X64)
