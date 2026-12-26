"""32 bit games' shaders between two real processes: the x64 build's cache is what the 32 bit one compares its own with (see Run.cmd)"""
import glob
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, SHADERS, SHARED, Program, build_programs, get_out
from RunTools import copy_changes

SOURCE = os.path.dirname(os.path.abspath(__file__))
BINARIES = os.path.join(LUMA2, "Binaries", "Development-Release")
HELPER = os.path.join(BINARIES, "SRBridgeHelper", "Luma-Upscaler.exe")
DXC = os.path.join(BINARIES, "Win32", "VulkanDrawTest", "Luma", "Bin", "DXC-SPIRV")
OUT = get_out("LumaShaderHelperTest")
if not os.path.exists(HELPER):
    sys.exit("Build Tools\\SRBridgeHelper first")
if not os.path.exists(os.path.join(DXC, "dxcompiler.dll")):
    sys.exit("Build Tools\\VulkanDrawTest for Win32 first")

OPTIONS = ("/O2", "/bigobj", "/utf-8", "/Zc:preprocessor", "/D_CRT_SECURE_NO_WARNINGS", "/DDEVELOPMENT=1", "/DTEST=0", '/DLUMA_GLOBAL_SHADERS="' + SHADERS.replace("\\", "/") + '"', "/FIPch.hpp",
           "/I", CORE, "/I", SHARED, "/I", SHADERS, "/external:anglebrackets", "/external:W0", "/I", os.path.join(LUMA2, "External", "glaze", "include"), "/I", os.path.join(LUMA2, "External", "Vulkan"),
           "/I", os.path.join(EXTERNAL, "WDK", "includes"))
CORE_SOURCES = [os.path.join("Shaders", name) for name in ("ShaderCache", "ShaderCompiler", "ShaderContainer", "ShaderDxvkKey", "ShaderFiles", "ShaderSpirv")] + [os.path.join("Utils", name) for name in ("Files", "Hash", "Strings")]
SOURCES = (os.path.join(SOURCE, "ShaderHelperTest.cpp"), *(os.path.join(CORE, name + ".cpp") for name in CORE_SOURCES))
LIBRARIES = ("dxguid.lib", "version.lib")
# In one folder: they share Luma's
PROGRAMS = {"x64": [Program("ShaderHelperTest64.exe", SOURCES, OPTIONS, LIBRARIES)],
            "x86": [Program("ShaderHelperTest.exe", SOURCES, OPTIONS, LIBRARIES), Program("FakeHelper.exe", (os.path.join(SOURCE, "FakeHelper.cpp"),), ("/O2",))]}

os.makedirs(OUT, exist_ok=True)
for file in glob.glob(os.path.join(glob.escape(OUT), "Luma-Upscaler*.exe")):  # The test makes copies
    os.remove(file)
shutil.copy2(HELPER, OUT)
copy_changes(DXC, os.path.join(OUT, "Luma", "Bin", "DXC-SPIRV"))
with ThreadPoolExecutor(len(PROGRAMS)) as pool:
    list(pool.map(lambda platform: build_programs(PROGRAMS[platform], {platform: OUT}, {platform: (platform, ())}), PROGRAMS))
for program, *arguments in (("ShaderHelperTest64.exe",), ("ShaderHelperTest.exe", *map(os.path.abspath, sys.argv[1:]))):
    if code := subprocess.run([os.path.join(OUT, program), *arguments], cwd=OUT, stdin=subprocess.DEVNULL).returncode:
        sys.exit(code)
