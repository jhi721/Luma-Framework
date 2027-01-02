"""The LOD bias of the game's D3D12 heap samplers, on WARP (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, Program
from SourceTest import X64, main

OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=1", "/DTEST=0", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:anglebrackets", "/external:W0",
           "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(LUMA2, "External"), "/external:I", os.path.join(LUMA2, *"External/DirectXTex".split("/")),
           "/external:I", os.path.join(EXTERNAL, "WDK", "includes"))
SOURCES = ("Resources/D3D12/D3D12MirrorsDescriptors", "Hooks/ObjectLifetime", "Utils/DXGI/DXGIFormat")
TEST = Program("SamplerMirrorsTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "SamplerMirrorsTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)), OPTIONS,
               ("d3d12.lib", "d3dcompiler.lib", "dxgi.lib", "dxguid.lib", "user32.lib"))
main("LumaSamplerMirrorsTest", [TEST], [("", "SamplerMirrorsTest.exe")], X64)
