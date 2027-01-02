"""Assassin's Creed Valhalla: what Luma draws around an upscaler in place of the game's TAA, on WARP. No game and no GPU.

    python Check.py [--mutations]

Compiles Luma_ACV_Upscaler.hlsl strictly with every variant of the defines, and runs both entry points as Core compiles them (without optimizations) and
optimized. ShaderCheck.cpp draws them and has the reference. --mutations: faults put into the shaders on purpose, each of which has to fail. Needs Visual Studio."""
import argparse
import ctypes
import itertools
import os
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "VulkanCaptureTest"))
from Builds import LUMA2, SHADERS, Program, build_programs, get_environment, get_out  # noqa: E402

GAME = os.path.join(LUMA2, "Resources", "Assassin's Creed Valhalla", "Shaders")
FILE = os.path.join(GAME, "Luma_ACV_Upscaler.hlsl")
VERTEX = os.path.join(SHADERS, "Core", "Luma_Copy_VS.vs_5_0.hlsl")  # What the siblings draw with DrawResources
ENTRIES = ("inputs_ps", "encode_ps")
STRICT = ("/Ges", "/WX")
LEVELS = {"as Core compiles": "/O0", "optimized": "/O3"}
TEST = Program("ShaderCheck.exe", (os.path.join(HERE, "ShaderCheck.cpp"),), ("/O2", "/WX"), ("d3d11.lib", "dxgi.lib"))
MUTATIONS = {
    "no check of the color": ("color = (color >= 0.0 && color <= FLT_MAX) ? color : 0.0;", ""),
    "infinity as a color": ("color <= FLT_MAX", "color <= 65504.0 * 2e34"),
    "PQ above 1": ("PQ_to_Linear(color, GCT_SATURATE)", "PQ_to_Linear(color, GCT_NONE)"),
    "no largest color": ("min(gamma_sRGB_to_linear(color, GCT_NONE), MAX_LINEAR)", "gamma_sRGB_to_linear(color, GCT_NONE)"),
    "1.0 = 100 nits": ("/ sRGB_WhiteLevelNits;", "/ Rec709_WhiteLevelNits;"),
    "the texture's rounding": ("ApplyFP16StoreRoundingCorrection", ""),
    "sRGB as 2.2": ("gamma_sRGB_to_linear(color, GCT_NONE)", "gamma_to_linear(color, GCT_NONE)"),
    "0 at code 2048": ("(code - 2047)", "(code - 2048)"),
    "bytes cut": ("* 255.0 + 0.5", "* 254.99"),
    "g's halves swapped": ("(bytes.g >> 4)", "(bytes.g & 15)"),
    "motion vectors 25% longer": ("* 0.2 *", "* 0.25 *"),
    "motion turned around": ("output.motion = -(", "output.motion = ("),
    "the sky's own motion vectors": ("(is_sky || HasMotionVectors == 0.0)", "(HasMotionVectors == 0.0)"),
    "motion vectors that aren't there": ("(is_sky || HasMotionVectors == 0.0)", "(is_sky)"),
    "no check of the motion": ("all(abs(output.motion) < 65504.0) ? output.motion : 0.0", "output.motion"),
    "the camera upside down": ("previous.z * float2(0.5, -0.5)", "previous.z * 0.5"),
    "the sky behind the far depth only": ("linear_depth >= FarDepth", "linear_depth > FarDepth"),
    "the sky's depth": ("is_sky ? 0.0 : saturate", "saturate"),
    "near pixels with the sky's motion": ("is_sky ? 0.0 : (1.0 / linear_depth - InverseFarDepth)", "0.0"),
    "the camera's way from the camera on": ("(1.0 / linear_depth - InverseFarDepth)", "(1.0 / linear_depth)"),
    "the sky at its own depth": ("is_sky ? 0.0 : (1.0", "(1.0"),
    "depth not limited": ("is_sky ? 0.0 : saturate(NearPlane / linear_depth)", "is_sky ? 0.0 : NearPlane / linear_depth"),
    "the camera's depth without motion vectors": ("output.depth = is_sky", "output.depth = (is_sky || HasMotionVectors == 0.0)"),
    "the dither blend everywhere": ("dither.a > 0.5", "dither.a >= 0.0"),
    "the dither blend nowhere": ("dither.a > 0.5", "dither.a > 1.5"),
    "reactive not limited": ("min(ResponsiveMap.Load(int3(pixel, 0)), MaxReactive)", "ResponsiveMap.Load(int3(pixel, 0))"),
    "output not limited": ("clamp(UpscaledMap.Load(int3(position.xy, 0)).rgb, 0.0, MAX_LINEAR)", "UpscaledMap.Load(int3(position.xy, 0)).rgb"),
    "sRGB for PQ": ("EncodesPQ != 0.0", "EncodesPQ == 0.0"),
    "noise of any amplitude": ("if (NoiseAmplitude > 0.0)", ""),
    "noise of another seed": ("+ uint(NoiseSeed)", ""),
    "noise of another hash": ("hash >> 15", "hash >> 14"),
    "noise above 0": ("/ 4294967296.0 - 0.5", "/ 4294967296.0"),
    "history without noise": ("output.history = output.color;", "output.history = UpscaledMap.Load(int3(position.xy, 0));"),
    "history's weight": ("output.history = output.color;", "output.history = float4(color, 0.0);"),
    "mask left as it was": ("output.mask = 0.0;", "output.mask = 0.5;"),
}


