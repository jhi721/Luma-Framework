"""Builds what changed of VulkanSrTest and does its runs (see Run.cmd)"""
import os
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
import Builds
from Runner import APP, BUILDS, LAYER, OUT, SOURCE, X86, build, check, check_builds, do_runs, make_folder

SHADERS = [("FullscreenVS", "vs", "Scene.hlsl"), *((name, "ps", "Scene.hlsl") for name in ("ScenePS", "ReferencePS", "TaaPS", "MarkerPS")), *((name, "cs", "Scene.hlsl") for name in ("TaaCS", "MarkerCS"))]
APP_SOURCE, DXVK_SOURCE, REFUSING_SOURCE = (os.path.join(SOURCE, file) for file in ("VulkanSrTest.cpp", "Dxvk9SrTest.cpp", "RefusingFsr.cpp"))
# And the provider each must get: a run named after one chooses it (Luma TAA at each quality), the others leave it to Auto.
# nodll: without the upscalers' dlls. olddll: FSR's is one without its functions. noextensions: the device has only what the game asks for, and the module has no Luma TAA.
# refusing: without DLSS's dll, and FSR's makes no context for an output 1280 wide. failing: FSR 3 is chosen, and none of its draws works. lumataa: Luma leaves the game's device alone.
# fsr4, fsr4rdna2, fsr4lite: with each of its INT8 models. AMD's library has them for the Radeon RX 6000 and later, and Luma for other vendors' cards: none for
# the small integrated Radeon ones before RDNA 3.
# fsr3combined, and fsr4lite too: on a card without separateDepthStencilLayouts, where FSR gets a copy of the depth that has a stencil.
# dynamic: each upscaler with a render resolution that changes from frame to frame (DynamicTest.hpp).
# measure: only when it's asked for. The GPU time, the video memory and the image of each upscaler, and its images in the run's folder (Publishing's build).
RUNS = {
    "nvidia-classic": "DLSS",
    "nvidia-publishing": "DLSS",
    "nvidia-nodll": "Luma TAA",
    "nvidia-olddll": "DLSS",
    "nvidia-noextensions": "None",
    "nvidia-refusing": "Luma TAA",
    "nvidia-failing": "DLSS",
    "nvidia-fsr3": "FSR 3",
    "nvidia-fsr4": "FSR 4",
    "nvidia-fsr4rdna2": "FSR 4",
    "nvidia-fsr4lite": "FSR 4",
    "nvidia-fsr3combined": "FSR 3",
    "nvidia-xess": "XeSS",
    "nvidia-lumataa": "Luma TAA",
    "nvidia-lumataalow": "Luma TAA",
    "nvidia-lumataahigh": "Luma TAA",
    "nvidia-dynamic": "DLSS",
    "amd-classic": "FSR 3",
    "amd-publishing": "FSR 3",
    "amd-nodll": "Luma TAA",
    "amd-olddll": "Luma TAA",
    "amd-noextensions": "None",
    "amd-refusing": "Luma TAA",
    "amd-failing": "Luma TAA",
    "amd-fsr3": "FSR 3",
    "amd-fsr3combined": "FSR 3",
    "amd-xess": "XeSS",
    "amd-lumataa": "Luma TAA",
    "amd-lumataalow": "Luma TAA",
    "amd-lumataahigh": "Luma TAA",
    "amd-dynamic": "FSR 3",
}
# What the 64 bit helper of a 32 bit app may do: the real one is ended between two frames, the others are FakeUpscaler.cpp's. It's of another version, starts late,
# refuses the draws, replies late, dies while the queue waits, or never replies: the app waits for its image, or only presents, or the driver doesn't end
# the queue's wait with the helper (hangfences). It needs 30 seconds to prepare DLSS, can't, or ends each time it tries. The app destroys its device while the helper
# has a draw, or owes only the reply.
HELPERS = ("killed", "version", "late", "refuse", "slow", "die", "hang", "hangpresent", "hangfences", "prepare", "preparerefused", "prepareends", "destroy", "noreply")
# A D3D9 game on DXVK 3 and, with DXVK_OLD set to the folder of a 32 bit d3d9.dll, on 2.x
DXVK = {"d3d9": os.path.join(os.environ["DXVK"], "x32") if "DXVK" in os.environ else None, "d3d9old": os.environ.get("DXVK_OLD")} if X86 else {}
DXVK_HELPERS = ("slow", "die", "hang", "hangpresent", "hangfences", "prepare", "destroy", "noreply")
MEASURE = [] if X86 else ["nvidia-measurepublishing"]
if X86:  # The upscalers are the helper's, for D3D11, where FSR 3 needs no dll: the runs about the Vulkan ones are left out
    RUNS = {name: "FSR 3" if name.endswith("nodll") else provider for name, provider in RUNS.items() if not name.endswith(("olddll", "refusing", "failing", "combined", "rdna2", "lite", "dynamic"))}
    RUNS |= {f"{gpu}-{helper}": "DLSS" for gpu in ("nvidia", "amd") for helper in HELPERS if (gpu, helper) != ("amd", "killed")}
    RUNS |= {f"{gpu}-{version}": {"nvidia": "DLSS", "amd": "FSR 3"}[gpu] for gpu in ("nvidia", "amd") for version, folder in DXVK.items() if folder}
    # After a new build of the helper, the driver has to compile its shaders first, which takes up to half a minute
    RUNS |= {f"nvidia-{version}fsr4": "FSR 4" for version, folder in DXVK.items() if folder}
    RUNS |= {f"{gpu}-{version}{helper}": "DLSS" for gpu in ("nvidia", "amd") for version, folder in DXVK.items() if folder for helper in DXVK_HELPERS}


