"""Builds what changed of VulkanDrawTest and does its runs (see Run.cmd)"""
import contextlib
import ctypes
import os
import shutil
import struct
import subprocess
import sys
import threading
import time
import zlib
from concurrent.futures import ThreadPoolExecutor

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VulkanCaptureTest"))
import Builds
from Runner import APP, BUILDS, CAPTURE_TEST, LAYER, LUMA2, OUT, SOURCE, X86, build, check, check_builds, do_runs, make_folder, stopped
from RunTools import copy_resources

SHADERS = [("QuadVS", "vs", "Scene.hlsl"), ("FillCS", "cs", "Scene.hlsl"), ("EmptyCS", "cs", "Scene.hlsl"),
           *((name, "ps", "Scene.hlsl") for name in ("FirstPS", "HookedPS", "LastPS", "ReplacedPS", "SubpassPS", "KeptPS", "SecondaryPS", "SamplePS", "SaturatePS", "Unorm8PS", "BlendInputPS", "FloorPS",
                                                     "AsyncPS", "BrokenPS")),
           ("EffectVS", "vs", "Effects.hlsl"), ("EffectPS", "ps", "Effects.hlsl"), ("EffectCS", "cs", "Effects.hlsl"),
           *((name, name[-2:].lower(), "Variants.hlsl") for name in ("ReplacedCS", "SharedCS", "PlainCS", "PatchCS", "UnknownCS", "HeapCS", "HeapPlainCS", "TexturesCS", "HeapTexturesCS", "TriangleVS", "LibraryPS", "PlainPS", "PlacedVS", "PushedVS", "TexturesPS", "BlendedPS",
                                                                     "FittingPS", "OtherInputPS", "WritingPS", "ImagePS", "MissingPS", "DxvkLightPS", "DxvkArrayPS")),
           ("HeapFullCS", "cs", "Variants.hlsl", "-DLAST_PAIRS=1"), ("HeapOverCS", "cs", "Variants.hlsl", "-DLAST_PAIRS=2"),
           ("PatchedPatchCS", "cs", "Variants.hlsl", "-fspv-entrypoint-name=PatchCS"), ("PatchedUnknownCS", "cs", "Variants.hlsl", "-fspv-entrypoint-name=UnknownCS"),
           ("ReadbackCS", "cs", "Readback.hlsl"),
           ("PositionVS", "vs", "Tracking.hlsl"), ("TargetPS", "ps", "Tracking.hlsl"), ("TwoTargetsPS", "ps", "Tracking.hlsl"), ("CornerHS", "hs", "Tracking.hlsl"), ("CornerDS", "ds", "Tracking.hlsl"), ("CornerGS", "gs", "Tracking.hlsl"),
           ("TriangleAS", "as", "Tracking.hlsl"), ("TriangleMS", "ms", "Tracking.hlsl"), ("BrightPS", "ps", "Tracking.hlsl"), ("OverriddenCS", "cs", "Tracking.hlsl"), ("EndlessCS", "cs", "Tracking.hlsl"), ("TrackingFeedback", "vert", "TrackingFeedback.vert"),
           *((name, name[-2:].lower(), "Motion.hlsl") for name in ("MotionUniformVS", "MotionPushVS", "MotionInstancedVS", "MotionSkinnedVS", "MotionStreamVS", "MotionLastVS", "MotionOffsetVS", "MotionPlainVS",
                                                                   "MotionReplacedVS", "MotionWritingVS", "MotionNumberedVS", "MotionMS", "MotionGS", "MotionHS", "MotionDS", "MotionPS", "MotionGlassPS", "MotionHalfPS", "MotionDensePS", "MotionVaryingVS", "MotionVaryingPS", "MotionNoAlphaPS", "MotionCutPS", "MotionDepthPS", "MotionReplacedPS", "MotionLumaPS")), ("MotionAddress", "vert", "MotionAddress.vert"), ("MotionPlace", "vert", "MotionPlace.vert"),
           ("PassesVS", "vs", "Passes.hlsl"), ("PassesPS", "ps", "Passes.hlsl"), ("SamplesPS", "ps", "Passes.hlsl"), ("PassesDepthPS", "ps", "Passes.hlsl"), ("SamplesCS", "cs", "Passes.hlsl"),
           ("Both", "lib", "Variants.hlsl"), ("HeapRays", "lib", "Variants.hlsl"), ("VariantsGame", "frag", "VariantsGame.frag"),
           ("RecipesVS", "vs", "Recipes.hlsl"), *((name, "ps", "Recipes.hlsl") for name in ("RecipesClampedPS", "RecipesCallbackPS", "RecipesResourcesPS", "RecipesUnknownPS", "RecipesOutputPS", "RecipesStoredPS", "RecipesGatherPS", "RecipesRefusedPS")), ("RecipesCalls", "frag", "RecipesCalls.frag")]
