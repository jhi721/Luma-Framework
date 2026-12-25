"""Whether two processes of one folder each keep a log (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, Program
from SourceTest import main

OPTIONS = ("/Od", "/utf-8", "/Zc:preprocessor", "/I", CORE)
TEST = Program("LogTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "LogTest.cpp"), os.path.join(CORE, "Log", "Log.cpp")), OPTIONS)
main("LumaLogTest", [TEST], [("", "LogTest.exe")])
