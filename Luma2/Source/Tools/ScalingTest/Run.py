"""Luma's resource scaling on WARP (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, Program
from SourceTest import main

OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=0", "/DTEST=0", "/FIPch.hpp", "/I", CORE, "/I", SHADERS, "/external:anglebrackets", "/external:W0",
           "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(LUMA2, "External"), "/external:I", os.path.join(EXTERNAL, "WDK", "includes"))
SOURCES = ("Resources/D3D11/D3D11Mirrors*", "Resources/D3D11/D3D11Samplers", "Resources/D3D12/D3D12Mirrors*", "Resources/ResourceMirrors", "Resources/ResourceScaling", "Resources/ResourceChains", "Resources/ResourceUpgrades",
           "Resources/Vulkan/VulkanScaleChains", "Resources/Vulkan/VulkanScaling", "Resources/Vulkan/VulkanUpgradeSeeds", "Utils/Vulkan/VulkanFormat",
           "Hooks/ObjectLifetime", "Hooks/D3D12/D3D12Lifetime", "Utils/DXGI/DXGIFormat", "Utils/Strings", "Utils/Format")
TEST = Program("ScalingTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "ScalingTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)), OPTIONS,
               ("d3d11.lib", "d3d12.lib", "dxgi.lib", "d3dcompiler.lib", "dxguid.lib", "user32.lib"))
main("LumaScalingTest", [TEST], [("", "ScalingTest.exe")])
