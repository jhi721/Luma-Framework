"""The frame generation of 32 bit D3D11 games with the built helper, on a card (see Run.cmd)"""
import os
import shutil
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program, get_out
from SourceTest import main

HELPER = os.path.join(LUMA2, "Binaries", "Development-Release", "SRBridgeHelper")
if not os.path.exists(os.path.join(HELPER, "Luma-Upscaler.exe")):
    sys.exit("Build Tools\\SRBridgeHelper first")
gpu = os.environ.get("LUMA_TEST_GPU", "nvidia")
# The client starts it from next to itself
folder = os.path.join(get_out("LumaFGBridgeTest"), "x86")
libraries = os.path.join(folder, "Luma", "Bin")
os.makedirs(os.path.join(libraries, "Streamline"), exist_ok=True)
shutil.copy2(os.path.join(HELPER, "Luma-Upscaler.exe"), folder)
shutil.copytree(os.path.join(HELPER, "Luma", "Bin"), libraries, dirs_exist_ok=True)
shutil.copy2(os.path.join(LUMA2, "External", "Streamline", "bin", "x64", "nvngx_dlssg.dll"), os.path.join(libraries, "Streamline"))
OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/DDEVELOPMENT=1", "/DTEST=0", "/DLUMA_USE_FG_BRIDGE=1", "/FIPch.hpp", "/I", CORE, "/I", SHARED, "/I", SHADERS,
           "/external:anglebrackets", "/external:W0", "/I", os.path.join(LUMA2, "External", "Vulkan"), "/I", os.path.join(EXTERNAL, "WDK", "includes"))
SOURCES = [os.path.join(CORE, "Effects", *source) for source in (("LowLatency", "FramePacer.cpp"), ("FrameGeneration", "FGBridgeProcess.cpp"))] + [os.path.join(CORE, "System", "UpscalerProcess.cpp")]
TEST = Program("FGBridgeTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "FGBridgeTest.cpp"), *SOURCES), OPTIONS, ("d3d12.lib", "dxgi.lib", "dxguid.lib", "user32.lib"))
main("LumaFGBridgeTest", [TEST], [(provider, "FGBridgeTest.exe", gpu, provider) for provider in (("fsr", "dlss") if gpu == "nvidia" else ("fsr",))], {"x86": ("x86", ())}, at_once=False)