# Shaders/'s that replace a shader of the test's: the copies have its hash in their names
REPLACEMENTS = {"ReplacedPS": "Replaced.hlsl", "ReplacedCS": "Variants.cs_5_0.hlsl", "SharedCS": "Variants.cs_5_0.hlsl", "HeapCS": "VariantsHeap.cs_5_0.hlsl", "HeapFullCS": "VariantsHeap.cs_5_0.hlsl", "HeapOverCS": "VariantsHeap.cs_5_0.hlsl",
                "TexturesCS": "VariantsTextures.cs_5_0.hlsl", "HeapTexturesCS": "VariantsHeapTextures.cs_5_0.hlsl", "TexturesPS": "VariantsTextures.ps_5_0.hlsl", "Both": "Variants.ps_5_0.hlsl",
                "LibraryPS": "Variants.ps_5_0.hlsl", "BrightPS": "Tracking.ps_5_0.hlsl", "MotionReplacedVS": "Motion.vs_5_0.hlsl", "MotionReplacedPS": "Motion.ps_5_0.hlsl",
                "MotionLumaPS": "MotionLuma.ps_5_0.hlsl"}
DXVK = os.environ.get("DXVK")
# The run's app, else DXVK's
APPS = dict.fromkeys(("classic", "modern", "upgraded", "upgradedmodern", "publishing"), "VulkanDrawTest") | {
    "effects": "EffectsTest", "uploads": "UploadTest", "variants": "VariantsTest", "replaced": "ReplacedTest", "replacedpublishing": "ReplacedTest", "readback": "ReadbackTest", "readbackpublishing": "ReadbackTest", "tracking": "TrackingTest", "trackingdred": "TrackingTest", "drawcost": "TrackingTest", "cost": "CostTest", "ways": "TrackingTest", "motion": "MotionTest", "passes": "PassesTest", "passescopied": "PassesTest", "passesplain": "PassesTest", "latency": "LatencyTest", "latencygame": "LatencyTest", "latencyids": "LatencyTest", "display": "DisplayTest", "displaypublishing": "DisplayTest", "surface": "DisplayTest", "reshade": "DisplayTest", "reshadelayer": "DisplayTest", "reshadereal": "DisplayTest", "dlssg": "FrameGenerationTest", "fsrfg": "FrameGenerationTest", "xessfg": "FrameGenerationTest", "fgmeasure": "FrameGenerationTest", "split": "SplitTest",
    "splitclassic": "VulkanDrawTest", "splitmodern": "VulkanDrawTest", "splitpublishing": "VulkanDrawTest", "splittracking": "TrackingTest", "splitvariants": "VariantsTest",
    "recipes": "RecipesTest", "recipesobjects": "RecipesTest", "recipespublishing": "RecipesTest", "splitrecipes": "RecipesTest"}
# A real lost device hangs the GPU until Windows resets its driver, which freezes the screen and can crash the PC: there is no such run unless this asks for it
if os.environ.get("LUMA_TEST_LOSE_DEVICE") == "1":
    APPS["lostdevice"] = "TrackingTest"
