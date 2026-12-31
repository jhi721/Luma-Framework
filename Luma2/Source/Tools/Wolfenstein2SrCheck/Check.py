"""Wolfenstein II: the C++ side of its Render Scale and of frame generation's camera, and what its shaders do to values that the game's
R11G11B10_FLOAT scene couldn't hold, on the CPU. No game and no GPU.

    python Check.py [--game <NewColossus_x64vk.exe, unpacked>] [--shaders <folder of its SPIR-V, "<hash>.<stage>.spv">]

ScaleCheck.cpp: the sizes, the jitter's phases, the engine's variables and what runs in the place of its calls. --game also looks for the engine's
code in the executable. CameraCheck.cpp: the camera's matrices against the shader's motion vectors. ShaderCheck.cpp, with --shaders:
the game's pixel shaders that Render Scale changes, through the Vulkan SDK's validator. The shaders are compiled as Core does for Vulkan, with
warnings as failures, and DoomToneCheck's Spirv.py runs them. VULKAN_SDK: for dxc. Needs Visual Studio."""
import argparse
import concurrent.futures
import os
import struct
import subprocess
import sys
import tempfile

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Native  # noqa: E402
import Spirv  # noqa: E402

F32 = np.float32
GAME = "Wolfenstein II The New Colossus"
SHADERS, CORE = (os.path.join(Native.LUMA2, "Resources", name, "Shaders") for name in (GAME, "Global"))
CBUFFER, UAV = 48, 96  # Where Core moves b0 and u0 of Luma's own shaders (Compiler::OWN_SPIRV_*_SHIFT)
failures = 0


def check(name, passed, detail=""):
    global failures
    print(f"{'ok  ' if passed else 'FAIL'} {name}{': ' + detail if detail else ''}")
    failures += not passed


def compile_shaders(output):
    tools = os.path.join(os.environ["VULKAN_SDK"], "Bin")
    entries = {entry: ("Luma_Wolfenstein2_SRInputs.hlsl", entry) for entry in ("inputs_cs", "scaled_cs", "blur_cs", "tiles_cs", "mask_cs", "exposure_cs", "color_cs", "output_cs", "history_cs")}
    entries["composite"] = next(file for file in os.listdir(SHADERS) if file.startswith("DeferredComposite")), "main"
    jobs = {}
    for name, (file, entry) in entries.items():
        for development in (0, 1):
            path = os.path.join(output, f"{name}{development}")
            command = [os.path.join(tools, "dxc.exe"), "-T", "cs_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-WX", "-I", SHADERS, "-I", CORE, os.path.join(SHADERS, file), "-Fo", path]
            if name != "composite":
                command += ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
            for define in ["_VULKAN=1", f"DEVELOPMENT={development}"] + [f"LUMA_{cbuffer}_CB_INDEX=b{slot}, space7" for cbuffer, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11))]:
                command += ["-D", define]
            jobs[path] = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    broken = []
    for path, job in jobs.items():
        messages = job.communicate()[0]
        if job.returncode == 0:
            messages += subprocess.run([os.path.join(tools, "spirv-val.exe"), "--target-env", "vulkan1.0", path], capture_output=True, text=True).stderr
        if job.returncode != 0 or messages:
            broken.append(f"{os.path.basename(path)}: {messages[:600]}")
    check(f"{len(jobs)} shaders compile without warnings and are valid", not broken, "\n".join(broken))
    return None if broken else {name: Spirv.Shader(os.path.join(output, name + "0")) for name in ("mask_cs", "color_cs", "composite")}


# ---- What the scene's 16 bit float holds and the game's R11G11B10_FLOAT didn't ----

def get_row(values):
    """A row of pixels, from a color or a number for each"""
    texels = np.ones((1, len(values), 4), F32)
    texels[0, :, :3] = [np.broadcast_to(np.asarray(value, F32), 3) for value in values]
    return Spirv.Texture(texels)


def get_ids(width, height=1):
    return [axis.ravel().astype(np.uint32) for axis in np.meshgrid(np.arange(width), np.arange(height))] + [np.uint32(0)]


def check_color(shader):
    """Only what has to change is written: the interpreter has NaN for the rest"""
    values = [0.0, [0.5, 2, 300], [64512, 1, 1e-7], [-0.1, 0.2, 3], [1, np.nan, 2], [np.inf, 1, -np.inf], [65024, -1e-7, 1]]
    written = shader.run(len(values), {}, {UAV: get_row(values)}, get_ids(len(values)))["image"]
    check("the scene in place: pixels in range aren't written", np.isnan(written[:3]).all())
    check("the scene in place: negative and NaN give 0, above the format its largest, alpha 1", np.allclose(written[3:], [[0, 0.2, 3, 1], [1, 0, 2, 1], [64512, 1, 0, 1], [64512, 0, 1, 1]]), f"{written[3:].tolist()}")


def check_mask(shader):
    exposure, scale, threshold = 4.0, 1.0, 0.2
    # Scene, opaque, reactivity. An exposed color of -1 is the pole of x / (1 + x).
    cases = [(0.05, 0.05, 0), (2.0, 0.05, 8 / 9 - 0.2 / 1.2), ([-0.001, 0.05, 0.05], [0, 0.05, 0.05], 0), ([-0.2, 0, 0], 0.0, 0), ([-0.25, 0, 0], 0.0, 0), (-3.0, 0.0, 0), (0.0, [-0.2, 0, 0], 0), (0.0, -0.25, 0)]
    count = len(cases)
    constants = np.zeros((25, 4), F32)
    constants[3], constants[18], constants[23] = 1, [count, 1, 1 / count, 1], [scale, threshold, 0.05, 0]
    textures = {0: get_row([0.99] * count), 2: get_row([case[0] for case in cases]), 3: get_row([case[1] for case in cases]), 4: get_row([exposure]), 7: get_row([1.0])}
    written = shader.run(count, {CBUFFER: constants.tobytes()}, textures, get_ids(count))
    mask, reactivity = (written["image", UAV + slot][:, 0] for slot in (0, 1))
    expected = np.array([case[2] for case in cases], F32)
    check("the mask: a transparent is in it, a negative color is black", np.allclose(reactivity, expected, atol=1e-5) and np.allclose(mask, np.where(expected >= threshold, 0.9, 0)), f"reactivity {np.round(reactivity, 4).tolist()}")


