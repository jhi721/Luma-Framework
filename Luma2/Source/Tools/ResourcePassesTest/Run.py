"""Luma's D3D12 passes over resources of any origin, drawn on WARP (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, Program
from SourceTest import X64, main

OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=0", "/DTEST=0", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:anglebrackets", "/external:W0",
           "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(LUMA2, "External"), "/external:I", os.path.join(LUMA2, *"External/DirectXTex".split("/")),
           "/external:I", os.path.join(EXTERNAL, "WDK", "includes"))
SOURCES = ("Draw/D3D12/D3D12ResourcePasses", "Draw/D3D12/D3D12Draw", "Resources/D3D12/D3D12ResourceDatabase", "Resources/D3D12/D3D12Descriptors", "Hooks/ObjectLifetime", "Hooks/D3D12/D3D12Lifetime",
           "Utils/DXGI/DXGIFormat")
TEST = Program("ResourcePassesTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "ResourcePassesTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)),
               OPTIONS, ("d3d12.lib", "dxgi.lib", "dxguid.lib", "d3dcompiler.lib", "user32.lib"))
main("LumaResourcePassesTest", [TEST], [("", "ResourcePassesTest.exe")], X64)
