"""The motion vector module's cases on D3D11 (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, Program
from SourceTest import main

SOURCE = os.path.dirname(os.path.abspath(__file__))
OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=1", "/DTEST=0", '/DSOURCE_DIR=L"{}/"'.format(SOURCE.replace("\\", "/")), "/FIPch.hpp", "/I", CORE, "/I", SHADERS,
           "/external:anglebrackets", "/external:W0", "/I", os.path.join(LUMA2, "External", "Vulkan"), "/I", os.path.join(EXTERNAL, "WDK", "includes"))
SOURCES = ("Effects/MotionVectors/*", "Effects/MotionVectors/D3D11/*", "Shaders/ShaderContainer")
TEST = Program("MotionVectorsTest.exe", (os.path.join(SOURCE, "MotionVectorsTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)), OPTIONS,
               ("d3d11.lib", "d3dcompiler.lib", "dxguid.lib"))
main("LumaMotionVectorsTest", [TEST], [("", "MotionVectorsTest.exe", str(case)) for case in range(6)])
