"""DOOM (2016): the scene in 16 bit float from the upscaler to the tonemap, on the CPU (DoomToneCheck's Spirv.py). No game and no GPU.

    python Check.py <DoomToneCheck's folder, with the SPIR-V of the game's motion blur too>

These are 2AB648CD, 406669EA, F00F3391 (high, medium and low quality), A69BDD18, B6C11DED and 5BA33F8D (the same as compute shaders), each .spv.
Luma's motion blur against the game's, what it does to values that the game's R11G11B10_FLOAT target clamped, the native upscaler's image, and
the bands of slow ramps on the display with the scene in either format. DoomToneCheck's CanvasCheck.cpp has the C++ side. VULKAN_SDK: for dxc."""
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
QUALITIES = {"high": (12, "2AB648CD", "A69BDD18"), "medium": (8, "406669EA", "B6C11DED"), "low": (4, "F00F3391", "5BA33F8D")}
FIRST, SECOND, OFF = (0, 0.25, 1, 0), (0, 1, 1, 0), (0, 0.25, 0, 0)  # The game's "blurStep"
WIDTH, HEIGHT = 96, 54
LARGEST = 64512


# ---- Shaders ----

def compile_all(folder, output):
    tools = os.path.join(os.environ["VULKAN_SDK"], "Bin")
    blur, upscaled = (os.path.join(GAME, name) for name in ("Luma_DOOM_MotionBlur.hlsl", "Luma_DOOM_Upscaled.hlsl"))
    sources = {f"{quality}_{stage}": (blur, stage, f"blur_{stage}", [f"SAMPLES={samples}"]) for quality, (samples, _, _) in QUALITIES.items() for stage in ("ps", "cs")}
    sources |= {name: (upscaled, name[-2:], name, []) for name in ("native_ps", "native_cs", "upscaled_ps", "upscaled_cs")}
    # What the ramps go through
    slots = [f"LUMA_{name}_CB_INDEX=b{slot}, space7" for name, slot in (("SETTINGS", 13), ("DATA", 12), ("UI_DATA", 11), ("COMPOSITION", 10))]
    sources["luma_tonemap"] = (os.path.join(GAME, "Luma_DOOM_Tonemap.hlsl"), "ps", "main", ["COMPUTE=0"])
    sources["luma_dither"] = (os.path.join(GAME, "Luma_DOOM_Tonemap.hlsl"), "ps", "dither_ps", ["COMPUTE=0"])
    sources["luma_final"] = (os.path.join(GAME, "Luma_DOOM_Final.hlsl"), "ps", "main", ["COMPUTE=0"])
    sources["composition"] = (os.path.join(CORE, "Core", "Luma_DisplayComposition.ps_5_0.hlsl"), "ps", "main", [])
    jobs = {}
    for name, (source, stage, entry, defines) in sources.items():
        for development in (0, 1) if source in (blur, upscaled) else (0,):
            command = [os.path.join(tools, "dxc.exe"), "-T", stage + "_6_0", "-E", entry, "-HV", "2018", "-O3", "-spirv", "-fspv-target-env=vulkan1.0", "-I", GAME, "-I", CORE, source, "-Fo", os.path.join(output, f"{name}{development}")]
            command += ["-fvk-s-shift", "32", "all"] if name == "composition" else ["-fvk-b-shift", str(CBUFFER), "0", "-fvk-s-shift", "64", "all", "-fvk-u-shift", str(UAV), "all", "-fspv-use-unknown-image-format"]
            for define in ["_VULKAN=1", f"DEVELOPMENT={development}"] + slots + defines:
                command += ["-D", define]
            jobs[name, development] = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for (name, development), job in jobs.items():
        messages = job.communicate()[0]
        assert job.returncode == 0, f"{name}: {messages}"
        if sources[name][0] in (blur, upscaled):
            check(f"{name}, DEVELOPMENT {development}: compiles without warnings", "warning" not in messages, messages[:300])
    shaders = {name: Spirv.Shader(os.path.join(output, name + "0")) for name in sources}
    for quality, (_, pixel, compute) in QUALITIES.items():
        for stage, name in (("ps", pixel), ("cs", compute)):
            # Its own functions inlined
            optimized = os.path.join(output, name)
            subprocess.run([os.path.join(tools, "spirv-opt.exe"), "-O", os.path.join(folder, name + ".spv"), "-o", optimized], check=True)
            shaders[f"game_{quality}_{stage}"] = Spirv.Shader(optimized)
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

    def run(self, shader, scene, step, rows=None, edge=None):
        """To (height x width x 3) images, or of the first rows. Of Luma's: its own, then the game's target"""
        size = self.width, self.height
        constants = np.array([[0, 0, 1 / size[0], 1 / size[1]], step, [*(edge or (1 - 0.5 / size[0], 1 - 0.5 / size[1])), 1, 1]], F32).tobytes()
        own = not hasattr(shader, "is_game")
        textures = {1: self.tiles, 2: Spirv.Texture(to_texels(scene)), 3: (Spirv.Texture if own else Spirv.PointTexture)(self.velocity_depth)} | (SAMPLERS if own else {})
        compute = shader.local_size is not None
        rows = rows or size[1]
        found = shader.run(size[0] * rows, {CBUFFER if own else 0: constants}, textures, get_position(size[0], rows, compute))
        names = ([("image", UAV), ("image", UAV + 1)] if compute else [0, 1]) if own else ["image" if compute else 0]
        return [found[name].reshape(rows, size[0], 4) for name in names]


