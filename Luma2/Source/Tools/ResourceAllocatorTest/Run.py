"""Luma's resource allocators on the GPUs' own D3D11 and D3D12 (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, Program
from SourceTest import main

OPTIONS = ("/O2", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", EXTERNAL, "/external:I", os.path.join(LUMA2, "External"), "/I", CORE)
SOURCES = ("Resources/ResourceAllocator", "Resources/D3D11/D3D11ResourceAllocator", "Resources/D3D12/D3D12ResourceAllocator", "Hooks/ObjectLifetime", "Hooks/D3D12/D3D12Lifetime", "Utils/DXGI/DXGIFormat")
TEST = Program("ResourceAllocatorTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "ResourceAllocatorTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)),
               OPTIONS, ("d3d11.lib", "d3d12.lib", "dxgi.lib", "dxguid.lib"))
GPUS = [] if sys.argv[1:2] == ["build"] else sys.argv[1:] or ["10DE", "1002"]
# One at a time: AMD's driver took the whole PC down with many apps on its gpu
main("LumaResourceAllocatorTest", [TEST], [(gpu, "ResourceAllocatorTest.exe", gpu) for gpu in GPUS], at_once=False)
