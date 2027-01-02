"""A 32-bit client of the built SR bridge helper, on WARP or a card (see Run.cmd)"""
import os
import shutil
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program, get_out
from SourceTest import main

HELPER = os.path.join(LUMA2, "Binaries", "Development-Release", "SRBridgeHelper")
if not os.path.exists(os.path.join(HELPER, "Luma-Upscaler.exe")):
    sys.exit("Build Tools\\SRBridgeHelper first")
# The client starts it from next to itself
folder = os.path.join(get_out("LumaSRBridgeTest"), "x86")
os.makedirs(folder, exist_ok=True)
shutil.copy2(os.path.join(HELPER, "Luma-Upscaler.exe"), folder)
shutil.copytree(os.path.join(HELPER, "Luma", "Bin"), os.path.join(folder, "Luma", "Bin"), dirs_exist_ok=True)
OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=1", "/DTEST=0", "/DLUMA_USE_SR_BRIDGE=1", "/FIPch.hpp", "/I", CORE, "/I", SHARED, "/I", SHADERS,
           "/external:anglebrackets", "/external:W0", "/I", os.path.join(LUMA2, "External", "Vulkan"), "/I", os.path.join(EXTERNAL, "WDK", "includes"),
           "/external:I", os.path.join(LUMA2, "External", "concurrentqueue"))
HERE = os.path.dirname(os.path.abspath(__file__))


def in_core(*sources):
    return [os.path.join(CORE, *source.split("/")) + ".cpp" for source in sources]


SESSION = in_core("Effects/SuperResolution/SRBridgeProcess", "Effects/SuperResolution/SRBridgeSession", "System/UpscalerProcess", "Utils/DXGI/DXGIFormat")
D3D11 = Program("SRBridgeTest.exe", (os.path.join(HERE, "SRBridgeTest.cpp"), *SESSION), OPTIONS, ("d3d11.lib", "dxgi.lib", "d3dcompiler.lib", "dxguid.lib", "pdh.lib"))
D3D12 = Program("D3D12SRBridgeTest.exe", (os.path.join(HERE, "D3D12SRBridgeTest.cpp"), *SESSION, *in_core("Draw/D3D12/D3D12ResourcePasses", "Hooks/D3D12/D3D12Lifetime", "Hooks/HookScope", "Hooks/ObjectLifetime", "System/JobQueue")), OPTIONS,
                ("d3d12.lib", "dxgi.lib", "d3dcompiler.lib", "dxguid.lib"))
# One after the other: their helpers write the same log
RUNS = [("measure", "SRBridgeTest.exe", *sys.argv[1:])] if sys.argv[1:] else [("D3D11", "SRBridgeTest.exe"), ("D3D12", "D3D12SRBridgeTest.exe")]
main("LumaSRBridgeTest", [D3D11, D3D12], RUNS, {"x86": ("x86", ())}, at_once=False)