def make_motion():
    random = np.random.default_rng(3)
    angle, length = random.random((4, 6)) * 2 * np.pi, random.random((4, 6)) * 0.2
    length[0, 0], length[1, 1] = 0, 0.4 / WIDTH  # Nothing, and less than a pixel
    lengths = 1 / np.maximum(random.random((HEIGHT, WIDTH)) * 0.2, 1e-4)
    lengths[random.random((HEIGHT, WIDTH)) < 0.2] = np.inf
    return Motion(WIDTH, HEIGHT, np.stack([np.cos(angle) * length, np.sin(angle) * length], -1), lengths, np.where(random.random((HEIGHT, WIDTH)) < 0.5, 5.0, 5 + random.random((HEIGHT, WIDTH)) * 3))


def check_motion_blur(shaders):
    motion = make_motion()
    scene = np.random.default_rng(4).random((HEIGHT, WIDTH, 3)) ** 6 * 300
    for quality in QUALITIES:
        dither = float(quality == "low")
        for stage in ("ps", "cs"):
            game, ours = shaders[f"game_{quality}_{stage}"], shaders[f"{quality}_{stage}"]
            game.is_game = True
            worst, blurred = 0, 1
            for step, edge in (((dither, *FIRST[1:]), None), (SECOND, None), (SECOND, (0.8, 0.7))):
                expected = motion.run(game, scene, step, edge=edge)[0][..., :3]
                image, target = motion.run(ours, scene, step, edge=edge)
                assert np.array_equal(image, target), "the two targets differ"
                assert (image[..., 3] == 1).all(), "alpha"
                worst = max(worst, (np.abs(image[..., :3] - expected) / np.maximum(expected, 1e-3)).max())
                blurred = min(blurred, (np.abs(expected - scene).max(-1) > 1e-3).mean())
            check(f"motion blur, {quality}, {stage}: both passes are the game's, and where it stops the taps", worst < 1e-3 and blurred > 0.5, f"largest relative error {worst:.1e}, {blurred:.0%} of the pixels blurred")
            off = motion.run(ours, scene, (dither, *OFF[1:]))[0][..., :3]
            check(f"motion blur, {quality}, {stage}: off, it copies", np.allclose(off, scene, rtol=1e-6))
        still = motion.run(shaders[f"{quality}_ps"], scene, (0, *SECOND[1:]))[0][0, 0, :3]
        check(f"motion blur, {quality}: none in a tile without motion", np.allclose(still, scene[0, 0], rtol=1e-6))
    low = [motion.run(shaders["low_ps"], scene, (dither, 1, 1, 0))[0] for dither in (0, 1)]
    check("the low quality's dither does something", np.abs(low[0] - low[1]).max() > 0.1)
    game = shaders["game_high_cs"].bindings()
    ours = shaders["high_cs"].bindings()
    check("the compute shader's output formats: 16 bit, and any for the game's", ours[0, UAV] == ("storage image", 2) and ours[0, UAV + 1] == ("storage image", 0) and game[0, 4][0] == "storage image", f"{ours[0, UAV]}, {ours[0, UAV + 1]}")


def check_range(shaders):
    """What an R11G11B10_FLOAT target can't hold, or should not"""
    motion = make_motion()
    scene = np.full((HEIGHT, WIDTH, 3), 2.0)
    bad = {(4, 4): -3.0, (8, 40): np.nan, (12, 60): np.inf, (30, 20): -np.inf, (40, 70): 60000.0}
    for at, value in bad.items():
        scene[at] = value
    for quality in QUALITIES:
        for stage in ("ps", "cs"):
            for name, step in (("off", OFF), ("on", SECOND)):
                images = motion.run(shaders[f"{quality}_{stage}"], scene, step)
                valid = all(np.isfinite(i).all() and (i >= 0).all() and i.max() <= LARGEST and (i[..., 3] == 1).all() for i in images)
                if name == "off":
                    values = [images[0][at][0] for at in bad]
                    valid &= values[0] == 0 and values[1] == 0 and values[2] == LARGEST and values[3] == 0 and values[4] == 60000
                check(f"motion blur, {quality}, {stage}, {name}: no negative, NaN or infinite value, alpha 1, highlights stay", valid)


