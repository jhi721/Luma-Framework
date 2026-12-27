"""Whether the shaders' code is kept once and outside of the address space (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, Program
from SourceTest import main

OPTIONS = ("/Od", "/utf-8", "/Zc:preprocessor", "/I", CORE)
TEST = Program("ShaderCodeTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "ShaderCodeTest.cpp"), os.path.join(CORE, "Shaders", "ShaderCode.cpp"), os.path.join(CORE, "Log", "Log.cpp")), OPTIONS)
main("LumaShaderCodeTest", [TEST], [("", "ShaderCodeTest.exe")])
