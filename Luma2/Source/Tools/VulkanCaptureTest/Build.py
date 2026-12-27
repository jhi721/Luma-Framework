"""Builds what changed of the capture test's shaders, apps and layer in OUT (see Run.cmd)"""
import os
from concurrent.futures import ThreadPoolExecutor

from Builds import LUMA2, Program, build_programs, compile_shader

SOURCE, OUT = os.path.dirname(os.path.abspath(__file__)), os.environ["OUT"]
DXC = os.path.join(os.environ["VULKAN_SDK"], "Bin", "dxc.exe")
SHADERS = {
    "Scene": "FullscreenVS ScenePS AddPS FinalPS FillCS",
    "Tools": "MsaaPS SubFirstPS SubSecondPS LostPS ResolvedPS ExtendedPS PresentPS SecondaryFirstPS SecondaryLastPS SecondaryCS QueryPS QueriedFirstPS QueriedLastPS BufferCS SuspendedPS IntegerPS "
             "SignedPS IntegerMsaaPS StencilPS ObjectPS ObjectCS GeneratedCS PickedCS DepthCS InputsPS InputsCS PushedPS LatePS",
    "Upgrades": "FillVS TopVS ColorPS TwoPS SamplePS StorePS ReadCS AddCS CopyCS R8CS RG8CS R16CS RG16CS",
    "Late": "PairCS InSecondaryCS HeldCS SwapCS",
}
DEFINES = {"SubSecondPS": ["-DSUBPASS_INPUT"]}
OPTIONS = ("/O2", "/external:W0", "/external:I", os.path.join(LUMA2, "External", "Vulkan"))
APPS = ["VulkanCaptureTest", "VulkanToolsTest", "UpgradeTest", "LateTest", *(["DxvkCaptureTest"] if "DXVK" in os.environ else [])]

commands = [([DXC, "-nologo", "-spirv", *DEFINES.get(name, []), "-fspv-target-env=vulkan1.0", "-T", name[-2:].lower() + "_6_0", "-E", name], file, name) for file, names in SHADERS.items() for name in names.split()]
commands.append(([DXC, "-nologo", "-spirv", "-Wno-misplaced-attributes", "-fspv-target-env=vulkan1.2", "-T", "lib_6_3"], "Tools", "RayGen"))
programs = [Program(app + ".exe", (os.path.join(SOURCE, app + ".cpp"),), OPTIONS, ("user32.lib", "d3dcompiler.lib")) for app in APPS]
programs.append(Program("HangDump.exe", (os.path.join(SOURCE, "HangDump.cpp"),), ("/O2",), ("dbghelp.lib",)))
programs.append(Program(os.path.join("layer", "RefuseLayer.dll"), (os.path.join(SOURCE, "RefuseLayer.cpp"),), (*OPTIONS, "/LD")))
os.makedirs(os.path.join(OUT, "layer"), exist_ok=True)
with ThreadPoolExecutor(8) as pool:
    built = pool.submit(build_programs, programs, {"x64": OUT}, {"x64": ("x64", ())})
    list(pool.map(lambda shader: compile_shader(shader[0], os.path.join(SOURCE, shader[1] + ".hlsl"), os.path.join(OUT, shader[2] + ".spv")), commands))
    built.result()