# To find whose error a failed passes run is, what a driver does without Luma, and what Development.Validation.Dred and following the calls cost: only when they are asked for
NAMED = ("passescopied", "passesplain", "ways", "drawcost", "cost", "lostdevice", "fgmeasure")
COST_BASE = os.environ.get("LUMA_COST_BASE")  # The cost run compares with the builds in it: Development\vulkan-1.dll and Publishing\vulkan-1.dll
RESHADE = os.environ.get("RESHADE")  # The real one's x64 dll with add-ons, for the runs with it. The runs with ReShade are x64 ones
DXP = os.environ.get("LumaDxpDir")  # DXP's SDK, which the builds of Luma then have too (Luma2.Game.props)
EFFECT = """#include "ReShade.fxh"
float4 WhitePS(float4 position : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
   return uv.x < 0.5 ? 1.0 : tex2D(ReShade::BackBuffer, uv);
}
technique White
{
   pass
   {
      VertexShader = PostProcessVS;
      PixelShader = WhitePS;
   }
}
"""
# Of what ReShade.fxh has only this
EFFECT_HEADER = """#pragma once
namespace ReShade
{
   texture BackBufferTex : COLOR;
   sampler BackBuffer { Texture = BackBufferTex; };
}
void PostProcessVS(in uint id : SV_VertexID, out float4 position : SV_Position, out float2 texcoord : TEXCOORD)
{
   texcoord = float2(id == 2 ? 2.0 : 0.0, id == 1 ? 2.0 : 0.0);
   position = float4(texcoord * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
"""
# The starts of these runs' apps, in Check.py: at once, each in a folder of its own. AMD's are one after another, in Check.py's order.
PARTS = {"nvidia-dlssg": {"dlssg": ("d3d11dlss", "SDR", "other", "stall", "HDR10"), "dlssgidle": ("wait", "compute", "d3d11")},
         "nvidia-fsrfg": {"fsrfg": ("SDR", "HDR10"), "fsrfgidle": ("id", "compute", "transfer", "version", "nodll")},
         "nvidia-xessfg": {"xessfg": ("SDR", "lost", "colors", "HDR10"), "xessfgidle": ("id", "compute", "transfer", "nodll")}}
# Frame generation in the 64 bit helper: a 32 bit app's, and in 64 bit, for the validation layer, that of VulkanDrawBridgeTest's Development build with the
# helper and the SDKs of the 32 bit one's. A run's apps start one after another: each part takes the focus, and has a helper with a device of its own.
BRIDGE = os.path.join(LUMA2, "Binaries", "Development-Release", "VulkanDrawBridgeTest", "vulkan-1.dll")
BRIDGE_HELPER = os.path.join(LUMA2, "Binaries", "Development-Release", "Win32", "VulkanDrawTest")
# Their apps take the focus, which fails while someone uses the PC. NO_FOCUS: "nofocus" was asked for, all the runs but these, of whose parts only the idle ones are left.
FOCUSED = ("dlssg", "fsrfg", "xessfg", "fgmeasure")  # And BRIDGED and DXVK_FG_RUNS
NO_FOCUS = sys.argv[1:] == ["nofocus"]
has_bridge = X86 or os.path.exists(BRIDGE) and os.path.exists(BRIDGE_HELPER)
BRIDGED = {"bridgedlssg": ("SDR", "HDR10", "auto"), "bridgefsrfg": ("SDR", "HDR10", "id", "wait", "compute", "transfer", "unshared", "version", "refuse", "old", "nodll")}
APPS |= dict.fromkeys(BRIDGED, "FrameGenerationTest")
if X86:  # There is no other
    del APPS["dlssg"], APPS["fsrfg"], APPS["xessfg"], APPS["fgmeasure"]
    PARTS = {}