def check_native(shaders):
    source = np.random.default_rng(7).random((HEIGHT, WIDTH, 3)) ** 4 * 60
    source[4, 4], source[8, 8], source[12, 12], source[16, 16], source[20, 20] = -3.0, np.nan, np.inf, -np.inf, 5000.0
    textures = {0: Spirv.Texture(to_texels(source))} | SAMPLERS
    for sharpness in (0.0, 0.7):
        buffers = {CBUFFER: np.array([WIDTH, HEIGHT, sharpness, 128], F32).tobytes()}
        for stage, first, second in (("ps", 0, 1), ("cs", ("image", UAV), ("image", UAV + 1))):
            position = get_position(WIDTH, HEIGHT, stage == "cs")
            found = shaders["native_" + stage].run(WIDTH * HEIGHT, buffers, textures, position)
            expected = shaders["upscaled_" + stage].run(WIDTH * HEIGHT, buffers, textures, position)[first]
            valid = np.isfinite(expected).all() and (expected >= 0).all() and expected.max() <= LARGEST
            check(f"native {stage} at sharpness {sharpness}: the upscaled image, in both targets", valid and np.array_equal(found[first], expected) and np.array_equal(found[second], expected))
            if sharpness == 0:
                check(f"native {stage}: unsharpened it's the upscaler's", np.allclose(expected.reshape(HEIGHT, WIDTH, 4)[20:, :, :3], source[20:], rtol=1e-6))
    ids = get_position(WIDTH + 8, HEIGHT + 8, True)
    found = shaders["native_cs"].run(ids[0].size, buffers, textures, ids)
    for unit in (UAV, UAV + 1):
        image = found["image", unit].reshape(HEIGHT + 8, WIDTH + 8, 4)
        check(f"native cs: nothing outside the image, output {unit - UAV}", np.isnan(image[HEIGHT:]).all() and np.isnan(image[:, WIDTH:]).all() and np.isfinite(image[:HEIGHT, :WIDTH]).all())


# ---- Bands ----

def to_half(color):
    return color.astype(np.float16).astype(F32)


def check_bands(shaders, folder):
    """Slow ramps from the upscaler to the display's code values (10 bit PQ, or 8 bit in SDR), with the scene in either format in each pass of the
    motion blur. The scene isn't dithered, so its steps are on the display with the canvas in 16 bit too. "bands": the largest error of a mean over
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
        canvas, target, _ = Tone.run_luma_tonemap(shaders, mod, count, constants, textures, position, 1.0, mode=mode, dithering=dithering, PackedCanvas=int(not has_canvas))
        image = canvas if not dithering else (to_half(canvas) if has_canvas else quantize(target))
        final = np.array([[width, height, 1 / width, 1 / height], [1] * 4, [0] * 4, [1] * 4, [0] * 4, [0] * 4], F32).tobytes()
        output = shaders["luma_final"].run(count, {CBUFFER: final, SETTINGS: mod.settings("luma_final", mode=mode, dithering=dithering)}, {2: Spirv.Texture(to_texels(image.reshape(height, width, 3))), 3: Spirv.Texture(np.zeros((1, 1, 4), F32))}, position)[0][:, :3]
        signal = mod.signal(to_half(output) if dithering else output, mode=mode) * (1023 if mode == HDR else 255)
        return np.round(signal) if dithering else signal

    def through(ramp, blur, store):
        """The scene that the tonemap reads"""
        scene = store(ramp)
        for step in (FIRST, SECOND) if blur == "on" else (OFF,):
            scene = store(motion.run(shaders["high_ps"], np.tile(scene, (copies, 1, 1)), step, height)[0][..., :3])
        return scene

    scenes = {}
    for tint, color in {"neutral": [1, 1, 1], "sky blue": [0.35, 0.6, 1.0], "blue": [0.1, 0.15, 1.0]}.items():
        for level, (start, end) in {"dark": (0.02, 0.03), "middle": (0.3, 0.45), "bright": (1.5, 2.5)}.items():
            ramp = np.tile(np.linspace(start, end, width)[None, :, None] * np.array(color), (height, 1, 1)).astype(F32)
            for blur in ("off", "on"):
                scenes[tint, level, blur] = [through(ramp, blur, store) for store in (lambda color: color, quantize, to_half)]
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
    check_motion_blur(shaders)
    check_range(shaders)
    check_native(shaders)
    check_bands(shaders, arguments.folder)
    print(f"{len(Tone.failures)} failed, {time.perf_counter() - started:.1f} s")
    return 1 if Tone.failures else 0


if __name__ == "__main__":
    sys.exit(main())
