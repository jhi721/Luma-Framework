"""The hook manager when a hooked dll is unloaded and one comes back at its address (see Run.cmd)"""
import os
import sys

FOLDER = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(FOLDER), "VulkanCaptureTest"))
from Builds import CORE, EXTERNAL, LUMA2, Program
from SourceTest import main

HOOK, ZYDIS = os.path.join(EXTERNAL, "safetyhook"), os.path.join(EXTERNAL, "zydis")
ZYCORE = os.path.join(ZYDIS, "dependencies", "zycore")
OPTIONS = ("/O2", "/bigobj", "/Zc:preprocessor", "/utf-8", "/DDEVELOPMENT=0", "/DTEST=0", "/DZYDIS_STATIC_BUILD", "/DZYCORE_STATIC_BUILD", "/I", CORE, "/external:anglebrackets",
           "/external:W0", "/external:I", os.path.join(HOOK, "include"), "/external:I", os.path.join(ZYDIS, "include"), "/external:I", os.path.join(ZYCORE, "include"),
           "/external:I", os.path.join(ZYDIS, "src"), "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
SOURCES = (os.path.join(FOLDER, "HookManagerTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in ("Hooks/HookManager", "Hooks/Vtables", "System/Modules", "Utils/Strings")),
           os.path.join(HOOK, "src", "*.cpp"), os.path.join(ZYDIS, "src", "*.c"), os.path.join(ZYCORE, "src", "*.c"), os.path.join(ZYCORE, "src", "API", "*.c"))


def make_dll(name, answer):
    """At one address for both, which the loader can't change"""
    return Program(name, (os.path.join(FOLDER, "ReloadedDll.cpp"),), ("/LD", "/O2", f"/DANSWER={answer}"), ("/BASE:0x30000000", "/DYNAMICBASE:NO", "/FIXED"))


main("LumaHookManagerTest", [make_dll("ReloadedDll.dll", 100), make_dll("OtherDll.dll", 200), Program("HookManagerTest.exe", SOURCES, OPTIONS)], [("", "HookManagerTest.exe")])