# One app generates at a time, with the focus: they start beside the others, and take turns with it by themselves (FrameGenerationTest.cpp)
others, others_lock, others_ended = 0, threading.Lock(), threading.Event()  # NVIDIA's other checks
SDKS = {"dlssg": ("Streamline", "DLSS"), "fsrfg": ("FidelityFXFG", "DLSS"), "xessfg": ("XeSS", "DLSS"), "fgmeasure": ("Streamline", "FidelityFXFG", "XeSS", "DLSS"), "dxvkxessfg": ("XeSS", "DLSS"), "dxvkdlssg": ("Streamline", "DLSS"), **dict.fromkeys(("dxvkfsrfg", "dxvkvsync30", "dxvkvsync5"), ("FidelityFXFG", "DLSS")),
        "dxvkvsync30fsr": ("FidelityFXFG", "FidelityFXSR"), "dxvkvsync30taa": ("FidelityFXFG",), "dxvkoffvsync30": ("FidelityFXFG", "DLSS"), "dxvkoutput": ("DLSS",), "dxvkreshade": ("DLSS",),  # What the cards without DLSS upscale with
        "bridgedlssg": ("Streamline", "FidelityFXFG", "DLSS"), "bridgefsrfg": ("FidelityFXFG", "DLSS")}
if X86:
    SDKS["dxvkdlssg"] = SDKS["bridgedlssg"]
RUNS = [f"{gpu}-{mode}" for gpu in ("nvidia", "amd") for mode in APPS if (RESHADE or mode != "reshadereal") and (DXP or "recipes" not in mode) and not (X86 and mode.startswith("reshade")) and (gpu, mode) not in (("amd", "latencygame"), ("amd", "latencyids"), ("amd", "dlssg"), ("amd", "bridgedlssg"))]
# 32 bit D3D9 games on DXVK 3 and, with DXVK_OLD set to the folder of a 32 bit d3d9.dll, on 1.x or 2.x, whose shader keys are others
D3D9 = {"d3d9": os.path.join(DXVK, "x32") if DXVK else None, "d3d9old": os.environ.get("DXVK_OLD")} if X86 else {}
D3D9 |= {"split" + mode: folder for mode, folder in D3D9.items()}
if "d3d9old" in D3D9:  # The keys of up to 2.x are known without the dev MCP
    D3D9["d3d9publishing"] = D3D9["d3d9old"]
if "d3d9" in D3D9:  # The shaders DXVK 3 makes for AMD's driver, on NVIDIA's (PresentLayer.cpp)
    D3D9["d3d9amd"] = D3D9["d3d9"]
DXVK_RUNS = [f"{gpu}-{mode}" for gpu in ("nvidia", "amd") for mode in D3D9 if D3D9[mode] and (gpu, mode) != ("amd", "d3d9amd")] + [f"{gpu}-{split}{mode}" for split in ("", "split") for gpu, mode in (("nvidia", "sets"), ("nvidia", "buffer"), ("nvidia", "heap"), ("amd", "sets"), ("amd", "buffer"))]  # AMD's driver has no descriptor heaps yet

# With frame generation: one after another, on both cards, after all of NVIDIA's others, as each needs the focus to itself. One lost the GPU (nvlddmkm 153) while DXVK made its swapchains
# again: it didn't come back in five full runs since VkQueue calls are serialized (VulkanQueues.hpp), its cause stays unproven.
# In 32 bit the helper generates. The run "sets" is without its files.
DXVK_FG_RUNS = ["nvidia-dxvkoutput", "nvidia-dxvkdlssg", "nvidia-dxvkfsrfg", "amd-dxvkfsrfg"] if X86 else ["nvidia-dxvkoutput", "nvidia-dxvkreshade", "nvidia-dxvkdlssg"] + [f"{gpu}-{mode}" for gpu in ("nvidia", "amd") for mode in ("dxvkfsrfg", "dxvkxessfg", "dxvkoffvsync30", "dxvkvsync30", "dxvkvsync30fsr", "dxvkvsync30taa", "dxvkvsync5")]
DXVK_RUNS += DXVK_FG_RUNS
undone, undone_lock = set(), threading.Lock()  # What they wait for


