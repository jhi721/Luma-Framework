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
           "/external:anglebrackets", "/external:W0", "/I", os.path.join(LUMA2, "External", "Vulkan"), "/I", os.path.join(EXTERNAL, "WDK", "includes"))
TEST = Program("SRBridgeTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "SRBridgeTest.cpp"), os.path.join(CORE, "Effects", "SuperResolution", "SRBridgeProcess.cpp"),
                                     os.path.join(CORE, "Effects", "SuperResolution", "SRBridgeSession.cpp"),
                                     os.path.join(CORE, "System", "UpscalerProcess.cpp"), os.path.join(CORE, "Utils", "DXGI", "DXGIFormat.cpp")), OPTIONS,
               ("d3d11.lib", "dxgi.lib", "d3dcompiler.lib", "dxguid.lib"))
main("LumaSRBridgeTest", [TEST], [("", "SRBridgeTest.exe", *sys.argv[1:])], {"x86": ("x86", ())})
