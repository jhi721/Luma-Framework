"""What FSR frame generation presents on D3D12 with a translucent UI, on a card (see Run.cmd)"""
import os
import shutil
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program, get_out
from SourceTest import X64, main

SOURCE = os.path.dirname(os.path.abspath(__file__))
KIT = os.path.join(EXTERNAL, "FidelityFX", "FG", "Kits", "FidelityFX")
libraries = os.path.join(get_out("LumaD3D12FsrFgTest"), "x64", "FidelityFXFG")
os.makedirs(libraries, exist_ok=True)
for library in ("amd_fidelityfx_loader_dx12.dll", "amd_fidelityfx_framegeneration_dx12.dll"):
    shutil.copy2(os.path.join(KIT, "signedbin", library), libraries)
OPTIONS = ("/O2", "/Zc:preprocessor", "/DDEVELOPMENT=0", "/DTEST=0", "/DLUMA_USE_FSR_FG=1", "/FIPch.hpp", "/I", CORE, "/I", SHARED, "/I", SHADERS, "/external:W0",
           "/external:I", KIT, "/external:I", os.path.join(LUMA2, "External", "Vulkan"), "/external:I", os.path.join(EXTERNAL, "WDK", "includes"))
FG = os.path.join(CORE, "Effects", "FrameGeneration")
TEST = Program("D3D12FsrFgTest.exe", (os.path.join(SOURCE, "D3D12FsrFgTest.cpp"), os.path.join(FG, "D3D12", "D3D12FfxFg.cpp"), os.path.join(FG, "Ffx.cpp")), OPTIONS,
               ("d3d12.lib", "dxgi.lib", "dxguid.lib", "user32.lib"))
main("LumaD3D12FsrFgTest", [TEST], [(output, "D3D12FsrFgTest.exe", os.environ.get("LUMA_TEST_GPU", "nvidia"), output) for output in ("sdr", "hdr10")], X64, at_once=False)