def in_source(*files):
    return [os.path.join(SOURCE, file) for file in files]


def in_dxvk():
    return [os.path.join(DXVK, "x32" if X86 else "x64", file) for file in ("d3d11.dll", "dxgi.dll")]


def write_dds(path):
    """4x4, R32G32B32A32_FLOAT, 0.375 in blue and the column in red"""
    header = struct.pack("<4s7I44x", b"DDS ", 124, 0x1007, 4, 4, 64, 0, 1) + struct.pack("<2I4s5I5I", 32, 4, b"DX10", 0, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0)
    with open(path, "wb") as file:
        file.write(header + struct.pack("<5I", 2, 3, 0, 1, 0) + b"".join(struct.pack("<4f", column, 0, 0.375, 1) for column in range(4)) * 4)


def write_files(folder, **files):
    for name, text in files.items():
        with open(os.path.join(folder, name.replace("_", ".")), "w", newline="\n") as file:
            file.write(text)


def add_reshade(folder, mode, library):
    """Next to Luma, or in a folder of its own with a manifest, as it's installed for all games"""
    target = os.path.join(folder, "ReShade") if mode == "reshadelayer" else folder
    os.makedirs(target, exist_ok=True)
    shutil.copy2(library, os.path.join(target, "ReShade64.dll"))
    if mode == "reshadelayer":
        shutil.copy2(os.path.join(SOURCE, "ReShadeLayer.json"), target)
        write_files(folder, ReShade_ini="")
    elif mode == "reshadereal":
        write_files(folder, ReShade_ini="[GENERAL]\nEffectSearchPaths=.\\\nPresetPath=.\\ReShadePreset.ini\nNoReloadOnInit=0\n[OVERLAY]\nTutorialProgress=4\n[ADDON]\nAddonPath=.\\\n",
                    ReShadePreset_ini="Techniques=White@White.fx\n", White_fx=EFFECT, ReShade_fxh=EFFECT_HEADER)


def add_recipes(folder):
    """The test's and Core's, each with a comment of this start's: nothing is cached for them yet"""
    for source, target in ((os.path.join(SOURCE, "Recipes"), "Recipes"), (os.path.join(LUMA2, "Resources", "Global", "Recipes"), os.path.join("Global", "Recipes"))):
        target = os.path.join(folder, "Luma", target)
        shutil.rmtree(target, ignore_errors=True)
        shutil.copytree(source, target)
        for path, _, files in os.walk(target):
            for file in files:
                with open(os.path.join(path, file), "a") as recipe:
                    recipe.write(f"# {os.getpid()} {time.time()}\n")


