"""DOOM (2016): the scene from the upscaler to the display, on the CPU (DoomToneCheck's Spirv.py). No game and no GPU.

    python Check.py <DoomToneCheck's folder, with the SPIR-V of the game's motion blur too>

These are 2AB648CD and A69BDD18 (the high quality, as a pixel and as a compute shader), each .spv.
The upscaler's image that goes to the game's accumulation buffer, and the bands of slow ramps on the display through the game's motion blur, with its
images upgraded or not. DoomToneCheck's CanvasCheck.cpp has the C++ side. VULKAN_SDK: for dxc."""
import argparse
import importlib.util
import os
import subprocess
import sys
import tempfile
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "DoomToneCheck"))
import Spirv  # noqa: E402

spec = importlib.util.spec_from_file_location("ToneCheck", os.path.join(HERE, "..", "DoomToneCheck", "Check.py"))
Tone = importlib.util.module_from_spec(spec)
spec.loader.exec_module(Tone)

F32 = np.float32
GAME, CORE, CBUFFER, UAV, SETTINGS, HDR, SDR = Tone.GAME, Tone.CORE, Tone.CBUFFER, Tone.UAV, Tone.SETTINGS, Tone.HDR, Tone.SDR
check, quantize = Tone.check, Tone.quantize
SAMPLERS = {64: None, 65: Spirv.PointSampler()}  # As Core binds them: linear and point
FIRST, SECOND, OFF = (0, 0.25, 1, 0), (0, 1, 1, 0), (0, 0.25, 0, 0)  # The game's "blurStep"
WIDTH, HEIGHT = 96, 54
LARGEST = 64512


# ---- Shaders ----

def compile_all(folder, output):
    tools = os.path.join(os.environ["VULKAN_SDK"], "Bin")
    upscaled = os.path.join(GAME, "Luma_DOOM_Upscaled.hlsl")
    sources = {name: (upscaled, name[-2:], name, []) for name in ("upscaled_ps", "upscaled_cs")}
    # What the ramps go through
    slots = [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]
    sources["tonemap"] = (os.path.join(GAME, "Tonemap_0xF600527E_0x8E5C37DB.ps_5_0.hlsl"), "ps", "main", [])
    sources["final"] = (os.path.join(GAME, "Final_0x49CBC37F_0x7084C05A.ps_5_0.hlsl"), "ps", "main", [])
    sources["composition"] = (os.path.join(CORE, "Core", "Luma_DisplayComposition.ps_5_0.hlsl"), "ps", "main", [])
    jobs = {}
    for name, (source, stage, entry, defines) in sources.items():
        for development in (0, 1) if source == upscaled else (0,):
            command = [os.path.join(tools, "dxc.exe"), "-T", stage + "_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-I", GAME, "-I", CORE, source, "-Fo", os.path.join(output, f"{name}{development}")]
            if name == "composition":
                command += ["-fvk-s-shift", "32", "all"]
            elif source == upscaled:
                command += ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
            for define in ["_VULKAN=1", f"DEVELOPMENT={development}"] + slots + defines:
                command += ["-D", define]
            jobs[name, development] = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (name, development), job in jobs.items():
        messages = job.communicate()[0]
        assert job.returncode == 0, f"{name}: {messages}"
        if sources[name][0] == upscaled:
            check(f"{name}, DEVELOPMENT {development}: compiles without warnings", "warning" not in messages, messages[:300])
    shaders = {name: Spirv.Shader(os.path.join(output, name + "0")) for name in sources}
    for stage, name in (("ps", "2AB648CD"), ("cs", "A69BDD18")):
        # Its own functions inlined
        optimized = os.path.join(output, name)
        subprocess.run([os.path.join(tools, "spirv-opt.exe"), "-O", os.path.join(folder, name + ".spv"), "-o", optimized], check=True)
        shaders["game_blur_" + stage] = Spirv.Shader(optimized)
    return shaders


# ---- The motion blur ----

def get_position(width, height, compute=False):
    y, x = (axis.ravel() for axis in np.meshgrid(np.arange(height), np.arange(width), indexing="ij"))
    return [x.astype(np.uint32), y.astype(np.uint32), np.uint32(0)] if compute else [x.astype(F32) + F32(0.5), y.astype(F32) + F32(0.5), F32(0.5), F32(1)]


def to_texels(values):
    texels = np.ones((*values.shape[:2], 4), F32)
    texels[..., :values.shape[2]] = values
    return texels