# The same helper in a 64 bit app, for the validation layer: VulkanSrBridgeTest's Development build, with the helper and the SDKs of the 32 bit one's Publishing build
BRIDGE_APP = "VulkanSrBridgeTest"
BRIDGE = os.path.join(Builds.LUMA2, "Binaries", "Development-Release", BRIDGE_APP, "vulkan-1.dll")
BRIDGE_HELPERS = [os.path.join(Builds.LUMA2, "Binaries", name + "-Release", "Win32", "VulkanSrTest") for name in ("Development", "Publishing")]
if not X86:
    RUNS["nvidia-bridgefsr4"] = "FSR 4"  # D3D11's, with the same frames
    RUNS |= {f"{gpu}-bridge{helper}": "FSR 3" if (gpu, helper) == ("amd", "") else "DLSS" for gpu in ("nvidia", "amd") for helper in ("", *HELPERS) if (gpu, helper) != ("amd", "killed")}
has_bridge = os.path.exists(BRIDGE) and all(map(os.path.exists, BRIDGE_HELPERS))


def check_compatibility():
    """Compatibility.py, whose tests need no device"""
    result = subprocess.run([sys.executable, os.path.join(SOURCE, "Compatibility.py")], env=dict(os.environ, OUT=os.path.join(OUT, "compatibility")), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, errors="replace")
    return result.returncode, result.stdout


