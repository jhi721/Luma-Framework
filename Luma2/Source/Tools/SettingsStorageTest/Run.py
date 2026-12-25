"""Which settings each kind of build keeps in its file (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, LUMA2, Program
from SourceTest import main

OPTIONS = ("/Od", "/utf-8", "/Zc:preprocessor", "/I", CORE, "/external:W0", "/external:I", os.path.join(LUMA2, "External", "glaze", "include"))
SOURCES = ("Settings/SettingsStorage", "Settings/SettingsRegistry", "Utils/Toml", "Utils/Strings", "Effects/FrameGeneration/FrameGenerationMigration")
TEST = Program("SettingsStorageTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "SettingsStorageTest.cpp"), *(os.path.join(CORE, *source.split("/")) + ".cpp" for source in SOURCES)), OPTIONS)
main("LumaSettingsStorageTest", [TEST], [("", "SettingsStorageTest.exe")], {kind: ("x64", (f"/D{kind}=1",)) for kind in ("DEVELOPMENT", "TEST", "PUBLISHING")})
