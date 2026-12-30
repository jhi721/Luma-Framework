"""What Luma's hot paths read without a lock, while other threads change it (see Run.cmd)"""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
from Builds import CORE, Program
from SourceTest import main

TEST = Program("LockFreeTest.exe", (os.path.join(os.path.dirname(os.path.abspath(__file__)), "LockFreeTest.cpp"), os.path.join(CORE, "Hooks", "ObjectLifetime.cpp")),
               ("/O2", "/I", CORE), ("dxguid.lib",))
main("LumaLockFreeTest", [TEST], [] if sys.argv[1:2] == ["build"] else [("LockFreeTest", "LockFreeTest.exe")], at_once=False)