def do_run(name):
    if name == "compatibility":
        return check_compatibility()
    mode = name.split("-")[1]
    bridge = mode.startswith("bridge")
    libraries = [os.path.join(path, file) for path, _, files in os.walk(os.path.join(BUILDS["Publishing"], "Luma", "Bin")) for file in files]
    built = os.path.join(BRIDGE_HELPERS[1] if bridge else BUILDS["Publishing"], "Luma", "Bin")
    # Development's DLSS writes its state over the image
    upscalers = () if name.endswith("nodll") else ("FidelityFXSR", "XeSS") if name.endswith("refusing") else ("DLSS", "FidelityFXSR", "XeSS")
    dxvk = next((version for version in ("d3d9old", "d3d9") if mode.startswith(version)), None)
    app = [os.path.join(OUT, "Dxvk9SrTest.exe"), os.path.join(DXVK[dxvk], "d3d9.dll")] if dxvk else [os.path.join(OUT, (BRIDGE_APP if bridge else "VulkanSrTest") + ".exe")]
    files = [os.path.join(SOURCE, file) for file in ("Scene9.hlsl", "Surface.hlsl")] if dxvk else [os.path.join(OUT, shader + ".spv") for shader, *_ in SHADERS]
    folder = make_folder(name, app, files, [*libraries, *([] if X86 else [os.path.join(OUT, "RefusingFsr.dll")])],
                         [os.path.join(built, upscaler) for upscaler in upscalers])
    if bridge:
        for file in (BRIDGE, os.path.join(BRIDGE_HELPERS[0], "Luma-Upscaler.exe")):
            shutil.copy2(file, folder)
    if mode.removeprefix(dxvk or "bridge") in HELPERS[1:]:
        shutil.copy2(os.path.join(OUT, "helper", "Fake-Upscaler.exe"), folder)
    dlls = os.path.join(folder, "Luma", "Bin")
    if name.endswith("olddll"):
        shutil.copy2(os.path.join(built, "d3dcompiler_47.dll"), os.path.join(dlls, "FidelityFXSR", "amd_fidelityfx_upscaler_vk.dll"))
    if name.endswith(("refusing", "failing")):
        library = os.path.join(dlls, "FidelityFXSR", "amd_fidelityfx_upscaler_vk.dll")
        os.replace(library, os.path.join(dlls, "FidelityFXSR", "real.dll"))
        shutil.copy2(os.path.join(OUT, "RefusingFsr.dll"), library)
    return check(folder, *name.split("-"), RUNS.get(name, "None"))


known = [*([] if X86 else ["compatibility"]), *RUNS]
runs = sys.argv[1:] or [name for name in known if has_bridge or "-bridge" not in name]
if unknown := set(runs) - set(known + MEASURE):
    sys.exit(f"{unknown} aren't among {known}")
if not has_bridge and any("-bridge" in name for name in runs):
    sys.exit("Build Tools\\VulkanSrBridgeTest x64 Development-Release, and Tools\\VulkanSrTest Win32")
check_builds(runs)
build(SHADERS, [(APP_SOURCE, APP), (DXVK_SOURCE, (*APP, "d3dcompiler.lib")) if X86 else (REFUSING_SOURCE, LAYER)])
if X86 or any("-bridge" in name for name in runs):
    os.makedirs(os.path.join(OUT, "helper"), exist_ok=True)
    Builds.build_programs([Builds.Program("Fake-Upscaler.exe", (os.path.join(SOURCE, "FakeUpscaler.cpp"),), ("/O2", "/I", Builds.CORE), ("d3d11.lib", "dxgi.lib"))], {"x64": os.path.join(OUT, "helper")}, {"x64": ("x64", ())})
if any("-bridge" in name for name in runs):
    options = ("/O2", "/external:W0", "/external:I", os.path.join(Builds.LUMA2, "External", "Vulkan"), "/I", Builds.CORE, "/DLUMA_USE_SR_BRIDGE=1")
    Builds.build_programs([Builds.Program(BRIDGE_APP + ".exe", (APP_SOURCE,), options, ("user32.lib",))], {"x64": OUT}, {"x64": ("x64", ())})
do_runs(runs, do_run, dxvk=[run for run in runs if "-d3d9" in run], skipped=[] if sys.argv[1:] else [*([] if X86 or has_bridge else ["the bridge runs, VulkanSrBridgeTest and the Win32 VulkanSrTest aren't built"]), *(f"the {version} runs, {variable} isn't set" for version, variable in (("d3d9", "DXVK"), ("d3d9old", "DXVK_OLD")) if version in DXVK and not DXVK[version])])
