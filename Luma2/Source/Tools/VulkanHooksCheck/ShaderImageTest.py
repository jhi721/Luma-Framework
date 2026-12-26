"""What the Vulkan detours of the shaders and the images do in the cases Check.py can't see, without a GPU or a driver (see ShaderImageTest.cmd)"""
import os
import sys

FOLDER = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(FOLDER), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, SHADERS, Program
from SourceTest import main

OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
SOURCES = [os.path.join(CORE, folder, "Vulkan", f"Vulkan{area}{folder}.cpp") for folder in ("Hooks", "Handlers") for area in ("Shader", "Image")]
VARIANTS = {"x64": ("x64", ("/DDEVELOPMENT=1",)), "x86": ("x86", ("/DDEVELOPMENT=1",)), "x64 Publishing": ("x64", ("/DPUBLISHING=1",))}
main("LumaVulkanShaderImageTest", [Program("ShaderImageTest.exe", (os.path.join(FOLDER, "ShaderImageTest.cpp"), *SOURCES), OPTIONS)], [("", "ShaderImageTest.exe")], VARIANTS)
