"""Core's XeGTAO and GT-VBAO on D3D12 and D3D11, on WARP (D3D12Test.cpp): python D3D12Check.py. Needs Visual Studio, no GPU."""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, Program
from SourceTest import X64, main

OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=0", "/DTEST=0", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:anglebrackets", "/external:W0",
           "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(LUMA2, "External"), "/external:I", os.path.join(EXTERNAL, "WDK", "includes"))
SOURCES = ("Effects/XeGTAO/XeGTAO", "Effects/XeGTAO/D3D11/D3D11XeGTAO", "Effects/XeGTAO/D3D12/D3D12XeGTAO", "Hooks/ObjectLifetime")
TEST = Program("D3D12Test.exe", (os.path.join(HERE, "D3D12Test.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)), OPTIONS, ("d3d11.lib", "d3d12.lib", "dxgi.lib", "d3dcompiler.lib", "dxguid.lib", "user32.lib"))
main("LumaAoD3D12Test", [TEST], [("", "D3D12Test.exe", os.path.join(LUMA2, "Resources", "Global", "Shaders"))], X64)