class Motion:
    """The maps that the motion blur reads: the largest vector of each tile, 1 / the length of each pixel's (infinite: none) and the depth"""

    def __init__(self, width, height, tiles, lengths, depths):
        self.width, self.height = width, height
        self.tiles = Spirv.Texture(to_texels(tiles))
        self.velocity_depth = to_texels(np.stack([lengths, depths], -1))

    def run(self, shader, scene, step, rows=None):
        """The game's, to a (height x width x 3) image, or of the first rows"""
        size = self.width, self.height
        constants = np.array([[0, 0, 1 / size[0], 1 / size[1]], step, [1 - 0.5 / size[0], 1 - 0.5 / size[1], 1, 1]], F32).tobytes()
        textures = {1: self.tiles, 2: Spirv.Texture(to_texels(scene)), 3: Spirv.PointTexture(self.velocity_depth)}
        compute = shader.local_size is not None
        rows = rows or size[1]
        return shader.run(size[0] * rows, {0: constants}, textures, get_position(size[0], rows, compute))["image" if compute else 0].reshape(rows, size[0], 4)[..., :3]


def check_upscaled(shaders):
    """What the game's accumulation buffer gets"""
    source = np.random.default_rng(7).random((HEIGHT, WIDTH, 3)) ** 4 * 60
    source[4, 4], source[8, 8], source[12, 12], source[16, 16], source[20, 20] = -3.0, np.nan, np.inf, -np.inf, 5000.0
    textures = {0: Spirv.Texture(to_texels(source))} | SAMPLERS
    images = {}
    for sharpness in (0.0, 0.7):
        buffers = {CBUFFER: np.array([WIDTH, HEIGHT, sharpness, 128], F32).tobytes()}
        for stage, output in (("ps", 0), ("cs", ("image", UAV))):
            image = shaders["upscaled_" + stage].run(WIDTH * HEIGHT, buffers, textures, get_position(WIDTH, HEIGHT, stage == "cs"))[output].reshape(HEIGHT, WIDTH, 4)
            images[stage, sharpness] = image
            check(f"upscaled {stage} at sharpness {sharpness}: no negative, NaN or infinite value, alpha 1", np.isfinite(image).all() and (image >= 0).all() and image.max() <= LARGEST and (image[..., 3] == 1).all())
        check(f"upscaled at sharpness {sharpness}: the same as a pixel and a compute shader", np.array_equal(images["ps", sharpness], images["cs", sharpness]))
    check("upscaled: unsharpened it's the upscaler's", np.allclose(images["ps", 0.0][20:, :, :3], source[20:], rtol=1e-6) and np.abs(images["ps", 0.7][20:, :, :3] - source[20:]).max() > 1)
    ids = get_position(WIDTH + 8, HEIGHT + 8, True)
    image = shaders["upscaled_cs"].run(ids[0].size, buffers, textures, ids)["image", UAV].reshape(HEIGHT + 8, WIDTH + 8, 4)
    check("upscaled cs: nothing outside the image", np.isnan(image[HEIGHT:]).all() and np.isnan(image[:, WIDTH:]).all() and np.isfinite(image[:HEIGHT, :WIDTH]).all())


# ---- Bands ----

def to_half(color):
    return color.astype(np.float16).astype(F32)