def prepare(name, mode, decides=()):
    app = APPS.get(mode)
    reshade = [RESHADE if mode == "reshadereal" else os.path.join(OUT, "ReShadeLayer.dll")] if "reshade" in mode else []
    bins = [os.path.join(BRIDGE_HELPER if mode in BRIDGED else BUILDS["Development"], "Luma", "Bin", sdk) for sdk in SDKS.get(mode, ())]
    if app:
        folder = make_folder(name, [os.path.join(OUT, app + ".exe")], [os.path.join(OUT, shader + ".spv") for shader, *_ in SHADERS] + ([os.path.join(OUT, "TrackingTest.pdb")] if app == "TrackingTest" else []),
                             [*decides, *reshade, *(entry.path for sdk in bins for entry in os.scandir(sdk) if entry.is_file())], bins)
    elif mode in D3D9:
        folder = make_folder(name, [os.path.join(OUT, "Dxvk9Test.exe"), os.path.join(D3D9[mode], "d3d9.dll")], [])
    else:
        app_name = "DxvkFrameGenerationTest.exe" if mode in SDKS else "DxvkCaptureTest.exe"
        folder = make_folder(name, [os.path.join(OUT, app_name), *in_dxvk()], [], [entry.path for sdk in bins for entry in os.scandir(sdk) if entry.is_file()] + reshade, bins)
    if mode in BRIDGED:
        for file in (*([] if X86 else [BRIDGE]), os.path.join(BRIDGE_HELPER, "Luma-Upscaler.exe"), os.path.join(OUT, "helper", "Fake-Upscaler.exe")):
            shutil.copy2(file, folder)
    shaders, textures = os.path.join(folder, "Luma", "Shaders"), os.path.join(folder, "Luma", "Textures")
    copy_resources("Textures", folder)
    for file in os.listdir(os.path.join(SOURCE, "Shaders")):
        if file not in REPLACEMENTS.values():
            shutil.copy2(os.path.join(SOURCE, "Shaders", file), shaders)
    if app:
        for shader, replacement in REPLACEMENTS.items():
            with open(os.path.join(OUT, shader + ".spv"), "rb") as file:
                value = zlib.crc32(file.read())
            target = next((stage for stage in ("cs_5_0", "vs_5_0") if f".{stage}." in replacement), "ps_5_0")
            shutil.copy2(os.path.join(SOURCE, "Shaders", replacement), os.path.join(shaders, f"{shader}_0x{value:08X}.{target}.hlsl"))
    recipes = os.path.join(folder, "Luma", "Recipes")
    shutil.rmtree(recipes, ignore_errors=True)
    if "recipes" in mode:
        add_recipes(folder)
        shutil.copy2(os.path.join(OUT, "RecipesD3D11Test.exe"), folder)
    write_dds(os.path.join(textures, "test_file.dds"))
    if reshade:
        add_reshade(folder, mode, *reshade)
    return folder


def keep_turn():
    """The first turn is this script's, until the other apps have ended: beside a dozen that start, a provider leaves out images"""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateMutexW.restype = ctypes.c_void_p
    turn = ctypes.c_void_p(kernel32.CreateMutexW(None, True, "LumaTestFocus"))
    kept.set()
    others_ended.wait()
    kernel32.ReleaseMutex(turn)


@contextlib.contextmanager
def focus_turn():
    """One with the apps that take turns by themselves. Without it once the checks are stopped: they start nothing then"""
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateMutexW.restype = ctypes.c_void_p
    turn = ctypes.c_void_p(kernel32.CreateMutexW(None, False, "LumaTestFocus"))
    has_turn = False
    while not has_turn and not stopped.is_set():
        has_turn = kernel32.WaitForSingleObject(turn, 500) in (0, 0x80)  # Abandoned: by one that failed
    try:
        yield
    finally:
        if has_turn:
            kernel32.ReleaseMutex(turn)
        kernel32.CloseHandle(turn)


@contextlib.contextmanager
def as_other():
    global others
    try:
        yield
    finally:
        with others_lock:
            others -= 1
            if others == 0:
                others_ended.set()


def do_part(gpu, mode, part):
    name = f"{gpu}-{'-'.join(part)}"
    if not part[0].endswith("idle"):
        return check(prepare(name, mode), gpu, *part, slots=contextlib.nullcontext())
    with as_other():
        return check(prepare(name, mode), gpu, *part)


def do_cost(gpu):
    """A folder for each build"""
    folders = {"publishing": prepare(f"{gpu}-costpublishing", "cost")}
    for build in ("Development", "Publishing") if COST_BASE else ():
        library = os.path.join(COST_BASE, build, "vulkan-1.dll")
        folder = folders["base" + build.lower()] = prepare(f"{gpu}-costbase{build.lower()}", "cost", [library])
        shutil.copy2(library, folder)
    return check(prepare(f"{gpu}-cost", "cost"), gpu, "cost", *(f"{build}={folder}" for build, folder in folders.items()))