def check_composite(shader):
    """Without occlusion, reflections and scattering it adds the specular light to the diffuse one, which is in its first target"""
    specular = [0.0, 0.5, 300.0, 65024.0, 65504.0, -3.0, [np.nan, 1, 2], [np.inf, 1, -np.inf]]
    expected = [[0.25] * 3, [0.75] * 3, [300.25] * 3, [65024] * 3, [65024] * 3, [0] * 3, [0, 1.25, 2.25], [65024, 1.25, 0]]
    # The interpreter only has shared arrays of vectors. These are of numbers, for the game's occlusion alone: nothing reads them here.
    pair = next(type_id for type_id, (op, info) in shader.types.items() if op == 23 and info[1] == 2)
    shared = [shader.types[pointer][1][1] for pointer, storage in shader.variables.values() if storage == 4]
    shader.types.update({array: (28, [pair, *shader.types[array][1][1:]]) for array in shared})
    size = 8
    fill = lambda value: Spirv.Texture(np.full((size, size, 4), value, F32))
    rows = np.repeat(get_row(specular).texels, size, 0)
    volume = Spirv.Texture3D(np.zeros((2, 2, 2, 4)))
    constants = np.zeros((21, 4), F32)
    constants[7], constants[11] = [0, 0, -1.00002, -0.06], 1
    textures = {1: fill(0), 2: Spirv.PointSampler(), 3: fill(0.99), 4: volume, 5: volume, 6: volume, (1, 1): fill(1), (1, 2): Spirv.Texture(rows), (1, 3): fill(0), (1, 4): fill(0), (1, 5): fill(0.25), (1, 6): fill(0)}
    written = shader.run(size * size, {0: constants.tobytes(), (1, 0): np.array([1, 1, 1 / size, 1 / size], F32).tobytes()}, textures, get_ids(size, size))
    results = [written["image", (1, binding)] for binding in (5, 6)]
    expected = np.tile(np.append(np.array(expected, F32), np.ones((size, 1), F32), 1), (size, 1))
    check("the deferred composite: 0 to 65024 with an alpha of 1 in both targets, NaN gives 0", all(np.allclose(result, expected) for result in results), f"{results[0][:size].tolist()}")


def drop_known_fault(file):
    """The validator stops at the game's own FindUMsb of 64 bit numbers: an undefined value in its place"""
    with open(file, "rb") as module:
        code = module.read()
    words = list(struct.unpack(f"<{len(code) // 4}I", code))
    at = 5
    while at < len(words):
        length = words[at] >> 16
        if words[at] & 0xFFFF == 12 and words[at + 4] == 75:
            words[at], words[at + 3:at + length] = 3 << 16 | 1, [1 << 16] * (length - 3)
        at += length
    with open(file, "wb") as module:
        module.write(struct.pack(f"<{len(words)}I", *words))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--game")
    parser.add_argument("--shaders")
    arguments = parser.parse_args()
    core = os.path.join(Native.LUMA2, "Source", "Core")
    checks = [
        ([os.path.join(HERE, "ScaleCheck.cpp"), os.path.join(core, "System", "MemoryScan.cpp")], [os.path.abspath(arguments.game)] if arguments.game else []),
        ([os.path.join(HERE, "CameraCheck.cpp"), os.path.join(core, "Effects", "MotionVectors", "MotionVectorObjects.cpp")], []),
    ]
    total = 0
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as output:
        shaders = compile_shaders(output)
        if shaders:
            check_color(shaders["color_cs"])
            check_mask(shaders["mask_cs"])
            check_composite(shaders["composite"])
        for sources, extra in checks:
            failed, printed = Native.run(output, sources, *extra, game=GAME)
            print(printed, end="")
            if failed is None:
                print(f"FAIL {os.path.basename(sources[0])} doesn't build")
            total += 1 if failed is None else failed
        if arguments.shaders:
            patched = os.path.join(output, "patched")
            os.makedirs(patched)
            failed, printed = Native.run(output, [os.path.join(HERE, "ShaderCheck.cpp")], os.path.abspath(arguments.shaders), patched, game=GAME)
            print(printed, end="")
            validator = os.path.join(os.environ["VULKAN_SDK"], "Bin", "spirv-val.exe")
            files = [os.path.join(patched, name) for name in os.listdir(patched)]
            for file in files:
                drop_known_fault(file)
            with concurrent.futures.ThreadPoolExecutor(4) as pool:
                results = list(pool.map(lambda file: subprocess.run([validator, "--target-env", "vulkan1.1", file], capture_output=True, text=True), files))
            broken = [f"{os.path.basename(file)}: {result.stderr.strip()[:200]}" for file, result in zip(files, results) if result.returncode]
            print(f"{'FAIL' if broken or not files else 'ok  '} the {len(files)} changed shaders are valid", *broken[:3], sep="\n     " if broken else "")
            total += (1 if failed is None else failed) + (bool(broken) or not files)
    total += failures
    print(f"{total} failed")
    sys.exit(total != 0)