def check_bands(shaders, folder):
    """Slow ramps from the upscaler to the display's code values (10 bit PQ, or 8 bit in SDR), with the scene in either format in each pass of the
    game's motion blur. The scene isn't dithered, so its steps are on the display with the canvas in 16 bit too. "bands": the largest error of a mean over
    8x8 pixels. "step": the largest one between such means next to each other, above the ramp's own."""
    mod = Tone.Mod(shaders)
    buffers, _ = Tone.load_pass(os.path.join(folder, "live"), "0xF600527E")
    width, height = 512, 8
    count = width * height
    position = get_position(width, height)
    # The whole image moves by 24 pixels. As the ramps are the same in every row, only the first are drawn of a higher one.
    copies = 8
    motion = Motion(width, height * copies, np.full((1, 8, 2), [12 / width, 0]), np.full((height * copies, width), width / 12), np.full((height * copies, width), 9.0))
    high = np.frombuffer(buffers[2], F32).reshape(-1, 4).copy()
    high[0], high[1], high[4] = [0, 0, 1 / width, 1 / height], [0, 1, 0, 5], [1, 0, 0.5625, 0]
    for row, value in {25: [0] * 4, 26: [1, 0, 0, 0], 27: [1, 0, 0, 0], 28: [0] * 4, 29: [0] * 4, 30: [1, 1, 1, 0]}.items():
        high[row] = value
    constants = {2: high.tobytes(), 3: buffers[3]}

    def display(scene, mode, has_canvas, dithering):
        textures = {i: Spirv.Texture(np.zeros((1, 1, 4), F32)) for i in range(4, 19)} | {4: Spirv.Texture(np.full((1, 1, 4), F32(127 / 255))), 5: Spirv.Texture(to_texels(scene))}
        canvas = Tone.run_tonemap(shaders, mod, count, constants, textures, position, 1.0, mode=mode, dithering=dithering, PackedCanvas=int(not has_canvas))
        image = canvas if not dithering else (to_half(canvas) if has_canvas else quantize(canvas))
        final = np.array([[width, height, 1 / width, 1 / height], [1] * 4, [0] * 4, [1] * 4, [0] * 4, [0] * 4], F32).tobytes()
        output = shaders["final"].run(count, {0: final[:48], 1: final[48:], SETTINGS: mod.settings("final", mode=mode, dithering=dithering)}, {2: Spirv.Texture(to_texels(image.reshape(height, width, 3))), 3: Spirv.Texture(np.zeros((1, 1, 4), F32))}, position)[0][:, :3]
        signal = mod.signal(to_half(output) if dithering else output, mode=mode) * (1023 if mode == HDR else 255)
        return np.round(signal) if dithering else signal

    def through(ramp, blur, store, stage="ps"):
        """The scene that the tonemap reads"""
        scene = store(ramp)
        for step in (FIRST, SECOND) if blur == "on" else (OFF,):
            scene = store(motion.run(shaders["game_blur_" + stage], np.tile(scene, (copies, 1, 1)), step, height))
        return scene

    scenes = {}
    for tint, color in {"neutral": [1, 1, 1], "sky blue": [0.35, 0.6, 1.0], "blue": [0.1, 0.15, 1.0]}.items():
        for level, (start, end) in {"dark": (0.02, 0.03), "middle": (0.3, 0.45), "bright": (1.5, 2.5)}.items():
            ramp = np.tile(np.linspace(start, end, width)[None, :, None] * np.array(color), (height, 1, 1)).astype(F32)
            for blur in ("off", "on"):
                scenes[tint, level, blur] = [through(ramp, blur, store) for store in (lambda color: color, quantize, to_half)]
    ramp = np.tile(np.linspace(1.5, 2.5, width, dtype=F32)[None, :, None], (height, 1, 3))
    pixel, compute = (through(ramp, "on", to_half, stage) for stage in ("ps", "cs"))
    check("the game's motion blur: the same scene as a compute shader", np.allclose(pixel, compute, rtol=2e-3), f"largest difference {np.abs(pixel - compute).max():.1e}")
    assert all(np.abs(scenes[tint, level, "on"][0] - scenes[tint, level, "off"][0]).max() > 0 for tint, level, _ in scenes), "nothing is blurred"

    print("     the scene's format, errors on the display in its code values: bands / step")
    for mode, mode_name in ((HDR, "hdr"), (SDR, "sdr")):
        worst = {}
        for (tint, level, blur), (exact, packed, half) in scenes.items():
            truth = display(exact, mode, True, 0)
            found = {}
            for name, scene, has_canvas in (("R11G11B10", packed, True), ("16 bit", half, True), ("R11G11B10, canvas too", packed, False), ("16 bit, canvas R11G11B10", half, False)):
                error = (display(scene, mode, has_canvas, 1) - truth).reshape(height, width // 8, 8, 3).mean((0, 2))
                found[name] = np.abs(error).max(), np.abs(np.diff(error, axis=0)).max()
                worst[blur, name] = np.maximum(worst.get((blur, name), (0, 0)), found[name])
            print(f"     {mode_name} {tint}, {level}, motion blur {blur}: " + "; ".join(f"{name} {bands:.2f} / {step:.2f}" for name, (bands, step) in found.items()))
        for blur in ("off", "on"):
            before, after = worst[blur, "R11G11B10"], worst[blur, "16 bit"]
            check(f"{mode_name}, motion blur {blur}: the 16 bit scene has no bands", after.max() < 0.75 and before[0] > 2 * after[0] and before[1] > 2 * after[1],
                  f"bands {before[0]:.2f} -> {after[0]:.2f} code values, step {before[1]:.2f} -> {after[1]:.2f}")
            before, after = worst[blur, "R11G11B10, canvas too"], worst[blur, "16 bit, canvas R11G11B10"]
            check(f"{mode_name}, motion blur {blur}, with the 16 bit canvas off: fewer bands too", after[0] < before[0] / 1.5, f"bands {before[0]:.2f} -> {after[0]:.2f} code values, step {before[1]:.2f} -> {after[1]:.2f}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("folder")
    arguments = parser.parse_args()
    started = time.perf_counter()
    with tempfile.TemporaryDirectory() as output:
        shaders = compile_all(arguments.folder, output)
    check_upscaled(shaders)
    check_bands(shaders, arguments.folder)
    print(f"{len(Tone.failures)} failed, {time.perf_counter() - started:.1f} s")
    return 1 if Tone.failures else 0


if __name__ == "__main__":
    sys.exit(main())