def compile_shader(path, profile, entry, output, flags, defines=None):
    """What is wrong with it, or None"""
    defines = {"DEVELOPMENT": 0, "TEST": 0} | (defines or {})
    command = ["fxc.exe", "/nologo", "/T", profile, "/E", entry, *flags, *(f"/D{name}={value}" for name, value in defines.items()), "/I", GAME, "/I", SHADERS]
    command += ["/Fo", output or "NUL", path]
    environment = get_environment("x64")
    command[0] = shutil.which(command[0], path=next(value for name, value in environment.items() if name.upper() == "PATH"))
    result = subprocess.run(command, env=environment, capture_output=True, text=True, errors="replace")
    return result.stderr.strip() or (f"fxc's exit code is {result.returncode}" if result.returncode else None)


def run(out, source, name, level, flags):
    """[exit code, what it printed] of one compile of the shaders"""
    paths = [os.path.join(out, f"{name}_{level.split()[0]}_{entry}.cso") for entry in ENTRIES]
    for entry, path in zip(ENTRIES, paths):
        if messages := compile_shader(source, "ps_5_0", entry, path, (flags, *(STRICT if name == "ours" else ()))):
            return None, messages
    result = subprocess.run([os.path.join(out, TEST.name), os.path.join(out, "vertex.cso"), *paths], capture_output=True, text=True, errors="replace")
    return result.returncode, result.stdout


def check_mutations(out):
    with open(FILE, encoding="utf-8", newline="") as file:
        text = file.read()

    def check(item):
        index, (name, (old, new)) = item
        if text.count(old) != 1:
            return f"  FAIL {name}: its text is there {text.count(old)} times"
        path = os.path.join(out, f"Mutation{index}.hlsl")
        with open(path, "w", encoding="utf-8", newline="") as file:
            file.write(text.replace(old, new))
        code, printed = run(out, path, f"mutation{index}", "as Core compiles", LEVELS["as Core compiles"])
        failures = [line.strip() for line in printed.splitlines() if line.startswith("  FAIL")]
        return f"  ok   {name}: {failures[0]}" if code and failures else f"  FAIL {name}: not found, {printed[-300:] if code is None else code}"

    print("Mutations:")
    with ThreadPoolExecutor(4) as pool:
        lines = list(pool.map(check, enumerate(MUTATIONS.items())))
    print("\n".join(lines))
    return sum(line.startswith("  FAIL") for line in lines)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--mutations", action="store_true")
    arguments = parser.parse_args()
    ctypes.windll.kernel32.SetPriorityClass(ctypes.c_void_p(-1), 0x4000)  # Below normal, and so what it starts
    out = get_out("LumaValhallaSrCheck")
    build_programs([TEST], {"x64": out}, {"x64": ("x64", ())})

    failed = 0
    for entry, development, test, (level, flags) in itertools.product(ENTRIES, (0, 1), (0, 1), LEVELS.items()):
        if messages := compile_shader(FILE, "ps_5_0", entry, None, (flags, *STRICT), {"DEVELOPMENT": development, "TEST": test}):
            print(f"  FAIL {entry}, DEVELOPMENT {development}, TEST {test}, {level}: {messages}")
            failed += 1
    if messages := compile_shader(VERTEX, "vs_5_0", "main", os.path.join(out, "vertex.cso"), STRICT):
        sys.exit(messages)
    for level, flags in LEVELS.items():
        code, printed = run(out, FILE, "ours", level, flags)
        print(f"{level}:\n{printed}")
        failed += code != 0
    if arguments.mutations:
        failed += check_mutations(out)
    print(f"{failed} failed" if failed else "All passed")
    sys.exit(failed)


if __name__ == "__main__":
    main()