def is_focused(run):
    return run in DXVK_FG_RUNS or run.endswith((*FOCUSED, *BRIDGED))


def get_parts(name):
    return [(kind, part) for kind, names in PARTS[name].items() for part in names if not NO_FOCUS or kind.endswith("idle")]


def do_run(name):
    if name in DXVK_FG_RUNS:
        while undone and not X86 and not stopped.wait(0.5):  # Those of DXVK go one after another there by themselves
            pass
        with focus_turn():
            return check(prepare(name, name.split("-")[1]), *name.split("-"))
    try:
        return do_other_run(name)
    finally:
        with undone_lock:
            undone.discard(name)


def do_other_run(name):
    gpu, mode = name.split("-")
    if mode == "cost":
        return do_cost(gpu)
    if mode in BRIDGED:
        done = []
        shared = prepare(name, mode) if gpu == "amd" else None  # Its starts are of one device (make_folder in Runner.py)
        for part in ("SDR", "HDR10") if shared else BRIDGED[mode]:
            # Not in the last one's folder: its helper can still be ending
            folder = shared or prepare(f"{name}-{part.lower()}", mode)
            # A 32 bit app's shaders are compiled in the helper, which Fake-Upscaler.exe can't do: they're the first part's
            cache = os.path.join("Luma", "Shaders", "Cache")
            if done and not shared:
                shutil.copytree(os.path.join(OUT, f"{name}-{BRIDGED[mode][0].lower()}", cache), os.path.join(folder, cache), dirs_exist_ok=True)
            done.append(check(folder, gpu, mode, part))
            if shared and done[-1][0]:
                break
        return max(code for code, _ in done), "\n".join(output for _, output in done)
    if name in PARTS:
        parts = get_parts(name)
        with ThreadPoolExecutor(len(parts)) as pool:
            done = list(pool.map(lambda part: do_part(gpu, mode, part), parts))
        return max(code for code, _ in done), "\n".join(output for _, output in done)
    with as_other() if gpu == "nvidia" and mode != "fgmeasure" else contextlib.nullcontext():
        return check(prepare(name, mode), gpu, mode)


known = RUNS + (DXVK_RUNS if DXVK else [])
if any(run.endswith("-lostdevice") for run in sys.argv[1:]) and (os.environ.get("LUMA_TEST_LOSE_DEVICE") != "1" or len(sys.argv) != 2):
    sys.exit("lostdevice hangs the GPU until Windows resets its driver, which freezes the screen and can crash the PC: alone, and only with LUMA_TEST_LOSE_DEVICE=1")
named = [] if NO_FOCUS else sys.argv[1:]
runs = named or [run for run in known if not run.endswith(NAMED) and (has_bridge or not run.endswith(tuple(BRIDGED)))]
if NO_FOCUS:
    runs = [run for run in runs if run in PARTS or not is_focused(run)]
runs.sort(key=is_focused)  # AMD's go one after another, and none after one that failed: the focus can be lost without an error of Luma's
if unknown := set(runs) - set(known):
    sys.exit(f"{unknown} aren't among {known}" + ("" if DXVK else f", and {DXVK_RUNS} need DXVK"))
has_cost = any(run.endswith("-cost") for run in runs)
if has_cost and len(runs) != 1:
    sys.exit("The cost run measures times: alone, one gpu at a time")
if not has_bridge and any(run.endswith(tuple(BRIDGED)) for run in runs):
    sys.exit("Build Tools\\VulkanDrawBridgeTest x64 and Tools\\VulkanDrawTest Win32, Development-Release")
