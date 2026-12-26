"""Luma's frame pacing and Reflex, without a GPU or a driver (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, Program
from SourceTest import main

SOURCE = os.path.dirname(os.path.abspath(__file__))
OPTIONS = ("/O2", "/Zc:preprocessor", "/FIPch.hpp", "/I", CORE)


def in_core(*sources):
    return (os.path.join(CORE, *source.split("/")) + ".cpp" for source in sources)


PROGRAMS = [Program("LowLatencyTest.exe", (os.path.join(SOURCE, "LowLatencyTest.cpp"), *in_core("Effects/LowLatency/FramePacer", "Effects/LowLatency/ReflexSession")), OPTIONS)]
# They measure time: one after another
main("LumaLowLatencyTest", PROGRAMS, [("", "LowLatencyTest.exe")], at_once=False)