undone.update(run for run in runs if run.startswith("nvidia-") and run not in DXVK_FG_RUNS)
check_builds([*runs, "publishing"] if has_cost else runs)
# With symbols, for a crash's stack in a driver
files = [(source, (*APP, "dbghelp.lib", "pdh.lib", "/Z7", "/DEBUG") if source.endswith(("TrackingTest.cpp", "FrameGenerationTest.cpp")) else APP) for source in in_source(*(app + ".cpp" for app in (*dict.fromkeys(APPS.values()), "ClampTest", "LostDeviceTest", "MotionVectorShaderTest")))] + [(source, LAYER) for source in in_source("PresentLayer.cpp", *([] if X86 else ["ReShadeLayer.cpp"]))]
if any("recipes" in run for run in runs):
    files.append((*in_source("RecipesD3D11Test.cpp"), (*APP, "d3dcompiler.lib")))
if DXVK:
    files.append((os.path.join(CAPTURE_TEST, "DxvkCaptureTest.cpp"), (*APP, "d3dcompiler.lib")))
    files.append((*in_source("DxvkFrameGenerationTest.cpp"), (*APP, "d3dcompiler.lib", "dbghelp.lib", "/Z7", "/DEBUG")))  # With symbols, for a crash's stack
if X86:
    files.append((*in_source("Dxvk9Test.cpp"), (*APP, "d3dcompiler.lib")))
shutil.copy2(*in_source("PresentLayer.json"), OUT)
build(SHADERS, files)
os.makedirs(os.path.join(OUT, "helper"), exist_ok=True)
Builds.build_programs([Builds.Program("Fake-Upscaler.exe", tuple(in_source("FakeFrameGenerator.cpp")), ("/O2", "/I", Builds.CORE, "/I", Builds.SHARED, "/I", Builds.SHADERS), ())], {"x64": os.path.join(OUT, "helper")}, {"x64": ("x64", ())})
# Without a device, at once
CHECKS = {"the clamp of SPIR-V outputs": [sys.executable, *in_source("ClampCheck.py"), os.path.join(OUT, "ClampTest.exe"), os.path.join(OUT, "clamps")],
          "the report of a lost device": [os.path.join(OUT, "LostDeviceTest.exe")],
          "the shared shader includes as SPIR-V": [sys.executable, *in_source("IncludesCheck.py"), os.path.join(OUT, "includes")],
          "the motion vectors of SPIR-V vertex shaders": [sys.executable, *in_source("MotionVectorShaderCheck.py"), os.path.join(OUT, "MotionVectorShaderTest.exe"), os.path.join(OUT, "motionvectors")]}
with ThreadPoolExecutor(len(CHECKS)) as pool:
    checked = list(pool.map(lambda command: subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace"), CHECKS.values()))
for what, result in zip(CHECKS, checked):
    print(f"{what}:\n{result.stdout}", end="")
if failed := sum(result.returncode != 0 for result in checked):
    sys.exit(f"{failed} failed")
others = sum(name.startswith("nvidia-") and not name.endswith((*BRIDGED, "fgmeasure")) for name in runs if name not in PARTS and name not in DXVK_FG_RUNS) + sum(kind.endswith("idle") for name in runs if name in PARTS for kind, _ in get_parts(name))
# An app that loses the focus sets it, and those that wait for their turn end (FrameGenerationTest.cpp). It's there while this script is.
ctypes.WinDLL("kernel32").CreateEventW(None, True, False, "LumaTestFocusLost")
if others:
    kept = threading.Event()
    threading.Thread(target=keep_turn, daemon=True).start()  # It ends with this process, however that ends, and the turn with it
    kept.wait()
do_runs(runs, do_run, alone=[run for run in DXVK_FG_RUNS if run.startswith("nvidia-")], dxvk=DXVK_RUNS if DXVK else [], skipped=[] if named else [*(["the runs that take the focus"] if NO_FOCUS else []), *([] if has_bridge else ["the bridge runs, VulkanDrawBridgeTest and the Win32 VulkanDrawTest aren't built"]), *(f"the {what} runs, {what.upper()} isn't set" for what, found in (("DXVK", DXVK), ("ReShade", RESHADE), ("LumaDxpDir", DXP)) if not found)])
